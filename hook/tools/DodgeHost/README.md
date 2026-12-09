# DodgeHost — the autododge decision host

**Status: the live loop works end to end, reads the client's own projectiles, and runs the old
path model again.** The host reads the NativeAOT probe's shared blocks, runs the legacy
`DodgeSolver` (compiled from the same source the hook and the offline harness use), and steers
through the probe's direct actuator. The wire model (`spawn + average speed`) is the fallback;
when the probe's memory walk has learned the projectile class, `drelayProjMem` supplies the
**observed position and measured velocity every tick** and the host re-anchors on it. Removal
becomes "absent from the live set", which retires the ghost class of the wire-only build.

The old dodge's movement quality came from two pieces this host had been leaving at their
defaults: a **forward goal** (the player's held direction, or the measured course when nobody is
holding one) and a **collision window** the `PathPlanner` can search. Both are now supplied. The
pathfinder builds its spacetime danger field from the threats, so it routes *around* a bullet's
body at the time the player would arrive there: behind a bullet is free, and only its leading
edge costs the detour the character needs to steer clear. `--grid none` is the pre-path A/B.

| mode | what it does |
|---|---|
| `read` | prints the live seam, all four blocks and **one** decision, without writing |
| `live` | decides at `--hz` and writes `cmdAngle`/`cmdSteer`; releases on every exit path |
| `projread` | prints the live projectile snapshot alone (`drelayProjMem`) |
| `sim` | the same production loop against an in-process synthetic probe |
| `selftest` | 27 offline checks of the adapter, the fan/hit model, the live set and the liveness guard |

```powershell
dotnet build -c Release .\hook\tools\DodgeHost
.\hook\tools\DodgeHost\Test-DodgeHost.ps1        # selftest + sim + real-offset reads
dotnet .\hook\tools\DodgeHost\bin\Release\DodgeHost.dll read --dump-threats
dotnet .\hook\tools\DodgeHost\bin\Release\DodgeHost.dll projread
dotnet .\hook\tools\DodgeHost\bin\Release\DodgeHost.dll live --sensor auto --log dodge.log
```

The operator wrapper is [`../agent/Dodge-Live.ps1`](../agent/Dodge-Live.ps1) (`-Read`,
`-DryRun`, `-Stop`, `-DumpThreats`, `-SpeedTable`, `-MaxThreats`, `-Sensor`), and
`../agent/Start-DodgeRun.ps1` is the one-command live session (it now writes `projmem=1`).

## The four blocks

The contracts are pinned by `static_assert` in
[`../native/StateProbe/StateProbe.cpp`](../native/StateProbe/StateProbe.cpp); this host reads
them by offset in [`ProbeMemory.cs`](ProbeMemory.cs).

| block | contents | host use |
|---|---|---|
| `drelayState` | player position, health, monotonic liveness counters, `cmdAngle`/`cmdSteer`, actuator diagnostics | the snapshot and the command cells |
| `drelayProjectiles` | 256 × 80-byte spawn records (`ProjRec`), header 48 | `ThreatBook` rebuilds each spawn as a fan of straight lines (fallback), and joins hits |
| `drelayHits` | 256 × 24-byte hit records (`HitRec`), header 48 | prunes the wire model's bullet a `ProjHit` names, and measures it |
| `drelayProjMem` | 128-byte header + 512 × 24-byte live records (`x, y, vx, vy, mt, serial`) | `LiveThreatBook` re-anchors each threat on the observed position and velocity |

`drelayHits` is required by `live`: a host without it would dodge ghosts in the fallback path,
which is exactly the defect that build exists to remove. `read` only reports it. `drelayProjMem`
is optional in `--sensor auto` (the wire model runs until the reader is armed) and required by
`--sensor live`.

## The two models, stated where they are

The wire fallback (`ThreatBook`) is a straight line from the spawn at a measured average speed:

