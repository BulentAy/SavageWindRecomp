"""Loopback tests for the v5 pose relay; no game files or reference code."""
import hashlib
import os
from pathlib import Path
import socket
import subprocess
import sys
import unittest
from contextlib import contextmanager

RELAY = Path(__file__).with_name("coop_relay.py")
PASSWORD = "synthetic-örnek-🔑-42"
MTX = b"1 0 0 123.5 0 1 0 -24 0 0 1 8.25"


@contextmanager
def relay(port=0, sync_time="1"):
    with subprocess.Popen([sys.executable, "-u", str(RELAY), "--port", str(port)],
                          env={**os.environ, "COOP_PASSWORD": PASSWORD, "SAVAGEWIND_COOP_SYNC_TIME": sync_time},
                          stdout=subprocess.PIPE) as proc:
        try:
            assert proc.stdout is not None
            ready = proc.stdout.readline().split()
            assert ready[:2] == [b"LISTEN", b"127.0.0.1"], ready
            yield int(ready[2])
        finally:
            proc.terminate()
            proc.wait(timeout=5)


@contextmanager
def peer(port):
    with socket.create_connection(("127.0.0.1", port), timeout=3) as sock, sock.makefile("rb") as lines:
        hello, pid, version, challenge, build, feature = lines.readline().split()
        assert (build, feature) == (b"cd57b23fa4bbad65", b"2")
        assert hello == b"HELLO" and int(pid) > 0 and version == b"6" and len(challenge) == 16
        int(challenge, 16)
        yield sock, lines, pid, challenge


def auth(challenge, password=PASSWORD):
    return b"VER 6 cd57b23fa4bbad65 2\nAUTH " + hashlib.sha256(challenge + password.encode()).hexdigest().encode() + b"\n"


