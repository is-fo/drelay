# DodgeHost — the autododge decision host

**Status: the live loop works end to end and no longer treats the player's own shots as
threats.** The host reads the NativeAOT probe's shared blocks, runs the legacy `DodgeSolver`
(compiled from the same source the hook and the offline harness use), and steers through the
probe's direct actuator. The wire model (`spawn + average speed`) is the fallback; when the
probe's memory walk is armed, `drelayProjMem` supplies the **observed position and measured
velocity every tick** and the solver's sample grid re-anchors on it. Block version 2 also
carries the client's own `HitsPlayer`/`PlayerOwned` booleans; a record the client says cannot
hit the player is dropped before it can become a candidate. Removal becomes "absent from the
live set", which retires the ghost class of the wire-only build.

| mode | what it does |
|---|---|
| `read` | prints the live seam, the blocks and **one** decision, without writing |
| `live` | decides at `--hz` and writes `cmdAngle`/`cmdSteer`; releases on every exit path |
| `projread` | prints the live projectile snapshot alone (`drelayProjMem`) |
| `sim` | the same production loop against an in-process synthetic probe |
| `selftest` | 45 offline checks of the adapter, the fan/hit model, the live set (including own-shot exclusion) and the liveness guard |

```powershell
dotnet build -c Release .\hook\tools\DodgeHost
.\hook\tools\DodgeHost\Test-DodgeHost.ps1        # selftest + sim + real-offset reads
dotnet .\hook\tools\DodgeHost\bin\Release\DodgeHost.dll read --dump-threats
dotnet .\hook\tools\DodgeHost\bin\Release\DodgeHost.dll projread
dotnet .\hook\tools\DodgeHost\bin\Release\DodgeHost.dll live --source auto --log dodge.log
```

The operator wrapper is [`../agent/Dodge-Live.ps1`](../agent/Dodge-Live.ps1) (`-Read`,
`-DryRun`, `-Stop`, `-DumpThreats`, `-SpeedTable`, `-MaxThreats`, `-Source`, `-NoLog`), and
`../agent/Start-DodgeRun.ps1` is the one-command live session. Its bare form is the 2026-12-10
configuration (`-Tag disc20 -DirectionLean 2.0 -DiscMargin 0.1`), it waits for you to reach a
world and then starts immediately, and it has no timeout: stop it with Ctrl+C.

## The five blocks

The contracts are pinned by `static_assert` in
[`../native/StateProbe/StateProbe.cpp`](../native/StateProbe/StateProbe.cpp); this host reads
them by offset in [`ProbeMemory.cs`](ProbeMemory.cs).

| block | contents | host use |
|---|---|---|
| `drelayState` | player position, health, monotonic liveness counters, `cmdAngle`/`cmdSteer`, actuator diagnostics | the snapshot and the command cells |
| `drelayProjectiles` | 256 × 80-byte spawn records (`ProjRec`), header 48 | `ThreatBook` rebuilds each spawn as a fan of straight lines (fallback) |
| `drelayHits` | 256 × 24-byte hit records (`HitRec`), header 48 | prunes the wire model's bullet a `ProjHit` names, and measures it |
| `drelayProjMem` | 128-byte header + 512 records: version 1 is 24 bytes (`x, y, vx, vy, mt, serial`); version 2 is 48 and adds `radius, speed, lifetime, damage, owner, size` | `ProjMemThreats` re-anchors each threat on the observed position and velocity, uses the node's own collision disc and damage, and drops the client's own shots |
| `drelayMapGrid` | 128-byte header + 128×128 cells: `present`, window origin/dims, the client's `mapWidth/mapHeight`, a world `generation`, and `windowGeneration` (the generation the cells came from) | copied into `DodgeSnapshot.Grid` each frame; `PathPlanner` and `Admit`'s wall rules read it. Absent/stale -> `NoGrid` |

`drelayHits` is optional: a probe built before `ProjHit` existed simply has no hit ring, the
fallback removes bullets by age only, and the host says so once. `drelayProjMem` is optional
in `--source auto` (the wire model runs until the walk is armed) and required by
`--source mem`.

## The two models, stated where they are

The wire fallback (`ThreatBook`) is a straight line from the spawn at a measured average speed:

