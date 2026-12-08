# StateProbe — the working hook: wire capture, input discovery, and live steering

**Status: measured working on the installed 5.9.0 client, 2026-12-08.** This is the
instrument the autododge work was waiting for. It is not a finished hook: it is the
three primitives the rest of the hook is built from, each with a self-check.

| primitive | how it is proved |
|---|---|
| **frame tick** | an IAT detour on `QueryPerformanceCounter`, filtered to a measured once-per-frame return address; the log reports the rate (58.9 Hz on 5.9.0) |
| **wire** | `send`/`recv` are hooked **by ordinal** (5.9.0 imports them as WS2_32 ordinals 19/16); complete Telepathy frames are copied to a ring and logged, and `wire_census.py` counts them |
| **player state** | the client's own `Move` (0x4a) frame carries its position; `GmHealthUpdate` (0x46) carries health. No memory offsets are involved |
| **steering** | `MoveAngle` is located by a behavioural differential scan, then written every frame; the client's own `Move` packets are the witness (commanded π/2 moved +Y with residual **−0.0000 rad**) |

## What was measured

Run `hook\obj\native\state-20261208-040901` (wire, 46 s in the Nexus):

```
client->server 621 frames: 0x4a Move 5.0/s, 0x53 UpdateAck 5.0/s, 0x40 ProjectilesAck 2.0/s
server->client 502 frames: 0x01 Update 5.0/s, 0x56 Projectiles 2.0/s, 0x82 RemoveLight 1.2/s,
                           0x117 AllySweeps 0.15/s
```

Run `state-20261208-040705` (discovery + live steering):

```
delta: 1152 phase-1 candidates, 7 pass the W-A-S pi/2 test
discover FOUND (delta) moveangle=0x2277cca0238 copies=7
cmdAngle=1.5708 -> moved +10.6 units, actual 1.5708, residual -0.0000
cmdAngle=4.7124 -> moved  13.3 units, actual -1.5608, residual  0.0100
```

## The two discoveries that make it work

**1. Steering can be found by behaviour, not by layout.** The 5.8.2 decomp says
`GameInput` is `[Moving(bool)][...][MoveAngle(Angle: one float)][MoveSpeed(float)]`, and
that `MoveAngle` sits 10 bytes after `Moving`. **On 5.9.0 those relative offsets did not
verify** — a one-pass scan for `[MoveAngle-10]==1 && [MoveAngle+4]==1.0f` produced
hundreds of animation values and not the input object. What does hold is the *behaviour*:
holding W, then A, then S changes the field by exactly ±π/2 each time, because the four
keys are orthogonal. The scan keeps addresses whose float satisfies
`||wrap(v2-v1)| - π/2| < 0.05` for two consecutive key changes, which leaves a handful of
copies (3–7) and no animation floats. Treat the behavioural test as authoritative and the
decomp layout as a prior.

**2. The frame anchor is the right write phase.** `DesktopInput.Update` runs after the
integrator, so a write must land after the poll and before the next integrator. Writing at
the `QueryPerformanceCounter` frame site does exactly that, and the character follows the
commanded angle with a residual of 0.01 rad or less. Writing `MoveAngle` alone is enough
**while a movement key is held** (the poll then keeps `Moving`/`MoveSpeed` alive); the
probe holds one key for you. Steering therefore needs the game focused. **Correction, fourth session (2026-12-08,
late):** that requirement is active, not incidental — the client gates keyboard input when
it loses the foreground, and an agent session loses it to the DSH GUI between tool calls.
The probe now takes its own window back while `cmdSteer` is set (`focusguard=1`) using
`AttachThreadInput` + `SetForegroundWindow`, re-asserts the held key on refocus, and
publishes `focus`/`held` in the shared block so "no movement" has a cause in the log.
Before that fix a command would silently write the angle every frame and move nothing.
Making actuation work *without* the foreground is still the bounded follow-up: the
`Moving` byte and `MoveSpeed` float live within a few bytes of the discovered `MoveAngle`.

## Usage

Both binaries live in `bin/`; build with `.\build.ps1` (MSVC, `/W4 /WX`).

The probe reads `drelay-state.ini` from the directory the DLL is loaded from
(env `DRELAY_STATE_*` overrides it). A live run is:

```powershell
# write a run ini next to the DLL: log=..., frameriva=0x2c60e5, seconds=..., discover=1, live=1
$g = ..\..\agent\Enter-World.ps1 -DllPath .\bin\DrelayState.dll   # launch, reach a world, inject
# wait for the log's "discover FOUND (delta)"
..\..\agent\Steer-Live.ps1 -Angle 1.5707964 -Seconds 2             # drive it through shared memory
..\..\agent\Steer-Live.ps1 -Read                                   # player x/y, addresses, counters
..\..\agent\Steer-Live.ps1 -Stop
..\..\agent\Walk-To.ps1 -X 105 -Y 141.9 -Tolerance 1.0   # closed loop: read, steer, arrive
```

