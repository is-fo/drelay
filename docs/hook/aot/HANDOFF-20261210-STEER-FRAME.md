# HANDOFF 2026-12-10 — the character walked the wrong way: the input frame is measured now

**Branch:** `feat/autododge`. **Follows**
[`HANDOFF-20261210-DISC-MARGIN.md`](HANDOFF-20261210-DISC-MARGIN.md), and answers the
operator's verdict on the run that tested it:

> "Worse than before."

**It was worse, and the disc margin was not the reason.** In that run the character walked
**~180° away from every heading the dodge commanded**. The host assumed
`WorldRotation == 0` (it cannot read that class static on the AOT build), and that dungeon's
input frame is half a turn around. So the dodge steered the character into the bullets, and no
amount of disc or path tuning could have helped. The fix is a self-calibrating input frame
(`SteerFrame`): the host measures the rotation from the course the character actually walks and
corrects its command. It is on by default (`--rotation auto`); `--rotation N` pins a value.

Offline: **55 host selftest checks, the `sim` loop and the earlier suites — 0 failed.**

---

## 1. The measurement that names the cause

The host decides in world coordinates and writes `MoveAngle = world + rotation`. The client
walks `world = MoveAngle - WorldRotation` (`World.cs:12692`). With `rotation = 0` the two agree
only when `WorldRotation` is 0. The dodge log records both halves of the comparison — the chosen
`heading` and the measured `course` — so the frame error is directly observable:

| run | dungeon / zone | frames | circular mean(cmd − course) | within 30° |
|---|---|---|---|---|
| `projfields` 11:42 | zone 3 | 3 009 | **−0°** | **95 %** |
| `projmargin` 13:14 | zone 1 | 1 391 | **−163°** | **6 %** |
| `projmargin` 13:28 (live, in progress) | zone 3 | 447 | +1° | 78 % |

The run-2 offset is a **rotation** of ~165–180°, not a reflection: fitting a rotation to the
per-frame pairs scores 0.41, a reflection 0.09. And it is not knockback: the offset is the same
on frames more than 1.2 s after a hit (−163°, 8 % within 30°) as on frames right after one.

That fact explains every "worse" number in the 13:14 run without blaming the tuning:

* 52 enemy hits in 86 s (vs 35 in 304 s), hp down to 257, the auto-nexus taking the player out;
* the threat model was **better fed than ever** — the chosen plan's clearance before a hit was
  p50 **0.449 u** (the previous run: 0.046 u), so the margin was doing exactly what it was
  asked to do;
* `NoAdmissible` rose 2 → 57 of 4 318, which is the margin-sized cost to watch next run (§5),
  not the cause of the hits.

The in-progress 13:28 run (zone 3, the same dungeon as the good run) shows the opposite: a
learned `rot` of ~0.006 rad, 78 % of commands walked within 30°, 6 enemy hits in the first
70 s, HP back at 698 by t=60 s (minimum 412). Same binary, same margin, different dungeon — and
it behaves.

## 2. What the fix is

`hook/tools/DodgeHost/SteerFrame.cs` maintains one exponentially-weighted **circular** average of
`R`, the input-frame rotation, fed by two independent measurements:

* **steered** — while the dodge is steering and the commanded heading has not changed for 3
  decisions: `R = Offset + (heading − course)`. A stable heading means the one-frame lag between
  "written" and "walked" cannot bias it.
* **idle** — while the dodge is **not** steering and the operator is walking: the client's own
  `MoveAngle` produced the course, so `R = inputAngle − course` **in one frame**. This is the
  exact, fast path, and it is available on the walk into the fight.

The average is circular (`atan2(Σ sin, Σ cos)`) and exponentially weighted (0.97, ~33 samples)
because a bullet-hell frame is full of knockback: the run-2 errors were a clean ~180° cluster
plus two symmetric side clusters at ±90° (the perpendicular push), and an arithmetic mean would
report 0 where the circular one keeps the half-turn. The offset is only applied once ~6 samples
exist; below that the host behaves exactly as before.

It is applied in the two places the old constant was: `cmd = world + Offset`, and
`intent = inputAngle − Offset`. The solver is untouched and still world-frame end to end. The
decision log now carries `rot=` (the offset in force) and `rotn=` (its evidence), and the final
line carries `rot=…deg rotn=… roti=… rotchg=…`.