```
position(t) = spawn + speed * t * (cos angle, sin angle)
angle_i     = Angle + radians(AngleGap) * (i - (Amount-1)/2)
speed       = --speed-table[ownerType]  else  4.8 for type 1136  else  10 u/s
samples     = 21 × 30 ms from the bullet's age, frozen past --lifetime
```

The live sensor (`ProjMemThreats`) is the observed position plus the observed velocity, with the
same 21 × 30 ms grid:

```
samples[s] = (rec.x, rec.y) + (rec.vx, rec.vy) * s * 30 ms, frozen past --lifetime
key        = (zone, serial)              # serial is +0xD0, zone-scoped
removal    = the key is absent from this tick's live set
```

`--source auto` (the default) uses the live set as soon as the probe reports `state=2` **and a
learned MethodTable**, and keeps the wire fallback while the walk is still learning the class;
once live, an empty set means "no bullets", not "fall back to ghosts". A walk that is armed but
has published nothing while the wire is still spawning is treated as blind (it learned a class
that is not the projectiles) and the fallback runs until it publishes again. `--source mem`
never falls back (and refuses to start without `drelayProjMem`); `--source ring` forces the old
behaviour.

The live read now supplies ownership as well: block version 2 carries the four booleans the
client itself dispatches on, and `ProjMemThreats` drops a record when
`!HitsPlayer || LocalSeedDerived` — the same test the old JIT sampler used. Unknown ownership
(block version 1, or the probe has not adopted the run) keeps the conservative
`HitsPlayer = true`, so a failed layout read publishes every record rather than withholding
threats. The `own-shots=` coverage counter and the `own=`/`ownknown=` probe line make the
filter's action visible; an earlier probe-side attempt that guessed the offset and withheld
everything (2026-12-09 17:47) is the negative control the offline suite keeps.

## Player model

```
player position  = drelayProjMem playerX/Y when armed (the tick-rate live position),
                   drelayState playerX/Y otherwise (the 5 Hz Move sample)
intent           = drelayState inputAngle (GameInput.MoveAngle read at the top of the
                   integrator detour, before the host's command is written), gated on
                   GameInput.Moving
course           = atan2 of the live player displacement, world-space, when the player is
                   moving between 0.5 and 40 u/s (and not teleporting)
speed            = measured from consecutive positions; `--player-speed` is the fallback
```

The collision grid **is** supplied by the rebuilt probe. `drelayMapGrid` carries a 128×128
window of the client's own `byte[MapInfo.Width, MapInfo.Height]`, decoded from the `MapInfo`
(0x05) and `Tiles` (0x0A) traffic the client receives, and the host copies it into
`DodgeSnapshot.Grid`. `PathPlanner` now runs, and rules 1/2/3 (bounds, walkable destination,
swept path) refuse moves the client's own collision would refuse. An absent block, a window
from another world generation, or `--no-grid` still reads as `NoGrid` — **not** as a map with
no walls. The one deliberate omission is `Tilemap.NoWalk` (the black-void half), which is
client static data not on the wire; see [`docs/hook/aot/COLLISION-GRID.md`](../../../docs/hook/aot/COLLISION-GRID.md)
for the consequence and the A/B.

## The disc, and why it carries a margin

The client's own hit test is `DistanceSquared(Player.Position) < (Player.Radius + Projectile.Radius)^2`
(`Projectile.cs:1573`, `:1597`), and the solver reproduces it exactly: `playerRadius` is
`--player-radius` (0.25) and each threat's `Radius` is the client's `Projectile.Radius`, read
off the node by the probe (measured 0.18 / 0.22 / 0.25 for the size 0.9 / 1.1 / 1.25 types).

**That disc is a lower bound, not a target.** On the 2026-12-10 11:42 run the chosen plan's own
clearance in the 400 ms before an enemy hit was **p50 0.046 u** — the dodge was aiming at the
edge of the disc with a margin smaller than the distance a 10 u/s bullet covers in one 20 ms
walk (0.2 u). `--disc-margin` adds air around that disc before any test:

```
test radius = (--player-radius + --disc-margin) + threat.Radius
```

