# HANDOFF 2026-12-09 — the probe, the projectile wire, and the live dodge that comes next

**Written:** 2026-12-09, at the end of the live-session block that began on the evening of
2026-12-08.
**Audience:** the next session. The merge of `feat/aot-direct-call` (`fd734d9`) is **done**
(merge commit `796d519`, §4); the live seam is now the direct actuator. What remains is the
live dodge in §5.
**Read with:** [`HANDOFF-AGENT-HOOK-DEV.md`](HANDOFF-AGENT-HOOK-DEV.md) §15–§16 (the running
state), [`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md) (what the wire carries),
[`NATIVE-OPERATOR-RUNS.md`](NATIVE-OPERATOR-RUNS.md) §E (the operator protocol).

---

## 0. One page

This session took the NativeAOT hook from "a probe that can read the player and steer" to "a
probe that also decodes the projectile stream, logs it durably, and can join each projectile to
the client's own hit report". The measured result: in a real dungeon, enemy projectiles travel
at **~10 u/s median**, hit the player **~0.54 s after spawn** (median), and **25 of 34** joined
hits had at least 0.3 s of flight — i.e. the wire gives the dodge enough time, if it acts on the
spawn.

What is **not** done: the dodge host itself, the `Update` (0x01) decoder (enemies / local object
id), and the AoE projectile tail. A first dodge can be built from what exists; it does not need
the enemy positions.

The immediate work order:

1. ~~**Fetch and merge `feat/aot-direct-call`**~~ — **done 2026-12-09 (`796d519`)**, see §4. The
   live seam is now the direct actuator (no `SendInput`); `hook=1` is written by `Start-LiveRun.ps1`.
2. **Prove the merge** — `Test-StateProbe.ps1` (22 checks), `Test-NativeTools.ps1`, then a
   Nexus smoke run (`Start-LiveRun.ps1`) and check `spawn`, `projectiles frames=`, and a
   steering command still behave.
3. **Build the first dodge** — §5: a host that reads `drelayState` + `drelayProjectiles`, picks a
   perpendicular escape from recent aimed spawns, and writes `cmdAngle`/`cmdSteer`. Test in the
   Nexus, then in a dungeon. Compare `ProjHit` counts before/after with `hit_join.py`.

---

## 1. Repo state at handoff

- Branch `master`, clean tree; the code state is **`4206bd6`** (this document is one commit on
  top of it). Nothing is staged or untracked except ignored scratch.
- The session's commits, oldest first:

| commit | what it is |
|---|---|
| `6fcf916` | focus guard while steering; `Walk-To.ps1`; `Start-LiveRun.ps1`; `wire_projectiles.py`; HANDOFF §16 |
| `57f3db4` | `0x56` decoded **in the DLL** into the `drelayProjectiles` ring; `Read-Projectiles.ps1`; C++ varint sign fix |
| `d58dfa5` | Windows PowerShell 5.1 compatibility in the injection module and the float readers |
| `9c1a8fc` | durable `spawn` lines (`spawnlog=1`) and rejection reasons |
| `9520679` | `wire_projectiles.py` now reads `Game_Slave#` sessions; corpus 6 654/6 697 |
| `0fe6c8a` | keep an aoe frame's projectiles (`AOE-SKIP`); `player=(px,py)` on every spawn line |
| `4206bd6` | `hit_join.py`; `ProjHit` (0x66) field order; measured speed/flight |

- Binaries in `hook/tools/native/StateProbe/bin/` are built from `0fe6c8a`+ and were live-tested
  after that build. They are build artifacts (git-ignored); rebuild after the merge.
- **The live client from the last capture is still running** (pid 14364 at handoff, a dungeon
  session). The probe's `seconds=1800` will end it; treat it as disposable. Do not start a live
  dodge on it without the operator's agreement (§5.4).

## 2. What the hook can do now

| capability | mechanism | proof |
|---|---|---|
| frame callback | IAT detour on `QueryPerformanceCounter`, site `0x2c60e5`, ~59 Hz | `state-*` logs |
| wire tap | `recv`/`send` hooked by ordinal; Telepathy frames reassembled | `Test-StateProbe.ps1` |
| player position / HP | the client's own `Move` (0x4a) and `GmHealthUpdate` (0x46) | live logs |
| steering | `MoveAngle` found by W→A→S behavioural scan; written at the frame anchor | four headings at residual −0.0000 |
| **focus guard** | the client gates input on focus; `ControlThread` takes its own window back while `cmdSteer` is set (`focusguard=1`), re-asserts the key, publishes `focus`/`held` | four headings with no manual focus |
| **projectile spawns** | `Projectiles` (0x56) walked in the recv hook, published to `drelayProjectiles` (+ durable `spawn` lines with `spawnlog=1`) | 22 offline checks; live dungeon 391 frames/451 spawns, 0 rejects |
| **hit join** | `ProjHit` (0x66) matched to spawns by `ProjectileId = StartId + bulletIndex` | 34 enemy hits joined on `hits-20261209-003744` |
| waypoint walking | `Walk-To.ps1` over the shared seam | 20.21 u in 2.03 s, arrived 0.21 u inside tolerance |

Code map:

- `hook/tools/native/StateProbe/StateProbe.cpp` — the DLL: hooks, `Shared`, `ProjShared`,
  `ParseProjectiles`/`ReadProjectile`, `ControlThread`, discovery, `PushProjectile`/`spawn` log.
- `hook/tools/native/StateProbe/StateHost.c` — offline harness; replays a real 0x56 frame, a
  real 3-projectile+aoE frame, Move and HealthUpdate over loopback.
- `hook/tools/native/StateProbe/Test-StateProbe.ps1` — 22 checks, no game.
- `hook/tools/native/wire_projectiles.py` — the Python reference decoder (strict exact walk).
- `hook/tools/native/hit_join.py` — spawn→hit joiner; flight/distance/speed.
- `hook/tools/agent/` — `Start-LiveRun.ps1`, `Enter-World.ps1`, `Steer-Live.ps1`, `Walk-To.ps1`,
  `Read-Projectiles.ps1`, `Drelay.Inject.psm1` (all run under PowerShell 5.1 **and** 7).

## 3. The wire facts this session added

These are the claims the next session can build on. Detail and caveats are in
[`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md).

1. **`Game_Slave#N` is a different session prefix.** A dungeon instance's traffic is logged
   under `Game_Slave#37`, not `Game#37`. The first decoder silently skipped every dungeon
   frame because of it. Any future log parser must accept `[\w-]+#\d+`.
2. **`AngleGap` is a float** (`GameProjectile.Read`), and the live values are **degrees** —
   45, 72, 90 next to `Amount` 8, 5, 2. The first prose table said `u8` and implied radians;
   both were wrong.
3. **`Projectiles` (0x56) never updates a projectile after spawn**; the client re-simulates.
   The spawn record (position, angle, spread, owner, startId, index) is all the wire has.
4. **`ProjHit` (0x66, `GmHit`) is the hit ground truth.** Field order, derived from
   `GmHit.Read` and confirmed by joining live data:
   `Time varint → ProjectileId varint → ObjectId varint → PlayerProj bool`.
   `ProjectileId = StartId + bulletIndex`; `PlayerProj == false` means an enemy projectile hit
   the local player. The client only sends it for hits on the local object.
5. **Measured, `hits-20261209-003744`** (34 joined enemy hits, capture still open when joined):
   flight **0.13–3.61 s, p50 0.54 s**; spawn→player distance 0.94–16.27 u (p50 5.5); average
   speed **4.1–19.1 u/s, p50 10.4** (owner type 1136 ~4.8 u/s). **25/34 had ≥0.3 s of flight**;
   the player walks ~10 u/s, so a 0.3 s reaction buys ~3 u of lateral movement.

Caveat on the speed numbers: distance is measured at **spawn time** against the player's last
5 Hz `Move` position, and the hit is timed by the relay's receipt of the client's `ProjHit`.
Treat them as average-speed estimates per hit, not a per-family constant. They are enough to
pick a default (10 u/s) and a slow-family exception.

## 4. Merging `feat/aot-direct-call` (`fd734d9`)

**Done, 2026-12-09 (merge commit `796d519`).** The branch was one commit (`fd734d9`) on top of
merge-base `a8c4c4d`, with `master` eight commits ahead of that base. It is a real 3-way merge,
not a fast-forward. Resolution decisions worth keeping:

- **`StateProbe.cpp` keeps both halves.** The projectile ring (`ProjShared`, `ParseProjectiles`,
  `PushProjectile`, `spawn` log) is untouched and still frame-source agnostic. The direct-call
  block (`worldPtr`/`gameInputPtr`/`hookState`/`hookHits`/`cmdCall`/`callCount`/`driveWrites`/
  `last*`/`playerPosOk`) sits at its authored offsets **200–268**; this side's steering
  diagnostics (`steerCopies`/`focus`/`held`) were moved to **272/276/280**, and `static_assert`s
  now pin every offset the PowerShell hosts read. `Drive-Live.ps1` therefore needed no offset
  change; `Steer-Live.ps1` (and its layout comment) did.
- **The live actuator is the direct call.** `ControlThread` no longer sends keys and no longer
  fights for the foreground: it is bookkeeping only, and the integrator detour applies
  `cmdAngle`/`cmdSteer` by writing `GameInput` on the client's own tick. The one-shot `steer=1`
  validation drives through the same path. `SendInput` remains only in discovery and watch mode,
  which use the keys to *find and calibrate* `MoveAngle` — they are measurement tools, not the
  live seam. The frame-anchor `MoveAngle` write is now a fallback for `hook=0`/hook failure.
- **PowerShell 5.1 wins where the two sides differ.** `Drelay.Inject.psm1` keeps the `IntPtr`
  P/Invoke signatures (the operator's shell); `Launch-Game.ps1` keeps the `E:` client path (the
  branch's `C:\Program Files (x86)\Steam` default is that machine's, not the operator's).
  `Read-Memory.ps1` keeps the branch's `[UIntPtr]::new([uint32]…)` casts, which are also 5.1-safe.
- **`StateProbe/README.md` was a binary conflict** because the base file had a stray NUL; it was
  resolved as text (ours plus the branch's direct-call section).
- **`HANDOFF-AGENT-HOOK-DEV.md`** keeps both appended sessions: this side's is §16, the
  direct-call session's is renumbered §17.
- **Docs that must not regress:** `WIRE-STATE-SPEC.md`'s `AngleGap`-as-float and `ProjHit`
  corrections are untouched (the branch did not edit that file).

Post-merge acceptance run here: `build.ps1` clean, `Test-StateProbe.ps1` **22/22 PASS**,
`Test-NativeTools.ps1` **all PASS**, and every agent script parses under both Windows PowerShell
5.1 and pwsh 7. The live Nexus smoke (`Start-LiveRun.ps1`, `Read-Projectiles.ps1`,
`Steer-Live.ps1`) is still an operator step — `Start-LiveRun.ps1` now writes `hook=1` and
`hookrva=0x45b350`, and `Steer-Live.ps1` prints `driveWrites`/`hookState` so a run can tell
"the hook is missing" from "the write did nothing".

### 4.1 The original work order (kept for the record)

**State at handoff:** the commit is not in this checkout and no `feat/aot-direct-call` ref exists
locally or under `origin/` as fetched. Nothing has been merged. Start by looking at it:

```powershell
git fetch --all
git log --oneline --stat -20 origin/feat/aot-direct-call
git diff --stat master...origin/feat/aot-direct-call
```

Before merging, answer one question from that diff: **does it replace the IAT hook with a direct
call, or add a second path?** The design of the world-state layer does not depend on it — keep
the distinction:

- `ParseProjectiles` / `ProjShared` / `PushProjectile` / the `spawn` log are **pure consumers of
  a frame pointer + length**. They must not care how the frame arrived.
- The hook mechanism lives in `HookModuleIat`, `State_Qpc`, `OnFrame`, and the anchor table. If
  direct-call changes where the frame is observed, move the `OnFrame` call to the new site and
  leave the parser untouched.

Likely conflict points, in order of risk:

| file | why it may conflict | merge rule |
|---|---|---|
| `hook/tools/native/StateProbe/StateProbe.cpp` | both sides touch the hook path; this side added `ProjShared`, `ParseProjectiles`, `ControlThread` focus logic, `Shared` fields | keep both; port the parser to the new frame source, do not reimplement it |
| `hook/tools/native/StateProbe/Test-StateProbe.ps1` | check count is now 22; a direct-call branch may add its own checks | keep every check; renumber only the report text |
| `hook/tools/agent/Drelay.Inject.psm1` | injection/hooking changes may change how the DLL is loaded | prefer the working 5.1-compatible `IntPtr` version unless the branch fixes something real |
| `hook/tools/agent/Steer-Live.ps1`, `Read-Projectiles.ps1` | both read `Shared`/`ProjShared` by offset | if the branch changes the structs, update offsets **and** `static_assert`s together |
| `docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md` | both sides append sections | keep both, renumber; this session's section is §16 |
| `docs/hook/aot/WIRE-STATE-SPEC.md` | this side corrected `AngleGap` and added `ProjHit` | the corrections win; do not let a stale table return |

Post-merge acceptance, in order:

```powershell
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1        # 22 checks expected
.\hook\tools\Test-NativeTools.ps1                          # image tools, unchanged by this work
.\hook\tools\agent\Start-LiveRun.ps1 -Tag postmerge -Seconds 600
# after it prints LIVE RUN and ~30 s of Nexus traffic:
.\hook\tools\agent\Read-Projectiles.ps1 -Last 5            # Spawns > 0, Rejected 0
.\hook\tools\agent\Steer-Live.ps1 -Angle 0 -Seconds 1      # must move, not just write
```

If `Steer-Live` writes but does not move, read `focus`/`held` from `Steer-Live -Read`: that is
the focus gate, not the merge.

## 5. Next task: the first live dodge

> **STATUS — built 2026-12-09, the same day.** The host exists as
> [`hook/tools/DodgeHost`](../../../hook/tools/DodgeHost) (a C# host that compiles the legacy
> solver's own source), the operator surface is
> [`hook/tools/agent/Dodge-Live.ps1`](../../../hook/tools/agent/Dodge-Live.ps1), and
> `Test-DodgeHost.ps1` is green (13/13 selftest, then 10 harness checks over the synthetic
> loop and a real-offset read). **No live dodge run has happened.** §5.5 records what shipped
> and what is still unproven; [`HANDOFF-AGENT-HOOK-DEV.md`](HANDOFF-AGENT-HOOK-DEV.md) §18 is
> the session record. The design below is kept as written, because it is what the host was
> built against.

### 5.1 Data the host has

- `drelayState` (offsets in `Steer-Live.ps1`): `playerX` 56, `playerY` 60, `health` 80,
  `moveSeq` 64, `cmdAngle` 188, `cmdSteer` 192, plus `steerCopies` 196, `focus` 200, `held` 204.
  The player updates at 5 Hz from `Move`; `moveSeq` tells you whether a sample is new.
- `drelayProjectiles` (`Read-Projectiles.ps1`): header 0 magic, 8 pid, 16 head, 24 count,
  32 frames, 40 rejected; records at **48 + i*80**, ring of 256. Fields: qpc(0), x(8), y(12),
  angle(16), angleGap(20), ownerId(40), startId(44), ownerType(48), damage(56), flags(68),
  index(72), slotIndex(73), amount(74). `qpc` is `QueryPerformanceCounter` — the host must get
  the frequency (P/Invoke `QueryPerformanceFrequency`) to compute an age, or simply track `head`
  as a cursor and treat newly seen records as "arrived now".
- There is **no projectile speed on the wire**. Use 10 u/s default, 4.8 u/s for owner type 1136
  (from §3.5), and treat `AngleGap` as degrees.

### 5.2 A policy that fits the data

The first version should be a **perpendicular escape**, not a pathfinder:

1. Collect spawns with age < 2.0 s within ~30 u of the player.
2. For each, compute the angle from the spawn to the player and compare with the spawn's
   `angle` (wrap to ±π). Keep threats whose error is within ~35° **or** whose current
   extrapolated position is within ~3 u of the player's path — a fan's outer bullets matter.
3. Time-to-impact `tti = distance / speed`. Ignore `tti > 1.2 s` (re-plan next tick) and
   `tti < 0.05 s` (already past).
4. If any threat has `tti < 0.6 s`, command the player→spawn vector rotated ±90°: choose the
   side with the larger minimum distance to the other threat lines, and prefer continuing the
   current heading when it is already safe.
5. Command for ~200 ms, then re-evaluate; release `cmdSteer` when the threat set empties. The
   probe holds the movement key and releases it when the command drops.

This deliberately reuses the probe's existing seam and none of the legacy solver. If it works,
the next step is to run the real `DodgeSolver` (the C# pure-data core, N5) behind the same
interface; the spawn records are already the snapshot it wants.

### 5.3 Where to build it

- Keep the first host in `hook/tools/agent/` as `Dodge-Live.ps1`, for the same reason the other
  seams are PowerShell: a crash is a script error, not a game death. A 50 ms loop over 256
  records is well inside budget; the state is 5 Hz anyway.
- If the PowerShell loop is too coarse, the second version is a C# host reading the two
  mappings, or a `StateHost`-style EXE; do not put the policy inside the DLL yet.

### 5.4 Safety and the operator

- The dodge **steers the character**. It must be started with the operator's agreement.
  **Superseded 2026-12-09, by the operator's decision: no Nexus dry run -- go live first,
  directly in a dungeon.** A `-DryRun` cannot answer whether the integrator applies the
  heading, and Nexus geometry is not the geometry the dodge exists for;
  `hook/tools/agent/Start-DodgeRun.ps1` pauses for the operator to be in position and then
  hands the heading over. The write path is proven offline by `DodgeHost sim` instead.
- **The focus bullet below no longer applies to the live seam.** The actuator is the direct
  movement-integrator call: no key is synthesised and the window is not taken. `focusguard`
  survives only in discovery/watch mode.
- The probe releases the key on every exit path; a host crash must still leave `cmdSteer` at 0.
  Write it in a `finally`. `Dodge-Live.ps1 -Stop` is the recovery for a host killed outright.
- Measure: `ProjHit` count per minute and HP drops from the probe log, before vs after. The
  first dodge is a success if it does not increase hits and does move.

### 5.5 What was built, and what it changes in the design

**The first host is C#, not PowerShell.** §5.3 said to keep it in `hook/tools/agent/` "for the
same reason the other seams are PowerShell: a crash is a script error". The stronger
constraint is the instruction to reuse the old decision code: the tuned behaviour is
`hook/managed/Drelay.Bootstrap/DodgeSolver.cs` (233 KB, with `DodgeSnapshot.cs` and
`PathPlanner.cs`), and the only way to run *that* code is to compile it. A PowerShell host
would have been a second solver. So `hook/tools/DodgeHost` compiles the three source files by
relative path -- the same mechanism `hook/tools/SolverHarness` already uses -- and the
PowerShell layer is the operator wrapper, which keeps the crash-is-a-script-error property for
the thing a crash actually kills: the game's process, not the host's.

| piece | what it is |
|---|---|
| `hook/tools/DodgeHost/DodgeHost.csproj` | net8 console; compiles `DodgeSnapshot.cs`, `DodgeSolver.cs`, `PathPlanner.cs` -- nothing else from `hook/managed` |
| `ProbeMemory.cs` | `drelayState` / `drelayProjectiles` by the offsets the DLL pins; the ring cursor, with the dropped-record count |
| `ThreatBook.cs` | spawn records -> age-anchored, fan-expanded, straight-line `Trajectory`s at the measured speed |
| `DodgeLoop.cs` | the 50 Hz loop: read, decide, publish `cmdAngle`/`cmdSteer`, release in `finally` and on Ctrl+C |
| `SyntheticProbe.cs` | `sim`: the production loop against an in-process probe, which is how the publish/release path is checked without a game |
| `Liveness.cs` | "is the probe still publishing?" from the monotonic counters (`moveSeq`, wire send/recv), because `Shared.frames` is reset before it is published |
| `Selftest.cs` | 16 offline checks on the adapter and the real solver |
| `Test-DodgeHost.ps1` | build + selftest + sim + a real-offset `read` |
| `hook/tools/agent/Dodge-Live.ps1` | `-Read`, `-DryRun`, `-Stop`; evidence directory and `dodge.log` |

**The sensor model is the one thing this session had to decide.** The wire has no speed, size,
lifetime or per-family trajectory function (`WIRE-STATE-SPEC.md` §4.1), so a `ProjRec` becomes a
straight line at a measured average speed, age-anchored on `ProjRec.qpc`, with the per-bullet
fan angle from `Entity.cs:1879-1890`. Four values that are really properties of `ProjDesc` are
therefore options with defaults, not constants:

| option | default | where the default comes from |
|---|---|---|
| `--speed` | 10.0 u/s | the join's p50 over 34 enemy hits (§3.5) |
| `--slow-speed` / `--slow-owner` | 4.8 u/s / 1136 | the one slow family in the same join |
| `--bullet-radius` | 0.16 | the measured 0.41 disc minus the solver's 0.25 player radius |
| `--lifetime` | 2.0 s | not measured; samples are frozen past it, never extrapolated |
| `--gap-units` | degree | §2.4's live values; the client's conversion is still open question 2 |

The things the model cannot express, and the host does not pretend to: the nine curved /
anchored / homing families; the collision map (absent, so the solver's walkability rules degrade
to "no evidence of a blocker", which is the honest direction); enemy bodies (`Update` 0x01 is
still undecoded); the AoE telegraph; and own/ally shots, which are not on `0x56` and are
excluded only by `--ignore-owner` until a local object id is published.

Two host-level decisions worth keeping: **`DodgeAction.Escape` releases rather than escapes**,
because this probe has no `RequestEscape` channel -- and a synthetic "escape" that is really a
heading would be worse than the honest stop; and **`Degraded` (a stale snapshot) also releases**,
because a probe that stopped publishing must not read as a clear frame. Both are counted in the
log and in the wrapper's per-reason summary, so a run cannot hide them in an aggregate.

**What is proven.** `Test-DodgeHost.ps1` is 26 checks and every one is green: 16 selftest
(empty = `NoThreat`, stale = `Degraded`, head-on = a safe `Move`, an already-touching threat
still evaluates, the trajectory is age-anchored and 21 x 30 ms, samples freeze, a 5-bullet
72-degree fan expands, old spawns expire, the ring cursor wraps and counts drops, the speed and
gap units are the configured ones, only `Move` steers, the preset is real, and liveness is a monotonic counter rather than the published frame count), the `sim` loop
(151 frames, 38 `Move`, heading +90 degrees on a head-on spawn, `cmdSteer=0` at the end), and a
`read` against a block laid out exactly as `StateProbe.cpp` lays it out (position decoded, ring
header decoded, one spawn becomes one threat, and the decision is
`Move OverrideUnsafe heading=1.5708`). The operator wrapper was exercised the same way:
`Dodge-Live.ps1 -DryRun` against a synthetic seam decided `Move` on 38 of 51 frames, wrote
nothing, and wrote its evidence log and per-reason summary.

**What is not proven, and is the next run's job.** The real client has been commanded once
(2026-12-09, 01:42): 25 `Move` decisions, `drivewrites=25`, about 2.9 units of movement --
which establishes the blocks, the write and the integrator -- and then the host falsely
aborted itself because it watched `Shared.frames`, a counter the probe publishes after
resetting it (fixed in `Liveness.cs`, with three selftest checks). That run was in the Nexus,
not a dungeon, and took 100 damage. A dungeon run is still the evidence that matters: a
straight-line dodge in a real fight, judged by `ProjHit` per minute and HP drops (§5.4).

## 6. Live-environment facts the next session needs

- Client: `E:\SteamLibrary\steamapps\common\Darza's Dominion\DarzasDominionGame.exe`,
  **5.9.0**, sha256 `E2566C0F1F6B6B4DC795DDCD5EBA1ABC91B9652E5F7690FE7A53CFFC1190FD3F`,
  frame RVA `0x2c60e5`, ~59 Hz.
- The **operator's shell is Windows PowerShell 5.1**; the scripts are kept compatible (no
  `UIntPtr` casts, no `BitConverter.Int32BitsToSingle`). A `pwsh` 7 run also works.
- The client gates keyboard input on focus (`[Focus] ... input gated` in `darza.log`). The
  probe's `focusguard` handles it while `cmdSteer` is set; discovery also retries focus.
- **The relay's own logs are not a complete record.** On one capture `relay-*.log` held 224 S→C
  lines in 45 s while the in-process tap counted 3 640 frames; the `events-*.jsonl` stopped at
  23:24. Do not treat them as the primary evidence — the probe's `spawn`/`health` lines are.
- **Auto-nexus** (relay) escapes when HP crosses its threshold; a capture can end mid-flight.
  It is the relay doing its job, not a hook fault.
- One in five `Start-LiveRun` smoke runs stopped logging inside discovery and never finished
  (game stayed responsive). Rerun; keep the log if it recurs. It is the only unexplained failure
  seen from that script.
- The `AoeProjectile` bomb tail is **not decoded**; the normal projectiles of such frames are
  kept and the tail logged as `AOE-SKIP`. AoE telegraphs are therefore invisible to the host.
- `Update` (0x01) is **not decoded in the DLL**. Enemies, object ids and status effects are not
  in shared memory yet. This does not block the projectile dodge, but it blocks auto-aim/farm.

## 7. Evidence index (`hook/obj/native/`, git-ignored)

| directory | what it proves |
|---|---|
| `state-20261208-2356` | four headings around spawn, residuals −0.0000, no manual focus |
| `smoke2-20261208-233807` | 27 discovered copies; `Walk-To` 20.21 u in 2.03 s, arrived 0.21 u |
| `projlive2-20261208-234442` | first live `0x56` ring (67 frames/69 spawns, 0 rejected) |
| `ambush-20261209-000541` | dungeon run 1: 154 frames/214 spawns, HP 698→330 before auto-nexus |
| `ambush-20261209-001432` | dungeon run 2: 391 frames/451 spawns, 422 dungeon-scale, 45 aoe rejects |
| `hits-20261209-003744` | hit corpus; 34 joined hits, flight p50 0.54 s, speed p50 10.4 u/s |
| `spawncheck-20261209-001126` | first live proof of durable `spawn` lines (47 lines, 0 rejects) |
| `pxcheck-20261209-002127` | first live proof of `player=(px,py)` on spawn lines |

The primary evidence is each directory's `state.log`; `hit-join.jsonl` in the hits directory is
the joined result. Re-run the joiner after any capture:
`python hook\tools\native\hit_join.py --probe <state.log> --relay <relay-*.log> --json out.jsonl`.

## 8. Commands

```powershell
# build / offline checks
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1

# one-command live capture (writes bin\drelay-state.ini with spawnlog=1, focusguard=1)
.\hook\tools\agent\Start-LiveRun.ps1 -Tag <name> -Seconds 1800

# state seam
.\hook\tools\agent\Steer-Live.ps1 -Read
.\hook\tools\agent\Steer-Live.ps1 -Angle 1.5707964 -Seconds 2
.\hook\tools\agent\Steer-Live.ps1 -Stop
.\hook\tools\agent\Walk-To.ps1 -X 105 -Y 141.9 -Tolerance 1.0
.\hook\tools\agent\Read-Projectiles.ps1 -Last 10

# offline
python hook\tools\native\wire_projectiles.py proxy\work\logs\relay-*.log
python hook\tools\native\hit_join.py --probe <state.log> --relay proxy\work\logs\relay-*.log
```

## 9. Open questions

1. **Per-family speeds.** The join gives one average per hit; with more hits, split by
   `ownerType`/`spriteIndex` and fit. Until then, 10 u/s default + 4.8 for type 1136.
2. **Fan geometry.** `AngleGap` degrees and `Amount` describe the fan, but the client's exact
   per-bullet angle formula (`Angle + gap·(i − (Amount−1)/2)`, and whether the gap is converted
   to radians at spawn) has not been run down in the decomp. The dodge can use the spawn
   positions as separate threats without it; the trajectory sampler cannot.
3. **Hit-join accuracy.** Distance uses the player position at spawn (5 Hz, up to 200 ms
   stale) and the operator was not always still. The speed distribution is a first cut.
4. **AoE.** The tail is skipped; a dungeon's bombs are invisible. Next decoder after enemies.
5. **`Update` (0x01).** The big walk; needed before auto-aim and before the farmer. The Python
   reference is `proxy/work/decode_update.py` (validated 716/716 walks in an earlier capture).
6. **The merge.** Whether direct-call changes the frame source, and whether it touches the
   `Shared` layout. Nothing above assumes the IAT detour specifically; the parsers are
   frame-source agnostic by design.
