# HANDOFF 2026-12-09 — the managed dodge algorithm, ported to the AOT host

**Branch:** `feat/autododge`. **This page supersedes the sensor assumptions in**
[`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md) §2.2/§2.3: the
player model, the intent, the actuator's speed multiplier and the `stand` policy are now the
managed build's own algorithm rather than the host's earlier simplifications.

**Where this stands.** `hook/managed` is the reference implementation, and the host already
compiles four of its files **by source** — `DodgeSnapshot.cs`, `DodgeSolver.cs`,
`PathPlanner.cs` and (new in this pass) `ThreatSet.cs` — so the decision itself is the same
code, not a port of it (`DodgeHost.csproj`). What the NativeAOT build never had is the
managed build's **sensor half** (`DodgeAdapter`, `TrajectorySampler`, `EnemyReader`,
`DungeonMap`) and its **actuator conversions** (`SteeringPilot`). This pass ports every piece
of that half the probe's data can support: the measured player speed and course, the player's
own input as intent, the `MoveSpeed` multiplier, the `stand` → `Stop` policy that the presets
carry, and the old admission test (`CouldReach` + the linearity gate). Offline: **33/33 host
selftest, 28 host checks, 64 probe checks, 0 failed.** What cannot be ported yet is named in
§3 with the offset or read it needs — that is the honest end of the current sensor.

---

## 1. The algorithm, as the managed code states it

The reference pipeline is `DodgeAdapter.OnFrame` (`DodgeAdapter.cs:1033`). One frame, in order:

| # | step | where |
|---|---|---|
| 1 | **measure the frame that just ended** — player speed and course from the displacement | `UpdateSpeed`, `DodgeAdapter.cs:1579` |
| 2 | build the snapshot: position, radius, health, dead, safe, **intent**, **course**, grid | `DodgeAdapter.cs:1076-1138` |
| 3 | fill threats: sample each live projectile, key it, **admit it only if it could reach** | `FillThreats` `:1347`, `CouldReach` `:1405`, `TrajectorySampler.FillSamples` `:540` |
| 4 | fill enemy bodies, portals, quests, farmer/route goal | `:1145-1280` |
| 5 | **decide** (the shared solver) | `DodgeSolver.Decide` |
| 6 | publish the command — heading, **speed multiplier**, or `Stop` | `Publish` `:1667` |
| 7 | count and log | `Record` `:1727`, `DecisionLine` `:1868` |

Two facts in that pipeline are easy to miss and both are now implemented:

- **The intent is a world heading.** `World.cs:12692` computes
  `angle = GameInput.MoveAngle + (-WorldRotation + aimOffset)`, so the snapshot's intent is
  `MoveAngle - WorldRotation` — an input-frame number converted into the world frame the
  bullets live in. The mirror on the way out is `MoveAngle = worldHeading + WorldRotation`
  (`SteeringPilot.cs:76-95`).
- **`updateSpeed` runs first, on the frame that just ended.** The displacement between this
  tick and the last was produced by the input written one tick earlier, at the magnitude
  published then — so the divisor is the *previous* `SpeedScale` (`:1593`).

## 2. What is now ported (and how it is wired)

### 2.1 `PlayerMotion.cs` — the measured speed and course

A direct port of `DodgeAdapter.UpdateSpeed` with its constants: `NominalSpeed 8.2`,
`MinStepForSpeed 0.02`, `MaxStepForSpeed 5.0`, `MinSpeed 0.5`, `MaxSpeed 40.0`,
`CourseHoldFrames 6`, and the floored divisor (`scale > 0.34 ? scale : 1.0`).

Why it matters more than it looks: `DodgeSolver.Decide` computes
`budget = SpeedPerSecond * frameSeconds` and refuses any candidate whose first step exceeds it
(`DodgeSolver.cs:1104`). The host used to pass a constant `--speed 10`; a slowed character was
credited with reach it did not have, and the dodge could choose a step the client never takes.
The course is what the "keeps its course" goal is built from (`DodgeSolver.cs:1013`).

`--player-speed` is only the estimate until the first measured step; `--speed` is now documented
as the **wire model's** default projectile speed, because the two are different quantities that
happened to share one option.

### 2.2 The player's own input → the solver's intent

`StateProbe.cpp` now reads the player's input **at the movement-integrator entry, before it
writes any command**, through the two hops the integrator itself walks (`World+0x278 →
GameScene+0x2D0`): `MoveAngle` (`+0x184`), `Moving` (`+0x17B`), `MoveSpeed` (`+0x170`) — the
offsets `DIRECT-CALL.md` §3 measured from the 5.9.0 disassembly. It publishes them in
`drelayState` (320/324/328, plus `cmdScale` 332 and the read's `inputValid` 336) and logs
`input read angle=… moving=… speed=… (MoveAngle=+0x…)` once, plus `input … valid=…` on the
periodic line.

The host fills `PlayerView.Moving`, `IntentValid` and `IntentRadians`:

- **`IntentValid` requires `Moving`**, not merely a readable angle. The probe writes `MoveAngle`
  when it steers, so a read that ignored `Moving` could hand the solver the dodge's *own*
  previous heading as "what the player asked for" — the loop the old adapter could not close
  because it read at a different point in the frame. `Moving` is the client's own flag, read
  before the write.
- **`IntentRadians = Normalize(MoveAngle - --rotation)`.** The managed build read
  `World.WorldRotation` (a class static the AOT probe cannot reach); the measurement on record
  is **0.0 on every logged frame** (`INPUT-ACTUATION-SPEC.md` §6.3), so `--rotation` defaults
  to 0 and exists so a run with a rotated camera can be corrected without a rebuild. The same
  number is the mirror on the way out: `Publish` writes `Normalize(worldHeading + rotation)`,
  which is exactly `SteeringPilot.cs:76-95`'s conversion. With the measured 0.0 both are the
  identity, so the default path is unchanged.

### 2.3 The command path: the speed multiplier and `Stop`

`DodgeAdapter.Publish` is now the host's `Publish`, including its `StandStops` policy:

| decision | command | what the probe writes |
|---|---|---|
| `Move` | `cmdSteer=1`, `cmdAngle`, `cmdScale=SpeedScale` | `Moving=1`, `MoveSpeed=scale` |
| `None` + `StandSafe` + `StandStops` | `cmdScale=0` | `Moving=0` (the managed `DodgeCommand.Stop`) |
| anything else | `cmdSteer=0` | nothing; the player's own input stands |

`StandStops` is a **preset** property, exactly as in the managed build: `balanced` (the host's
default) and `evasive` set it; `assist` does not. So "the dodge stops you when standing is
safer" and "the dodge never touches your movement for a stand" are now one switch, not a code
path. The floor (`cmdScale <= 0.05` means stop) is deliberate: `MoveSpeed` is a multiplier, and
a tiny non-zero one would creep.

### 2.4 Admission: `CouldReach` and the linearity gate

- `ProjMemThreats.CouldReach` is `DodgeAdapter.CouldReach` **verbatim** (including the
  `radius + 2 u` near-start clause): a path that never meets the player's disc inside the
  horizon is not a threat. `Unreachable` counts these.
- `Trajectory.Projectable` is now `LinearityGate.IsLinear(...)` — the managed sampler's own last
  line, from the now-compiled `ThreatSet.cs`. A stationary record answers **false** ("no
  direction to project along"), which is the case the gate exists for.

`ThreatSet`'s retirement rules (min-age grace, two-strike, zone invalidation) are the other half
of that file, and the AOT host does not need them: the managed sensor's enumeration could lag the
object graph by a frame, while the memory walk's live set is the graph. A bullet absent from
`drelayProjMem` is gone, and the zone generation is what retires the identity across a map
change. The file is compiled for the gate, not for a reconcile loop the host does not have.

### 2.5 Order

`DodgeLoop.Loop` measures the player (`_motion.Update`) *before* building the snapshot, which is
the managed order and the reason the divisor can be the previous frame's scale.

## 3. What is NOT ported yet, and what each needs

These are the old algorithm's inputs that the probe cannot provide today. Each is a known
measurement, not a design gap:

| managed input | what it changes | what it needs |
|---|---|---|
| `TrajectorySampler` samples `Projectile.GetPosition(desc, age+s·30, sin, cos)` | the nine curved/anchored families' paths | the `ProjDesc` pointer + a **direct call** to `GetPosition` (DIRECT-CALL.md's machinery), or a family classifier. Today the host uses the observed position + measured velocity, which is exact at t=0 and tangent-honest for the horizon |
| `into.Radius` (`Desc.Size`), `into.Damage` (`Desc.Damage`) | the collision disc; the **escape gate** (`ProjectedUnavoidableDamage > health·LethalFraction`) | a node/desc field. With `Damage = 0` a memory-sourced threat set can never trigger `Escape` — the single most consequential gap. **DONE 2026-12-10:** `Projectile.Radius` and `Projectile.Damage` are read and published ([`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md)) |
| `HitsPlayer`, `LocalSeedDerived` | the client's own exclusion of the player's shots (51.8 % of one old run's threats) | two booleans on the node; the `0x180`-byte dump is the input |
| `Player.Radius`, `Player.Dead`, `World.IsSafeArea` | the disc, the dead/safe gates | player node offsets / a world flag; today radius is a config value, dead is `health == 0`, safe is false |
| `RefreshGrid` (the client's collision grid) | rules 1/2/3: the dodge never chooses through a wall | the grid array + `Tilemap` offsets (`DungeonMap.cs` is the managed reader). Without it the solver's wall rules degrade away and the client's own collision stops the character. **DONE 2026-12-10:** the probe decodes `MapInfo`/`Tiles` into `drelayMapGrid` and the host supplies `Grid`; see [`COLLISION-GRID.md`](COLLISION-GRID.md). The `Tilemap.NoWalk` half remains out of scope |
| `EnemyReader.Fill` | rule 7: the dodge does not stand inside a mob | `World.GetEnemies()`'s layer, or a second learned MethodTable |
| `PortalReader` / `QuestReader` / `Farmer` / `RouteRuntime` / `SteeringPilot` | the locomotion features (lobby, farm, route, pilot plans) | those modules' own reads; none is part of the dodge decision |

The full inventory of the old build's modules and what each does is
[`HANDOFF-20261209-AUTODODGE-LIVE.md`](HANDOFF-20261209-AUTODODGE-LIVE.md) §1 and
[`DODGE-ALGORITHM.md`](../general/DODGE-ALGORITHM.md).

## 4. Offline coverage

- **`DodgeHost selftest`: 33/33.** Nine new checks for the port: speed from consecutive
  positions, the written-scale divisor, a blocked frame holding speed and course for exactly
  `CourseHoldFrames`, `Normalize`, the command-conversion mirror, `CouldReach` (crossing admitted, passing refused), and
  `Projectable` (moving true, stationary false). The command check now asserts the three-way
  `Move` / `StandSafe+StandStops` / nothing mapping.
- **`Test-DodgeHost.ps1`: 28 checks.** The fabricated `drelayState` now carries the input
  fields; `read` must print them, and a one-second **live** run (no `--dry-run`) must leave
  `cmdSteer=0` and a real `cmdScale` in the block — the release and the multiplier, end to end.
- **`Test-StateProbe.ps1`: 64 checks.** The fabricated world now has the scene → input chain the
  integrator resolves, and the detour must log `input read angle=1.25000 moving=1 speed=0.7000`
  with `valid=1` — i.e. the whole `World+0x278 → scene+0x2D0 → fields` read is covered offline.

## 5. The next live run

The live run is the one in
[`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md) §3, with three
new lines to read:

```
input read angle=… moving=… speed=… (MoveAngle=+0x184 …)     # the intent source resolved
input angle=… moving=… speed=… valid=1 cmdScale=…            # per snapshot; valid=1 is required
dodge … spd=8.2 intent=90.0 course=… src=mem                 # the measured model, in the summary
```

What to check, in order:

1. **`valid=1` and `moving` tracking the keyboard.** Hold a direction: `moving=1`, `angle` = the
   input-frame heading. Release: `moving=0`. If `valid` stays 0, the read path failed and the
   intent is inert (the dodge still dodges, it just cannot yield to the player).
2. **`spd=` is a number the character actually has.** Walk in the open: it should settle near
   10; with a slow effect it should follow it down. A `spd` pinned at 8.2 means the measurement
   never fired (the positions are not moving — check `src=` and the player position in the log).
3. **`intent=` and the camera.** `intent` should equal the direction held on the keyboard. If it
   is off by a constant, that constant is `WorldRotation` — set `--rotation` to it and the
   command frame is corrected too. This is the one assumption the AOT build cannot read.
4. **`cmdScale`** must appear as 0.35/0.7 on some frames (a dodge that only ever walks at 1.0 is
   the solver never using a partial step) and as `0` on a `StandSafe` frame with the balanced
   preset, with `steer=1` in the decision log.
5. **The `stand` policy.** With `--preset balanced` the character must stop on a `stand`; with
   `--preset assist` it must not. Same run, two presets, is the A/B.

**Failure branches:**

1. `valid=0` for the whole run → the input read: check `input read …` appears at all (the
   `MoveAngle` offsets are the 5.9.0 measurement; a new build moves them) and whether `hook=1`
   (the read lives in the integrator detour).
2. `moving=1` forever with no keys held → the read is seeing the probe's own write. That cannot
   happen while the read stays before the write; if it does, the detour's write has moved.
3. `spd=8.2` all run → no displacement was measured: the player is not moving (fine) or the
   position read is frozen (`player` in the summary).
4. `cmdScale` never leaves 1.0 → the solver's partial-step answers are being dropped: check that
   the probe's `cmdScale` offset matches the host's (332) and that `cmdScale` in the log is not 0.
5. The character walks at full speed on a `StandSafe` frame → `Stop` is not reaching the input:
   `cmdSteer=1 cmdScale=0` in the block, and the probe's `moving=0` branch.
6. The character walks in a direction that is not the commanded one, consistently → the camera
   frame: `--rotation` is the `WorldRotation` the AOT build cannot read. The residual between
   the logged `heading=` (world) and the observed course (`course=`) is its measurement, and it
   is also readable as `MoveAngle` while a key is held.

## 6. The code, in one paragraph

`hook/tools/DodgeHost/PlayerMotion.cs` (the `UpdateSpeed` port); `DodgeLoop.cs`
(`_motion.Update` before the snapshot, `IntentRadians`/`IntentValid`/`Moving`, `ShouldStop`,
`Publish` with the scale, `Normalize`, `--player-speed`/`--rotation`); `HostOptions.cs`;
`ProbeMemory.cs` (`SharedState.Input*`/`CmdScale`, `StateBlock.SetCommand(angle, steer, scale)`,
offsets 320-336); `ProjMemThreats.cs` (`CouldReach`, `Projectable` via `LinearityGate`);
`DodgeHost.csproj` (`ThreatSet.cs` now compiled by source);
`hook/tools/native/StateProbe/StateProbe.cpp` (the input read + publish at the integrator entry,
`cmdScale` as `MoveSpeed`, `cmdScale <= 0.05` as the managed `Stop`); `StateHost.c` (the
fabricated `World+0x278 → scene+0x2D0 → input` chain).

## 7. Open work, in priority order

1. **`Damage` and `HitsPlayer`** (escrow: the escape gate and the self-shot filter). Both are
   node fields; the `0x180`-byte `bullet-first`/`bullet-peer` dumps already in runs 6-10 are the
   input to derive them, and run 10 gives a third sample. This is the highest-value remaining
   sensor read. **DONE 2026-12-10** (the full `0x5a8` node, not `0x180`):
   [`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md).
2. **The collision grid** (walls). Without it the solver's rules 1/2/3 are inert and the client's
   own collision is the only wall handling — a dodge that grinds against a corner.
   **DONE 2026-12-10:** [`COLLISION-GRID.md`](COLLISION-GRID.md) — wire-decoded window,
   `drelayMapGrid` → `DodgeSnapshot.Grid`; `NoWalk`/void is the named remainder.
3. **`GetPosition` families.** With `Projectile.GetPosition` called directly the host's
   trajectories become the client's own; the observed-velocity model is the honest stopgap.
4. **Enemy bodies** (rule 7) — `World.GetEnemies()` or a second learned table.
5. **Player radius / dead / safe** — the cheap remaining fields.

---

## 8. The first live run, and the defect it found

`projmem11-20261209-172141` (`dodge.log`, 7 571 decisions over 151 s at 50 Hz) and its probe log
`dodgerun-projmem11-20261209-172046`. The operator's report: *"projectile/danger detection is a
bit off, it is possible to manually walk into a projectile and the autododge does not dodge as
much as it could … worse than the JIT implementation."*

**What the run shows.** `src=M` on every frame (the memory walk decided), zone 3 throughout,
`mt=0x7ff76ed10db0` with `count` 6-8 and `vel` 4-6 (the reader working), threats present on
4 911 of 7 571 frames (max 9), 15 hp drops. So detection existed and the dodge did move
(`steer=1` on 2 902 frames, `Move` on 2 841, `cmdScale` 0.35/0.7 used on 1 153). And yet:

```
spd  mean 37.6, max 40.0, min 8.2        # 40 u/s is the PlayerMotion clamp
player displacement per host frame:  zero on 7 430 of 7 570 frames, 2-8.6 u on the rest
probe:  moves=807-817   (wire Move packets)      projmem frames≈14 352  (walks)
```

**The defect: the dodge steered on the wire's player position.** `drelayState.playerX/Y` is the
`Move` packet's position and updates at ~5 Hz; the managed adapter read `Player.Position` from
the object every frame (~52 Hz). Two consequences, both exactly what the operator felt:

1. **Every distance was computed from a stale character.** A bullet about to reach the player
   looks far away when the position it is measured against is up to 200 ms and several units
   behind — so the frame reads `NoThreat`/`IntentSafe`. 13 of the 15 hits landed on frames
   whose decision was `NoThreat` (1-2 threats visible, none "reaching").
2. **The speed measurement was garbage, and pinned at its ceiling.** A 2-8 u jump divided by one
   20 ms frame is 100-430 u/s, clamped to 40 — thirteen times a real walk. The solver's
   candidate budget is `SpeedPerSecond * frameSeconds` (`DodgeSolver.cs:1104`), so it believed
   it could outrun anything, which is precisely "does not dodge as much as it could". The old
   `Hysteresis`/`IntentSafe` verdicts are then built on that false reach.

**The fix.** The walk already reads the live player position on every tick
(`PmReadPlayerPos`, the same `World+0x3E8 → Player+0x148`); it now publishes it as the
authority:

- `drelayProjMem.playerOK` at `+108`: the object read succeeded this walk. A failed read
  publishes `(0,0)`, and the flag is what stops a host steering the character to the origin.
- the periodic line carries `pok=N ppos=(x,y)`, so the two positions can be compared after a
  run;
- `DodgeLoop.PreferLivePosition` uses the walk's position when `playerOK`, else the wire's;
  `PlayerMotion` updates **only** from the live source (a 5 Hz position must not be measured);
- the speed divides by the **unclamped** frame time: the solver's `FrameSeconds` stays clamped
  to 1/30 so a stalled frame cannot buy a huge candidate budget, but clamping the *measurement*
  turns a 100 ms stall into a 3x speed;
- liveness gains `drelayProjMem.frames` as a witness — a quiet second (standing still, nothing
  received) froze `moveSeq`/`sendFrames`/`recvFrames` and degraded 199 of this run's frames,
  while the walk publishes every logic tick;
- the decision log carries `pos=L|W`, so the next run says which source decided, per frame.

Offline: 33/33 host selftest (four new checks: the position preference with a failed read,
the walk's counter keeping a quiet client alive, the blind rule, and the ring's freshness test),
28 host checks (the fabricated block's wire player is now deliberately wrong, and the decision
must still put the threat 5.00 u away), and 64 probe checks (`pok=1 ppos=…`).

### 8.1 The second finding: a walk that learns a static class is silently blind

The capture the operator pointed at (`projmem11-20261209-164357`) is a different failure, and
it is not the consumer's: the learning pass picked the **static anchor class** again.

```
projnear spawn=(104.09,126.16) ang=5.933 n=1 | 0x7ff70975b1b0@13.09 dir=(0.00,1.00)
projfind mt=0x7ff70975b1b0 LEARNED from 7/7 votes moved=0 after 2594 frames watched=0.76s
          (of 1 tables: 0x7ff70975b1b0:7/0)
projmem bullets n=12 first=(120.744,113.912) vel=(0.00,0.00) mt=0x7ff70975b1b0
projmem vel NONE: 181 frames of 6 bullets with no velocity (prevmiss=27 … same=2633)
… then count=0 for the remaining ~29 000 walks
```

`moved=0` means the movement rule could not choose (no second table voted), so the **vote
fallback** decided on 7/7 ballots — the same failure runs 3/B/5/7/8 recorded, from the class
standing at the announcements with `dir=(0,1)`. The class that *was* moving
(`0x7ff709767df0` 12-21/18-21, `0x7ff709760bc0` 9-11/11-18) never received a vote: the matcher's
distance gate is still the open item (`listoff=392` / vote geometry, handoff §2 of the reader
page). Note also that `projmove` claims "plus the learned one" but only lists the learned table
when it is already among the top movers, so this log never shows it at all — an instrument gap,
not a decision one.

For a dodge run the consequence is total: `state=2` with `count=0` for ever is a host that
decides `NoThreat` every frame while bullets fly. So the host now guards it:

- **`DodgeLoop.WalkIsBlind`**: armed + no bullets + **the wire has a spawn younger than
  `BlindSeconds` (1.5 s)** + the walk has been empty that long. All four conditions, because a
  quiet zone is not blindness.
- The fallback is the wire ring — the JIT build's own model — so it is never worse than the old
  implementation, and `blind=YES, for N frames` is printed by `DodgeHost read` with `src=R` in
  the decision log.
- **It applies to `--source auto` only.** `--source mem` means memory, blindness included: a run
  that wants to see the walk's defect must not be handed the wire model underneath it.

**What the next run must show.** `pos=L` on essentially every frame, `spd=` in the 8-12 band for
a normal walk (not 40), and the hit frames to carry a threat that the solver calls reaching.
If `pos=W` appears while `projmem state=2`, the walk's player read is failing (`pok=0`) and the
fallback is the wire position — the fix is then `playerxoff`-style, not the host's.