```
position(t) = spawn + speed * t * (cos angle, sin angle)
angle_i     = Angle + radians(AngleGap) * (i - (Amount-1)/2)
speed       = --speed-table[ownerType]  else  4.8 for type 1136  else  10 u/s
samples     = 21 × 30 ms from the bullet's age, frozen past --lifetime
```

The live sensor (`LiveThreatBook`) is the observed position plus the observed velocity, with the
same 21 × 30 ms grid:

```
samples[s] = (rec.x, rec.y) + (rec.vx, rec.vy) * s * 30 ms, frozen past --lifetime
key        = (rec.mt, rec.serial)        # serial is +0xD0, zone-scoped
removal    = the serial is absent from this tick's live set
```

`--sensor auto` (the default) uses the live set as soon as the probe reports `state=2` **and a
learned MethodTable**, and keeps the wire fallback while the walk is still learning the class;
once live, an empty set means "no bullets", not "fall back to ghosts". `--sensor live` never
falls back (and refuses to start without `drelayProjMem`); `--sensor ring` forces the old
behaviour. A serial reused with a position jump larger than the probe's own 4 u motion gate is
treated as a new node, which covers a zone transition reusing serial values.

## The forward goal and the pathfinder

The solver's `PathPlanner` only produces a route when `DodgeSnapshot.Grid.Present` and a goal
exists. The old JIT adapter supplied both; the AOT host had been passing `Grid = default` and no
goal, so the path term was silently absent. It now passes:

```
player position  = drelayProjMem playerX/Y when armed (the tick-rate live position),
                   drelayState playerX/Y otherwise (the 5 Hz Move sample)
intent           = drelayState inputAngle (GameInput.MoveAngle read at the top of the
                   integrator detour, before the host's command is written), gated on
                   GameInput.Moving
course           = atan2 of the live player displacement, world-space, when the player is
                   moving between 0.5 and 40 u/s (and not teleporting)
grid             = a local 128-cell all-walkable window centred on the player (`--grid open`)
```

The solver prefers intent while `Moving` is set and falls back to the course, which is the old
adapter's order. A real terrain window is **not read yet**: the grid is open, so the pathfinder
routes around projectiles but not around walls. That is a named limitation, not a silent claim;
`--grid none` reproduces the pre-path behaviour for a side-by-side run.

The old behaviour this restores: "there is no risk behind a projectile, and in front only the
clearance needed to steer away". That is the path's danger field, not a lane model — a cell is
dangerous only when the bullet's body is within `playerRadius + bulletRadius + pad` of it at the
time the player would arrive.

The decision line now records what the path actually did: `goal=<rad> gsrc=<PlayerIntent|
Course|Intent|None> path=0|1` in `dodge.log`.

**Own shots are filtered before they reach this host — when the probe can prove the
filter.** The old JIT build's biggest defect was dodging the player's own muzzle, because
the client sets `Projectile.HitsPlayer == false` and `PlayerOwned == true` on every
player-fired shot. The probe discovers those four consecutive booleans inside the learned
object (positive evidence of both a monster shot `(1,0)` and a player shot `(0,1)`, never
both true) and omits a player-owned or `HitsPlayer == false` projectile from
`drelayProjMem`; `own=N` counts the omissions. Until one offset is uniquely proved it
publishes **unfiltered** (the first cut guessed `BaseSize - 96`, read zeros, and discarded
every threat on 2026-12-09), and it disables itself if a resolved filter withholds every
projectile for 1.5 s. The host therefore never sees an own shot *and* never sees an empty
set because of the filter.

The wire carries spawns, angles and owners; it does **not** carry `ProjDesc` (speed, lifetime,
size, the nine trajectory families). The live read supplies position and velocity but not
ownership yet, so every live record is treated as hostile (`HitsPlayer = true`) — the same
assumption the ring model makes. For the fallback, the straight line is inside the collision
disc for the straight families (perpendicular miss 0.21 u p50); what it cannot see is removal
(now fixed by hits), curved/anchored families, and AoE/lasers/sweeps.

Every threat a hit names is removed from the book (`ThreatBook.IngestHits`), and the hit is
logged with the numbers:

