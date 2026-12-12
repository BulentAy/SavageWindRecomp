#!/usr/bin/env python3
"""Savage Wind co-op relay. Use only on a trusted LAN or private VPN."""
import argparse
import asyncio
import hashlib
import hmac
import math
from itertools import count
import os
from pathlib import Path
import re
import secrets
import socket

VERSION = b"6 cd57b23fa4bbad65 2"  # transport, main NSO build prefix, co-op schema
MAX_LINE = 400
MAX_ACTION = 6144
MAX_CLIENTS = 16
MAX_PENDING = 16 * 1024
DECIMAL = re.compile(rb"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?")
INTEGER = re.compile(rb"[+-]?[0-9]+")
CLIP = re.compile(rb"[A-Za-z0-9_]{1,63}")
WEAPON = re.compile(rb"Weapon_[A-Za-z0-9_]{1,16}")
GEAR_SLOTS = 10  # (runtime/coop_net.h COOP_GEAR_SLOTS)
GEAR_REACH = 16.0  # (= COOP_GEAR_REACH: a thrown weapon flies ~12 m/s)


def matrix(fields):
    if len(fields) not in (12, 13, 15) or not all(DECIMAL.fullmatch(f) for f in fields[:12]):
        return False
    if len(fields) >= 13 and (not INTEGER.fullmatch(fields[12]) or
                              not -(2**31) <= int(fields[12]) < 2**31):
        return False
    if len(fields) == 15 and (not CLIP.fullmatch(fields[13]) or not DECIMAL.fullmatch(fields[14]) or
                              not 0 <= float(fields[14]) <= 10000):
        return False
    m = [float(f) for f in fields[:12]]
    if not all(abs(x) <= (100000 if i % 4 == 3 else 1.1) for i, x in enumerate(m)):
        return False
    rows = [m[i:i + 3] for i in (0, 4, 8)]
    for i, row in enumerate(rows):
        if not 0.75 <= sum(x * x for x in row) <= 1.25:
            return False
        if any(abs(sum(x * y for x, y in zip(row, other))) > 0.25 for other in rows[:i]):
            return False
    a, b, c = rows
    return sum(a[i] * (b[(i + 1) % 3] * c[(i + 2) % 3] - b[(i + 2) % 3] * c[(i + 1) % 3])
               for i in range(3)) > 0


def clip_pair(name, frame):
    return ((name == b"-" or CLIP.fullmatch(name)) and DECIMAL.fullmatch(frame)
            and 0 <= float(frame) <= 10000 and (name != b"-" or float(frame) == 0))


def gear(fields):
    """WPN <slot> - | WPN <slot> <Weapon_ name> <3x4 pose in the sender's Link frame, within GEAR_REACH m>"""
    if len(fields) not in (2, 14) or fields[0] not in [str(i).encode() for i in range(GEAR_SLOTS)]:
        return False
    if len(fields) == 2:
        return fields[1] == b"-"
    return bool(WEAPON.fullmatch(fields[1])) and matrix(fields[2:]) and \
        all(abs(float(fields[2 + i])) <= GEAR_REACH for i in (3, 7, 11))


def action_gear(fields):
    for slot in range(GEAR_SLOTS):
        if not fields:
            return False
        size = 1 if fields[0] == b"-" else 13
        if not gear([str(slot).encode(), *fields[:size]]):
            return False
        fields = fields[size:]
        if size == 13 and fields and fields[0] in (b"B10", b"B26", b"B34", b"B50", b"B92", b"B104"):
            if not gear([str(slot).encode(), b"Weapon_Grip", *fields[1:13]]):
                return False
            fields = fields[13:]
    return not fields


async def read_fields(reader, action=False):
    line = await reader.readuntil(b"\n")
    if len(line) > MAX_LINE + 1 and not (action and line.startswith(b"ACT ")):
        raise ValueError("oversize record")
    if any(not (32 <= b <= 126 or b in (9, 11, 12, 13)) for b in line[:-1]):
        raise ValueError("non-ASCII record")
    return line.split()


def world(fields):
    if len(fields) != 5 or not all(DECIMAL.fullmatch(fields[i]) for i in (0, 3)):
        return False
    tod, timer = float(fields[0]), float(fields[3])
    return (0 <= tod < 360 and math.isfinite(timer) and (timer == -1 or 0 <= timer <= 100000)
            and fields[1] in (b"-1", *(bytes([i]) for i in range(48, 57)))
            and (fields[2] == b"-1" or (fields[2].isdigit() and int(fields[2]) < 64))
            and fields[4] in (b"-1", b"0", b"1"))