It is applied once, in `DodgeLoop.PlayerRadiusFor`, so rules 4/5/6, the `stand` and `intent`
early-outs, the decision window and the escape gate all see the same number. `--disc-margin 0`
is the client's test, byte for byte; the default is 0.15 (half a 30 ms sample of a 10 u/s
bullet, and about one step of the player's own body).

## The held direction, and `--direction-lean`

A safe move is not necessarily a pleasant one. When the player holds a direction into a
dense pattern, the solver's admissible set is the moves that clear the disc -- and if the
straight line is refused it will happily take a wide detour, because among the moves that
remain the safety terms are flat and the direction terms are too quiet to notice. Manual play
does the opposite: it weaves *through* the pattern along the line the player chose. That
difference is a preference, not an admission rule.

`--direction-lean N` scales the two terms that point at the held direction -- `intent`
(`WeightIntent`, alignment with `GameInput.MoveAngle`) and `goal` (`WeightGoal`, progress
along the resolved goal, which is the held intent whenever `Moving && IntentValid`) -- after
the preset is applied. `1` is the preset unchanged, `2` doubles both, `0` removes them. It
does not touch `Admit`, the `IntentSafe` early-out, the escape gate or any safety weight, so
it can only re-rank moves that already passed the client's own collision test; the worst it
can do is prefer a tighter *admissible* path over a roomier one.

The presets move this in a bundle: `assist` is intent 0.90 / goal 1.60 against `balanced`'s
0.40 / 0.90, but it also softens `resolve`, `clearance` and `move`, raises `WeightHeading`
and (the big one) turns `StandStops` off. Use `assist` for a coherent "safety net, not a
pilot" character, and `--direction-lean` when the question is only "does the dodge feel
better when it fights the held direction less".

It is measurable from the run rather than only felt. Every decision line carries `intent=`
(the world-frame `GameInput.MoveAngle`, or `-` with the hand off the key) and `goal=` (the
heading the goal term scored), and the final `dodge source …` line adds `hid=` (mean
`|heading − intent|` in degrees over the emitted moves that had a held direction), `hid30=`
(the share within 30°) and `hidn=` (the moves measured). Two lean values, compared on those
three numbers and the hit count, are the A/B.

## The input frame, and why it is measured

The client walks `world = MoveAngle - WorldRotation` (`World.cs:12692`) and the AOT build cannot
read `WorldRotation`, so the host writes `MoveAngle = world + rotation` and has to know that
rotation. It used to assume 0. The 2026-12-10 13:14 run walked **~180° away from every command**
in one dungeon — the dodge steered the character into the bullets — and the 11:42 run of the same
build walked 95 % of commands within 30°. So the rotation is not a constant of the build or of
the camera: it is a property of the world the character is in.

`SteerFrame` measures it from the one thing the host can observe: the course the character
actually walked, against the heading it was asked to walk. Two measurements feed one circular
average — while steering (stable heading, `R = Offset + heading - course`) and, exactly and
instantly, while the dodge is idle and the operator walks (`R = inputAngle - course`). The
offset is applied to the command and mirrored on the intent read, and the decision log carries
it as `rot=…` with its evidence `rotn=…`. `--rotation N` pins a value instead.

## Hits, `--dump-threats`, `dodge_report.py`

Every threat a hit names is removed from the wire book (`ThreatBook.IngestHits`), and the hit
is logged with the numbers:

```
hit t=1.234 pid=123671 oid=454238 playerproj=0 matched=1 owner=9683 type=787 start=123670 idx=0 bullet=1/5 age=0.532 speed=10.0 pred=(1.234,5.678) player=(1.200,5.600) gap=0.083
```

`pred` is the model's position at the hit's age, `player` is the client's last `Move`, and
`gap` is their separation — the operator's question as a distribution. `far=1` marks a gap over
1 u. An unmatched enemy hit (its spawn is not in the book) is `matched=0`; a hit by the local
player's own projectile is `playerproj=1 own=1` — it has no enemy spawn and is not measured.
The summary counts them separately: `hits=<matched>/<enemy>/<own>`.

`--dump-threats` writes one line per threat per decision after the decision line:

```
threat frame=57 t=1.140 key=0x184808CA000 owner=9683 type=787 start=123670 idx=0 bullet=1/5 age=0.532 live=(1.234,5.678) toPlayer=0.410 min=0.210 hitsPlayer=1 projable=1 heading=2.3562 src=wire
```