```
hit t=1.234 pid=123671 oid=454238 playerproj=0 matched=1 owner=9683 type=787 start=123670 idx=0 bullet=1/5 age=0.532 speed=10.0 pred=(1.234,5.678) player=(1.200,5.600) gap=0.083
```

`pred` is the model's position at the hit's age, `player` is the client's last `Move`, and
`gap` is their separation — the operator's question as a distribution. `far=1` marks a gap over
1 u. An unmatched enemy hit (its spawn is not in the book) is `matched=0`; a hit by the local
player's own projectile is `playerproj=1 own=1` — it has no enemy spawn and is removed from the
book, not measured. The decision summary counts enemy hits and own hits separately:
`hits=<enemy>(<matched>m)+<own>own`.

## `--dump-threats` and `dodge_report.py`

`--dump-threats` writes one line per threat per decision after the decision line:

```
threat frame=57 t=1.140 key=0x184808CA000 owner=9683 type=787 start=123670 idx=0 bullet=1/5 age=0.532 live=(1.234,5.678) toPlayer=0.410 min=0.210 heading=2.3562
```

`toPlayer` is the live distance, `min` the closest sampled approach, `heading` the decision
taken this frame. It is deliberately verbose (96 threats × 50 Hz = 4 800 lines/s), so use it
for short diagnostic windows. [`../native/dodge_report.py`](../native/dodge_report.py) bins the
result by age, distance, family and gap:

```powershell
python .\hook\tools\native\dodge_report.py hook\obj\native\dodge-<stamp>\dodge.log --json report.json
```

## `--speed-table`

A flat JSON object of owner type → u/s, measured from hits (`hit_angle.py --speeds-out
speeds.json` writes exactly this shape). Object entries with a `speed` field are accepted too,
so a per-type report can be fed directly.

```json
{ "787": 10.5, "1136": 4.4, "1133": 10.0, "784": 11.1 }
```

An unparseable key or implausible speed is a command-line **error**, not a silent fallback: a
typo would otherwise look like a calibrated run. Types absent from the table keep the
`--slow-owner`/`--speed` fallback.

## Other options that matter

| option | meaning |
|---|---|
| `--max-age N` | drop spawns older than N seconds (default 2.0; the ring is an event queue) |
| `--lifetime N` | freeze samples past N seconds (default 2.0; `ProjDesc.Lifetime` is not on the wire) |
| `--max-threats N` | trajectory cap, nearest first (default 96) |
| `--cull N` | spawn-to-player cull, world units (default 40) |
| `--gap-units degree\|radian` | `AngleGap` units (degree is the measured convention) |
| `--ignore-owner N` | drop an owner id (repeatable; the wire has no local-player id) |
| `--sensor auto\|live\|ring` | threat source: live set when armed (default), live only, or wire only |
| `--grid open\|none` | local pathfinding window (default) or the pre-path host |
| `--grid-radius N` | half the open window in cells (2..96, default 64) |
| `--log PATH` | one line per decision, plus hits and, with the flag, threats |
| `--dry-run` | decide and log, never write the command cells |

## Exit codes

`0` ran to completion / `1` bad command line or selftest failed / `2` a block is missing or is
not the probe's / `3` the movement integrator is not hooked / `4` `drelayState` lost its magic /
`5` the probe stopped publishing.

## Tests

`Test-DodgeHost.ps1` is 56 checks in three layers: the 30 in-process `selftest` checks (the
adapter, the fan/hit model, the live set's keying/removal/re-anchor rules, the pathfinder with
and without a grid — including a route that must go round a projectile on the goal ray — the
input-block offsets, and the liveness guard), the `sim` live loop, and `read` against
memory-mapped blocks this script builds with the probe's layout — including the hit-ring
offsets, a hit that must prune its threat, the `--dump-threats` line, a `--speed-table` that
must change the predicted position, and a `drelayProjMem` fixture whose threat must be
re-anchored on the live record. The `read` layer is the one that catches a field that moved:
selftest and sim would both still pass while every live decision was wrong.