async def serve(host, port, password):
    online = {}  # ordered by successful authentication, not by TCP accept
    world_clients = set()
    world_enabled = os.environ.get("SAVAGEWIND_COOP_SYNC_TIME", "1") == "1"
    latest = None
    action_clients = set()
    connections = 0
    ids = count(1)

    def send(target, payload):
        if not target.is_closing():
            if target.transport.get_write_buffer_size() + len(payload) > MAX_PENDING:
                target.transport.abort()
            else:
                target.write(payload)

    def broadcast(source, line, action=None):
        for target in online:
            if target is not source:
                send(target, action if action is not None and target in action_clients else line)

    def host_state(target):
        owner = next(iter(online.values()))
        send(target, b"HOST " + owner + (b" 1\n" if world_enabled else b" 0\n"))
        if latest is not None and world_enabled:
            send(target, b"WORLD " + owner + b" " + latest + b"\n")

    async def handle(reader, writer):
        nonlocal connections, latest
        if connections >= MAX_CLIENTS:
            writer.transport.abort()
            return
        connections += 1
        pid = str(next(ids)).encode("ascii")
        challenge = secrets.token_hex(8).encode("ascii")

        async def handshake():
            writer.write(b"HELLO " + pid + b" 6 " + challenge + b" " + VERSION.split(b" ", 1)[1] + b"\n")
            version = await read_fields(reader)
            if version != [b"VER", *VERSION.split()]:
                writer.write(b"REFUSE " + VERSION + b"\n" if version[:1] == [b"VER"] else b"DENY\n")
                return False
            auth = await read_fields(reader)
            digest = hashlib.sha256(challenge + password).hexdigest().encode("ascii")
            if len(auth) != 2 or auth[0] != b"AUTH" or not hmac.compare_digest(digest, auth[1]):
                writer.write(b"DENY\n")
                return False
            writer.write(b"WELCOME\n")
            return True

        try:
            if not await asyncio.wait_for(handshake(), timeout=5):
                return
            online[writer] = pid
            now = asyncio.get_running_loop().time
            last, tokens = now(), 30.0
            while True:
                fields = await asyncio.wait_for(read_fields(reader, writer in action_clients), timeout=15)
                t = now()
                tokens = min(30.0, tokens + (t - last) * 30.0) - 1
                last = t
                if tokens < 0:
                    return
                if fields == [b"PING"]:
                    send(writer, b"PONG\n")
                    continue
                if fields == [b"CAP", b"WORLD"]:
                    world_clients.add(writer)
                    host_state(writer)
                    continue
                if fields[:1] == [b"WORLD"]:
                    if (world_enabled and writer in world_clients and writer is next(iter(online))
                            and world(fields[1:])):
                        latest = b" ".join(fields[1:])
                        for target in world_clients - {writer}:
                            send(target, b"WORLD " + pid + b" " + latest + b"\n")
                    continue
                if fields == [b"CAP", b"ACT"]:
                    action_clients.add(writer)
                    writer.write(b"CAP ACT\n")
                    continue
                if fields[:1] == [b"ACT"]:
                    if writer not in action_clients or len(fields) < 20 or not matrix(fields[1:14]) or not all(
                            clip_pair(*fields[i:i + 2]) for i in (14, 16, 18)) or (
                            len(fields) != 20 and not action_gear(fields[20:])):
                        continue
                    action = b" ".join((b"ACT", pid, *fields[1:])) + b"\n"
                    stop = 14 if fields[14] == b"-" else 16
                    legacy = b" ".join((b"MTX", pid, *fields[1:stop])) + b"\n"
                    if len(action) <= MAX_ACTION + 1:
                        broadcast(writer, legacy, action)
                    continue
                if not (fields[:1] == [b"MTX"] and matrix(fields[1:]) or fields[:1] == [b"WPN"] and gear(fields[1:])):
                    continue
                line = b" ".join((fields[0], pid, *fields[1:])) + b"\n"
                if len(line) <= MAX_LINE + 1:
                    broadcast(writer, line)
        except (OSError, ValueError, asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError):
            pass
        finally:
            world_clients.discard(writer)
            if writer in online:
                was_host = writer is next(iter(online))
                del online[writer]
                broadcast(writer, b"BYE " + pid + b"\n")
                if was_host:
                    for target in world_clients:
                        host_state(target)
                writer.transport.abort()  # don't retain a stalled authenticated writer on close
            else:
                writer.close()
            connections -= 1
            action_clients.discard(writer)

    async with await asyncio.start_server(handle, host, port, family=socket.AF_INET, limit=MAX_ACTION) as server:
        ip, bound_port = server.sockets[0].getsockname()
        print(f"LISTEN {ip} {bound_port}", flush=True)
        await server.serve_forever()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1", help="IPv4 bind address (default: loopback)")
    parser.add_argument("--port", type=int, default=47800)
    parser.add_argument("--password-file", type=Path, help="UTF-8 password; overrides COOP_PASSWORD")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("port must be in 0..65535")
    try:
        password = (args.password_file.read_text(encoding="utf-8").rstrip("\n") if args.password_file
                    else os.environ.get("COOP_PASSWORD", "")).encode("utf-8")
    except (UnicodeError, OSError):
        parser.error("cannot read UTF-8 password")
    if not password or len(password) > 1024:
        parser.error("set a non-empty password (max 1024 UTF-8 bytes) with COOP_PASSWORD or --password-file")
    try:
        asyncio.run(serve(args.host, args.port, password))
    except KeyboardInterrupt:
        pass
    except OSError as exc:
        parser.exit(1, f"relay: {exc}\n")


if __name__ == "__main__":
    main()