Constants, all in `SteerFrame` with their reasoning: `Decay 0.97`, `MinSamples 6`,
`StableFrames 3`, `IdleFrames 2`, walk band `2.5 … 16 u/s` (outside it a knockback or a dash is
not evidence about the input frame).

## 3. What is unchanged

The margin stays at **0.15 u**. It did its job in run 2 — the chosen clearance rose from 0.046
to 0.449 — and the run's hits are explained by the frame, not by over-refusal. The one number to
watch next run is `NoAdmissible` (§5, branch 1).

## 4. The next run

The host binary in `bin\Release` was **locked by a live run while this changed**, so rebuild
before starting:

```powershell
pwsh.exe -NoProfile -Command "Set-Location 'G:\coding\javamapp\drelay'; dotnet build -c Release --nologo -v q .\hook\tools\DodgeHost; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\DodgeHost\Test-DodgeHost.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900 -Tag steerkit"
```

Play a dungeon; the dodge learns the frame as soon as it sees the character walk (either while
it is steering or while the operator walks with it idle), so **walk around a little before the
fight starts** — that is the fastest calibration.

**What to read afterwards**, in order:

```
rot=… in the decision lines           # the offset the host is using; stable, and not 0 when the dungeon is flipped
the final line rot=… rotn=… roti=…     # how much evidence it had and how often it changed
python hook\tools\native\dodge_report.py <dodge.log>
```

`rotn` should be > 100 in a moving run, `rotchg` should settle (a value that keeps rising means
the estimate is oscillating), and the command-vs-course alignment should be back to the run-1
column of the table in §1.

## 5. Failure branches, in the order they appear

1. **`NoAdmissible` climbs and the character stands in fire.** The margin is too big for the
   bullet density: lower `--disc-margin` (0.10, then 0.05). It was 2/15 223 in run 1 and 57/4 318
   in the flipped run; a correctly-steered run should land between them.
2. **`rot` settles at a non-zero value and the character still walks oddly.** Check it against
   the fit yourself: `python dodge_report.py` plus the cmd−course column. A settled `rot` that
   matches the fit (≈π here) is the fix working; a `rot` that keeps moving is a calibration that
   needs its window lengthened, and the decision line's `rotn` says whether it had evidence.
3. **`rotn = 0` on a run where the character moves.** The calibration had no valid frames: the
   course was never measured (`pos=W`, the live position read failing) or the speed stayed
   outside the walk band. That is a `PlayerMotion` / player-position problem, not a frame one.
4. **Hits continue with `rot` stable and the course following the command.** Then the threat
   model is the cause and it is the straight-line trajectory:
   `ProjMemThreats` extrapolates the measured velocity, nine `Projectile.GetPosition` families
   curve. The next piece of work is a turn-rate term in `PmRec` (its two reserved floats) and an
   arc in `FillTrajectory`.
5. **The offset oscillates between two values.** The two measurement paths disagree: the idle
   path is exact and should dominate. If it does not, the operator was not walking with the
   dodge idle, so the steered path carried the estimate alone — lengthen `Decay` (a longer
   average) before touching anything else.

## 6. The code, in one paragraph

`hook/tools/DodgeHost/SteerFrame.cs` (new): the two-path circular estimator and its constants.
`DodgeLoop.cs`: `_rotation` (measured or pinned) replaces `_options.Rotation` in `Publish` and
`BuildSnapshot`; the loop calls `_steer.Frame(...)` before the snapshot, using the previous
decision's steer flag and heading plus the client's own input and the measured course; the
decision line gains `rot=`/`rotn=` and the final line `rot=…deg rotn=… roti=… rotchg=…`.
`HostOptions.cs`: `AutoRotation` (default true), `--rotation auto|<N>`. `Selftest.cs`: five
checks (a flipped frame converges to π; an aligned one stays at 0; an idle operator's own input
gives the offset in one frame for a deliberately non-π value; knockback/invalid-course/idle do
not calibrate; a rotating frame is followed). `DodgeHost/README.md`: the option and the log
fields. Docs index and the disc-margin handoff point here.

## 7. Evidence

| path | what |
|---|---|
| `hook/obj/native/projfields-20261210-114250/dodge.log` | frame offset ~0: 95 % of commands walked within 30° |
| `hook/obj/native/projmargin-20261210-131419/dodge.log` | frame offset ~π: 6 % within 30°, 52 enemy hits in 86 s |
| `hook/obj/native/projmargin-20261210-132817/dodge.log` | the live run in progress: `rot` ≈ 0.006 rad, steering follows, hp 698 at 60 s |
