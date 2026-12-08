# Co-op relay (development)

The runtime transport is off unless `SAVAGEWIND_COOP_ENDPOINT` is set. With it,
each game update (the VFR hook in `runtime/hle/coop.c`) hands Link's 3x4 matrix
to the worker and places one ghost actor (`SAVAGEWIND_COOP_ACTOR`, default
`CoopPlayer` from `tools/coop_ghost_assets.py`, loaded with
`SAVAGEWIND_ROMFS_OVERLAY`) at the first remote peer's pose: spawned once a
pose arrives within 120 m, translation and rotation interpolated 120 ms
behind receipt time, written to the actor matrix every update, and
deleted on `BYE` or after 2 s without poses. World exits and reboots forget the
actor without touching it. `[coop] TRACK` lines (10 per second) log local and
remote positions, the placed pose and the next-update readback error.

- Run `python tools/coop_relay.py` with `COOP_PASSWORD` set, or pass
  `--password-file PATH` for a UTF-8 password file. The default bind is
  `127.0.0.1:47800`; use `--host` to select a private LAN/VPN interface.
- Set `SAVAGEWIND_COOP_ENDPOINT=127.0.0.1:47800` (or the relay's numeric IPv4
  address and port) and `SAVAGEWIND_COOP_PASSWORD` to the matching password.
- Use a high-entropy session password and a trusted LAN/private VPN. The relay
  does not encrypt traffic or authenticate the server; captured challenges and
  digests permit offline guessing. Do not publish or port-forward the relay.

`HELLO` and `VER` check transport version **6**, the main NSO build prefix
(BOTW 1.9.0), and co-op feature revision **1** before password authentication.
Older v5 clients/relays are refused rather than appearing to sync partially.
An incompatible version or rejected password is logged and stops retries.
Transport loss or a silent relay triggers automatic re-authentication with
250 ms–4 s retry backoff. A reconnect gets a new player ID; it does not reclaim
host status or keep the old ghost.

The relay elects the oldest authenticated connection and sends `HOST <id> <0|1>`
to world-capable clients. When the host leaves, the next connected client takes
its place; the room does not close. The relay holds the last world sample in
memory (even while empty) to seed the next host. Relay restart clears it.
Set `SAVAGEWIND_COOP_SYNC_TIME=0` on the **relay** before starting it to turn
clock, weather and blood-moon sync off for the whole room (default `1`).

Only the host can publish `WORLD <time> <weather> <climate> <moon-timer> <moon>`.
Followers correct clock drift over one world-time unit (four in-game minutes)
and match weather only in the same known climate. The blood-moon timer and
scheduled flag follow the host; the game still runs its own event and respawn.
Sync is applied in the open world, not during loading, pause or cutscenes.
No saves are exchanged, and the existing one-remote-ghost limit is unchanged.

If the relay acknowledges `CAP ACT`, the worker sends `ACT` snapshots at up
to 20 Hz. Each contains the player matrix, coarse locomotion state, body/upper/equip clip keys and
frames, and six gear slots. Each gear slot is `-` or a weapon name and
actor-relative matrix, optionally followed by a grip joint (`B26`, `B50`,
`B92`, `B104`: Weapon_L/R, Pod_A/B) and the game's bind offset from that
joint. The relay adds the peer ID.
Peers without the capability still receive `MTX` and separate `WPN` records.

On BOTW 1.9.0 the ghost and its worn pieces seek the strongest skeletal clip
in each mirrored layer at the same buffered pose time. This includes attacks,
jump and spin attacks, shield actions, bow and weapon equip. Very short clips
can fall between snapshots. Full blend weights, IK, facial animation, and
cosmetic bowstring/arrow behavior are not mirrored; climb, swim and glide use
representative clips. The worker never reads guest memory.

Weapon copies follow the real grip or stowed pose: the game thread reads
the joint and offset of Link's own weapon bind (ModelBindInfo) and gives each
copy the same bind to the ghost's joint, so the game places it in the pass
that places Link's weapons, from the same frame's skeleton. Without the bind
sites the copy is written at the ghost's joint each update (one frame late);
without a joint it falls back to the buffered actor-relative matrix. Every
60 updates with a held item log `[coop] GRIP`: copy vs joint x offset, copy vs wrist, and
the same wrist distance for the local Link (max/mean/count, metres).
The worn sword, shield and bow are identified by ownership, not by proximity.
Accessories without a weapon owner (sheath and quiver) use nearby model binds.

Regenerate the overlay with `python tools/coop_ghost_assets.py` and use the
updated relay and both updated clients. The tool generates clip aliases and
weapon actor copies from the local RomFS. Never share the overlay.

To watch two instances on one PC (each with copies of the save and settings,
windowed at 960x540), build the overlay once and run
`python tools/coop_duo_local.py --save <save folder> --settings <savagewind.ini>`.
It starts a loopback relay with a one-time password and both windows; closing
both windows stops it. Only the focused window takes keyboard or controller
input: click a window to move its Link, then watch it in the other window.

Run `make test-coop-net test-coop-world` (or add `PY='py -3.12'` with Windows
UCRT64 and system Python). Tests use synthetic poses, world data and loopback
sockets only.