`toPlayer` is the live distance, `min` the closest sampled approach, `heading` the decision
taken this frame. Memory threats carry `ser=0x... vel=(...)` and `src=mem` instead of the
owner fields. It is deliberately verbose (96 threats × 50 Hz = 4 800 lines/s), so use it for
short diagnostic windows. [`../native/dodge_report.py`](../native/dodge_report.py) bins the
result by age, distance, family and gap:

```powershell
python .\hook\tools\native\dodge_report.py hook\obj\native\dodge-<stamp>\dodge.log --json report.json
```

## `--speed-table`

A flat JSON object of owner type → u/s, measured from hits (`hit_angle.py --speeds-out
speeds.json` writes exactly this shape). Object entries with a `speed` field are accepted too,
so a per-type report can be fed directly. It affects the **wire fallback only**: the memory
sensor has a measured velocity per bullet.

```json
{ "787": 10.5, "1136": 4.4, "1133": 10.0, "784": 11.1 }
```

An unparseable key or implausible speed is a command-line **error**, not a silent fallback: a
typo would otherwise look like a calibrated run. Types absent from the table keep the
`--slow-owner`/`--speed` fallback.

## Other options that matter

| option | meaning |
|---|---|
| `--rotation N\|auto` | `WorldRotation` in radians, or `auto` to learn it from the course the character walks (default; see below) |
| `--disc-margin N` | air kept around the client's collision disc, world units (default 0.15; 0 = the client's own hit test) |
| `--direction-lean N` | multiplier on the two terms that point at the held direction, `intent` and `goal`, after the preset (default 1; 0 = safety only; admission untouched) |
| `--max-age N` | drop spawns older than N seconds (default 2.0; the ring is an event queue) |
| `--lifetime N` | freeze samples past N seconds (default 2.0; `ProjDesc.Lifetime` is not on the wire) |
| `--max-threats N` | trajectory cap, nearest first (default 96) |
| `--cull N` | spawn-to-player cull, world units (default 40) |
| `--gap-units degree\|radian` | `AngleGap` units (degree is the measured convention) |
| `--ignore-owner N` | drop an owner id (repeatable; the wire has no local-player id) |
| `--source auto\|ring\|mem` | threat source: memory when armed (default), wire only, or memory only |
| `--no-grid` | ignore `drelayMapGrid`: the pre-grid A/B (`PathPlanner` says `NoGrid`) |
| `--dump-threats` | one line per threat per decision |
| `--speed-table PATH` | per-owner-type speeds for the wire fallback |
| `--log PATH` | one line per decision, plus hits and, with the flag, threats |
| `--dry-run` | decide and log, never write the command cells |

## Exit codes

`0` ran to completion / `1` bad command line or selftest failed / `2` a block is missing or is
not the probe's / `3` the movement integrator is not hooked / `4` `drelayState` lost its magic /
`5` the probe stopped publishing.

## Tests

`Test-DodgeHost.ps1` is the host's offline coverage: the 62 in-process `selftest` checks (the
adapter, the fan/hit model, the speed table, the live set's keying/removal/re-anchor rules,
collision radius/damage, own-shot exclusion with and without the ownership pair, the
health clamp and the liveness guard, the `--disc-margin` arithmetic, the motion-aware
threat gate, the snapshot-median disc fallback, the input-frame calibration, the
`PathPlanner` wall/detour/NoGrid checks and the world-generation identity check), the `sim`
live loop, and `read` against
memory-mapped blocks this script builds with the probe's layout — including the hit-ring
offsets, a hit that must prune its threat, the `--dump-threats` line, a `--speed-table` that
must change the predicted position, a version-2 `drelayProjMem` fixture whose two records name
one enemy and one own shot (only the enemy may become a threat), and a version-1 fixture that
must stay hostile because ownership is unknown. The `read` layer is the one that catches a
field that moved: selftest and sim would both still pass while every live decision was wrong.
It also builds a `drelayMapGrid` window and asserts both sides of the copy: the block's header
and origin arrive as a `CollisionWindow`, the player's cell `Walkable()==1`, the fixture wall's
cell `Walkable()==0`, and `--no-grid` turns the same frame into the pre-grid path.