The decision-host seam is the shared block `drelayState` (layout documented in
`Steer-Live.ps1` and in `StateProbe.cpp`'s `Shared`). The probe publishes `playerX`,
`playerY`, `health`, `moveSeq`, `steerWrites`; the host writes **`cmdAngle`** (float) and
**`cmdSteer`** (int). That is the whole interface: a solver only has to say where to walk.

`steerkey` selects which key the probe holds when no `Moving` byte was found (default `w`;
the agent scripts use `d`, so a commanded north/south/west cannot be confused with the
key's own direction). The scan keeps up to **64** addresses (`STEER_COPIES`) and writes
every one it found; the count is published as `steerCopies`. A cap smaller than the
candidate list is a silent no-op, which is why the count is now visible.

## Modes / ini keys

| key | meaning |
|---|---|
| `log` | output log path (default beside the DLL) |
| `frameriva`, `frameriva2`, `framefnsize` | QPC frame site; `framefnsize` matches any return address inside a function (used by the offline host) |
| `window` | snapshot interval, seconds (default 2) |
| `seconds` | run limit (0 = until unloaded) |
| `capture` / `dumpwire` / `dumpwirelimit` / `hexbytes` | wire parsing / per-frame hex dump / cap / bytes per line |
| `discover` | run the differential scan after `discoverdelayms` |
| `live` | accept `cmdAngle`/`cmdSteer` from the shared block (skips the one-shot steer test) |
| `steer`, `steerangle`, `steerseconds` | one-shot steering validation |
| `steerkey`, `steerspeed`, `movespeedoffset` | held key, speed to write, MoveSpeed offset (only used when the layout was confirmed) |
| `spawnlog` | write one line per accepted spawn and the reason for each rejected 0x56 frame (default 0; the operator script sets 1) |
| `focusguard` | while `cmdSteer` is set, take the game's own window back when it is not foreground (default 1). The client gates input on focus, and an agent session loses it between tool calls |
| `syntheticphaserva`, `scanlo`, `scanhi` | offline host mode: phase cell and scan range |

## Safety rules this encodes

- Every read of game memory is under SEH; every steer write is under SEH, and a fault
  turns steering off instead of killing the client.
- **Nothing is written to the game unless the behavioural test found the field.** The first
  live session skipped that gate and wrote through a false positive; the client died. That
  is the lesson the code now enforces.
- Keys are released on every exit path (`ReleaseAllKeys`), and the steer test reports the
  displacement it actually observed rather than assuming the write worked.
- The wire accumulator is serialised: the synthetic host (and a real client) can call send from more than one thread, and an unsynchronised accumulator underflowed a frame length into a memmove of 0xFFFFFFFFFFFFFFFF. It was intermittent and looked like a probe fault; it is fixed, and the offline host now runs the discovery path 8/8 clean.
- All IAT slots are restored on unload and the log says so.

## Projectiles: the first world-state channel

`Projectiles` (0x56) is decoded **in the DLL** and published to a second shared block,
`drelayProjectiles`, as a ring of 256 spawn records (position, angle, spread `amount`/`angleGap`,
owner, startId, index, damage, flags). A frame is accepted only when the walk consumes it
exactly for its normal projectile array. The aoe tail that follows that array is not walked
(the `AoeProjectile` bomb block is unreversed), but it no longer discards the frame: the
normal projectiles are published and the tail is logged as `AOE-SKIP`. That matters in a
dungeon — 45 of one capture's 379 frames carried an aoe tail. The record layout is pinned by
`static_assert` in `StateProbe.cpp` and read by
[`../../agent/Read-Projectiles.ps1`](../../agent/Read-Projectiles.ps1).

The offline reference is [`../wire_projectiles.py`](../wire_projectiles.py): it decoded
**6 654 of 6 697** relay frames, and the one field the prose table got wrong (`AngleGap` is a
float, not a u8) was corrected in `WIRE-STATE-SPEC.md`. `Test-StateProbe.ps1` pins one real
5.9.0 frame (x=117.851, y=116.113, angle=0.98419) through the synthetic host, so the C++
walk and the Python walk are the same walk. Live: 12 spawns in 25 s standing in the Nexus,
0 rejected, and a 46 s dungeon capture decoded 214 spawns with 5 rejected (that build did not log why; spawnlog does now).

With `spawnlog=1` (what the operator script sets) every accepted spawn is also written
as one durable line — `spawn t=HH:MM:SS.mmm owner=... pos=(x,y) angle=... amount=... player=(px,py)`,
and a rejected frame logs its reason. The ring is in-memory and dies with the client; a
capture whose records matter must have the lines.

The other half of a capture is the hit: `ProjHit` (0x66, client→server) names the
`ProjectileId`, which is the spawn's `StartId + bulletIndex`. The committed joiner
[`../hit_join.py`](../hit_join.py) matches the two and reports flight time, distance and
average speed — the first calibrated projectile-speed input the wire can give.

## What this does not do yet

- **Read enemies/projectiles from memory.** The wire carries spawns and updates (see
  `docs/hook/aot/WIRE-STATE-SPEC.md`), but a projectile's trajectory after spawn needs the
  client's own simulation or its `ProjDesc` data, which is not on the wire.
- **Steer while another window is foreground.** It now takes its own window back while a
  host is steering (`focusguard`), but it still needs the *game* to be the foreground
  process when the key is read; see §"two discoveries" for the unfocused follow-up.
- **Run the dodge solver.** That is the decision host, which this probe's shared block is
  the seam for.

## Offline test

```powershell
.\Test-StateProbe.ps1     # 22 checks: framing, parsers (Move/HealthUpdate/Projectiles),
                          # frame band, four-phase scan, Moving-byte offset, slot restore.
```