class RelayTest(unittest.TestCase):
    def test_requires_server_password(self):
        env = {k: v for k, v in os.environ.items() if k != "COOP_PASSWORD"}
        proc = subprocess.run([sys.executable, str(RELAY), "--port", "0"], env=env,
                              capture_output=True, timeout=3)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn(b"password", proc.stderr.lower())

    def test_denies_wrong_password_or_missing_auth(self):
        with relay() as port, peer(port) as (sock, lines, _, nonce):
            sock.sendall(auth(nonce, "wrong"))
            self.assertEqual(lines.readline(), b"DENY\n")
            self.assertEqual(lines.readline(), b"")
            with peer(port) as (other, response, _, second_nonce):
                self.assertNotEqual(nonce, second_nonce)
                other.sendall(b"VER 6 cd57b23fa4bbad65 2\nMTX " + MTX + b"\n")
                self.assertEqual(response.readline(), b"DENY\n")
                self.assertEqual(response.readline(), b"")

    def test_refuses_wrong_version(self):
        with relay() as port:
            for version in (b"VER 5", b"VER 6 0123456789abcdef 1", b"VER 6 cd57b23fa4bbad65 3"):
                with peer(port) as (sock, lines, _, _):
                    sock.sendall(version + b"\n")
                    self.assertEqual(lines.readline(), b"REFUSE 6 cd57b23fa4bbad65 2\n")
                    self.assertEqual(lines.readline(), b"")

    def test_split_coalesced_forward_with_id_no_echo_and_bye(self):
        with relay() as port, peer(port) as (b, rx, bid, bnonce):
            b.sendall(auth(bnonce))
            self.assertEqual(rx.readline(), b"WELCOME\n")
            with peer(port) as (a, ack, aid, anonce):
                self.assertNotEqual(aid, bid)
                a.sendall(b"VE")
                a.sendall(auth(anonce)[2:] + b"MTX " + MTX + b" 7\nMTX " + MTX + b"\n")
                self.assertEqual(ack.readline(), b"WELCOME\n")
                for suffix in (b" 7\n", b"\n"):
                    self.assertEqual(rx.readline(), b"MTX " + aid + b" " + MTX + suffix)
                a.settimeout(0.15)
                with self.assertRaises(TimeoutError):
                    ack.readline()
            self.assertEqual(rx.readline(), b"BYE " + aid + b"\n")

    def test_clip_and_frame_are_forwarded_only_within_bounds(self):
        with relay() as port, peer(port) as (b, rx, _, bnonce), peer(port) as (a, ack, aid, anonce):
            b.sendall(auth(bnonce))
            a.sendall(auth(anonce))
            self.assertEqual(rx.readline(), b"WELCOME\n")
            self.assertEqual(ack.readline(), b"WELCOME\n")
            for bad in (b" 102 ../../bad 2", b" 102 Start NaN", b" 102 Start -1", b" 102 Start 10001"):
                a.sendall(b"MTX " + MTX + bad + b"\n")
            for suffix in (b" 102 Start 2.5", b" 102 Loop 6", b" 101 Stop 1.5"):
                a.sendall(b"MTX " + MTX + suffix + b"\n")
                self.assertEqual(rx.readline(), b"MTX " + aid + b" " + MTX + suffix + b"\n")

    def test_action_frames_keep_body_and_layers_for_capable_peers(self):
        with relay() as port, peer(port) as (b, rx, _, bnonce), peer(port) as (a, ack, aid, anonce), \
                peer(port) as (old, legacy, _, ononce):
            for sock, stream, nonce in ((b, rx, bnonce), (a, ack, anonce), (old, legacy, ononce)):
                sock.sendall(auth(nonce))
                self.assertEqual(stream.readline(), b"WELCOME\n")
            for sock, stream in ((b, rx), (a, ack)):
                sock.sendall(b"CAP ACT\n")
                self.assertEqual(stream.readline(), b"CAP ACT\n")
            body = MTX + b" 103 CoopClip_Move_1 12.5"
            for invalid in (b" ../Bad 3 - 0", b" Upper NaN - 0", b" - 1 - 0", b" Upper 10001 - 0"):
                a.sendall(b"ACT " + body + invalid + b"\n")
            suffix = b" CoopClip_MoveUpper_2 3 CoopClip_WeaponEquipOn_4 12"
            near = b"1 0 0 0.3 0 1 0 0.8 0 0 1 -0.2"
            a.sendall(b"ACT " + body + suffix + b" Weapon_Sword_001 " + MTX + b" - - - - - - - - -\n")
            suffix += b" Weapon_Sword_001 " + near + b" B50 " + near + b" - - - - - - - - -"
            a.sendall(b"ACT " + body + suffix + b"\n")
            self.assertEqual(rx.readline(), b"ACT " + aid + b" " + body + suffix + b"\n")
            self.assertEqual(legacy.readline(), b"MTX " + aid + b" " + body + b"\n")

    def test_invalid_matrices_are_not_forwarded(self):
        with relay() as port, peer(port) as (b, rx, _, bnonce), peer(port) as (a, ack, aid, anonce):
            b.sendall(auth(bnonce))
            a.sendall(auth(anonce))
            self.assertEqual(rx.readline(), b"WELCOME\n")
            self.assertEqual(ack.readline(), b"WELCOME\n")
            for bad in (b"NaN", b"inf", b"1e200", b"100001", b"1_000", b"0x1p0"):
                a.sendall(b"MTX " + MTX.replace(b"123.5", bad) + b"\n")
            a.sendall(b"MTX 0 0 0 0 0 0 0 0 0 0 0 0\nMTX " + MTX + b"\n")
            self.assertEqual(rx.readline(), b"MTX " + aid + b" " + MTX + b"\n")

    def test_gear_records_forwarded_only_when_valid(self):
        with relay() as port, peer(port) as (b, rx, _, bnonce), peer(port) as (a, ack, aid, anonce):
            b.sendall(auth(bnonce))
            a.sendall(auth(anonce))
            self.assertEqual(rx.readline(), b"WELCOME\n")
            self.assertEqual(ack.readline(), b"WELCOME\n")
            near = MTX.replace(b"123.5", b"-0.32").replace(b"-24", b"0.82").replace(b"8.25", b"0.23")
            for bad in (b"10 -", b"1 x", b"-1 -", b"1 Weapon_Sword_001", b"1 Sword_001 " + near,
                        b"1 Weapon_Sword-001 " + near, b"1 Weapon_" + b"A" * 17 + b" " + near,
                        b"1 Weapon_Sword_001 " + MTX, b"1 Weapon_Sword_001 " + near.replace(b"1 0 0", b"0 0 0", 1)):
                a.sendall(b"WPN " + bad + b"\n")
            a.sendall(b"WPN 2 -\nWPN 5 Weapon_Shield_001 " + near + b"\n")
            self.assertEqual(rx.readline(), b"WPN " + aid + b" 2 -\n")
            self.assertEqual(rx.readline(), b"WPN " + aid + b" 5 Weapon_Shield_001 " + near + b"\n")

    def test_world_authority_follows_authentication_order(self):
        with relay() as port, peer(port) as (late, promoted, lid, ln), peer(port) as (host, state, hid, hn):
            host.sendall(auth(hn) + b"CAP WORLD\n")
            self.assertEqual(state.readline(), b"WELCOME\n")
            self.assertEqual(state.readline(), b"HOST " + hid + b" 1\n")
            late.sendall(auth(ln) + b"CAP WORLD\n")
            self.assertEqual(promoted.readline(), b"WELCOME\n")
            self.assertEqual(promoted.readline(), b"HOST " + hid + b" 1\n")
            late.sendall(b"WORLD 20 2 0 300 1\nPING\n")
            self.assertEqual(promoted.readline(), b"PONG\n")
            host.sendall(b"WORLD 360 2 0 300 1\nWORLD 35 2 0 300 2\nWORLD 35 2 0 300 1\n")
            self.assertEqual(promoted.readline(), b"WORLD " + hid + b" 35 2 0 300 1\n")
            host.shutdown(socket.SHUT_RDWR)
            self.assertEqual(promoted.readline(), b"BYE " + hid + b"\n")
            self.assertEqual(promoted.readline(), b"HOST " + lid + b" 1\n")
            self.assertEqual(promoted.readline(), b"WORLD " + lid + b" 35 2 0 300 1\n")
            with peer(port) as (back, rx, rid, rn):
                back.sendall(auth(rn) + b"CAP WORLD\n")
                self.assertEqual(rx.readline(), b"WELCOME\n")
                self.assertEqual(rx.readline(), b"HOST " + lid + b" 1\n")
                self.assertEqual(rx.readline(), b"WORLD " + lid + b" 35 2 0 300 1\n")
                late.sendall(b"WORLD 45 1 0 301 0\n")
                self.assertEqual(rx.readline(), b"WORLD " + lid + b" 45 1 0 301 0\n")

    def test_disabled_world_sync_still_has_a_host(self):
        with relay(sync_time="0") as port, peer(port) as (sock, lines, pid, nonce):
            sock.sendall(auth(nonce) + b"CAP WORLD\n")
            self.assertEqual(lines.readline(), b"WELCOME\n")
            self.assertEqual(lines.readline(), b"HOST " + pid + b" 0\n")
            with peer(port) as (other, remote, _, ononce):
                other.sendall(auth(ononce) + b"CAP WORLD\n")
                self.assertEqual(remote.readline(), b"WELCOME\n")
                self.assertEqual(remote.readline(), b"HOST " + pid + b" 0\n")
                sock.sendall(b"WORLD 50 2 0 300 0\nMTX " + MTX + b"\n")
                self.assertEqual(remote.readline(), b"MTX " + pid + b" " + MTX + b"\n")

    def test_disconnects_on_oversize_unterminated_line(self):
        with relay() as port, peer(port) as (sock, lines, _, nonce):
            sock.sendall(auth(nonce))
            self.assertEqual(lines.readline(), b"WELCOME\n")
            sock.sendall(b"X" * 6145)
            self.assertEqual(lines.readline(), b"")


if __name__ == "__main__":
    unittest.main()
