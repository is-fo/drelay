# HANDOFF 2026-12-10 — the disc is read; what is thin is the margin, and the gate in front of the solver

**Branch:** `feat/autododge`. **Follows** [`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md),
whose live acceptance this run satisfied, and **answers** the operator's report of that run:

> "Projectile disc detection works but needs to be finetuned. It is a bit crude, it's a bit hard
> to tell what exactly is causing the issues, it might have to do with the disc being too big or
> too much of the projectile path being considered dangerous which causes the player to get hit
> in reality when there actually was a path it could have taken to dodge."

**The short answer to the hypothesis: the disc is not too big, and the solver is not refusing
too much of the path.** It refuses very little — the median candidate admission on a move frame
was 53 of 77, and it stood still on two frames of 15 223. What the run shows is the opposite
error: the dodge **moves with a margin of 0.05 u against a 10 u/s bullet**, i.e. less than the
distance the bullet covers between two host frames, and on half the frames that carry a bullet
it does not evaluate at all because the gate in front of the solver asks its question about the
player's *current* position instead of the one they are walking to.

Two changes follow from that, both offline-tested:

* **`--disc-margin` (0.15 u, new default):** the solver tests `(playerR + margin) + bulletR`
  instead of the client's bare disc, so a plan that clears by 0.05 u is no longer "safe".
* **a motion-aware threat gate:** the `NoThreat` return now also asks "will this bullet be where
  I am walking", by walking the player's measured course against the threat with the same
  `PlanWalk` rule 6 uses.

A third, small one: a bullet whose disc has not been read yet (its first walk) takes the
**median measured disc of that snapshot** instead of `--bullet-radius 0.16`.

> **THE RUN THAT TESTED THIS WAS WORSE, AND THIS FILE WAS NOT THE REASON.**
> `projmargin` 13:14 took 52 enemy hits in 86 s — with the chosen clearance up to p50 0.449 u,
> i.e. the margin doing exactly its job — because the character walked **~180° away from every
> command** in that dungeon. The host assumed `WorldRotation == 0` and it is not. That run's
> cause and the self-calibrating fix are
> [`HANDOFF-20261210-STEER-FRAME.md`](HANDOFF-20261210-STEER-FRAME.md); the margin stays at 0.15,
> and `NoAdmissible` (2 → 57 of 4 318) is the one number to watch when it is next judged.

Offline: **50 host selftest checks, the full `Test-DodgeHost.ps1` suite, and the SolverHarness
scenarios headon/dodge/volley/corridor/passingby/body-close — 0 failed.** The probe is unchanged
(83 checks still pass). Not yet proven live: §5 is the run, §6 the failure branches.

---

## 1. What the 2026-12-10 11:41/11:42 run actually shows

Evidence: probe `hook/obj/native/dodgerun-projfields-20261210-114144/state.log`, host
`hook/obj/native/projfields-20261210-114250/dodge.log`. 15 223 decisions over 304.5 s, 3 336
steer frames, hp 618…698 (the character was hit, healed and survived).

The field half **passed**: all three `projfield` lines appeared and the state line carries the
offsets on every walk —

```
projfield radius=+0x328 (0.250 = 0.2 * size 1.250, 2 sizes)
projfield damage=+0x510 (wire damage 60, 2 distinct)
projfield owner hits=+0x55e owned=+0x561 (2 announced, 16 own)
projmem … count=46 rad=28 dmg=28 owner=2 ownknown=28 hits=0x55e own=0x561 dmgoff=0x510 radiusoff=0x328
```

So the disc, damage and ownership are being read where they live. What follows is what the
*decision* did with them.

| quantity | measured | why it matters |
|---|---|---|
| enemy hits (`playerproj=0`) | **35** in 304 s | own-shot hits were 433, i.e. the exclusion is doing its job |
| frames with ≥1 live threat | 6 831 | |
| …of those, the solver returned `NoThreat` | **3 483 (51.0 %)** | the gate returned before any candidate was built |
| the chosen plan's clearance, 400 ms before an enemy hit (last `Move`) | **p10 0.004, p50 0.046, p90 1.000 u** | aiming at the disc edge |
| the same, over all 3 050 `Move` frames | p10 0.054, p50 0.609 u | the good frames are comfortable; the pre-hit ones are not |
| admissible candidates, last `Move` before a hit | **p50 25** (all `Move` frames: 53) | the ring is *not* mostly refused |
| `NoAdmissible` frames | **2 / 15 223** | over-refusal is not the failure mode |
| `speed` estimate on the decision frame | 161 frames ≥ 20 u/s, max 40 | a separate defect, §7 |

Three facts together falsify the "disc too big / too much path" hypothesis and name the real
one:

1. **The dodge is moving.** On 33 of the 35 enemy hits there was a `Move` inside the preceding
   400 ms (median time since the last `Move`: 0.00 s). It is not standing still because it
   thinks nothing is safe.
2. **It is moving barely.** The plan it chose was clearing the bullet's body by a median of
   **0.046 u**. A 10 u/s bullet covers 0.2 u per 20 ms walk, so the plan was betting on a
   margin five times smaller than the world's own granularity. Any error the model cannot see —
   a curved family, a one-walk-old sample, a frame of actuation lag — turns directly into a hit.
3. **Half the frames are blind.** The gate in front of the solver (`AnyThreatNearPlayer`) asked
   whether a threat's predicted path comes within `playerRadius + bulletRadius + pad` of the
   player's position **at that instant**. A player walking at 8 u/s is up to 4 u away from that
   point by the end of the 500 ms lookahead, so a bullet on a collision course with the moving
   character can read as a non-threat. This is the same "path against a fixed point" mistake
   §5.5 of [`DODGE-ALGORITHM.md`](../../general/DODGE-ALGORITHM.md) records for rule 6 — the
   gate simply never got the fix.

**The field read is not losing records.** 73 of 314 published walks carry fewer discs than
records (5 045 discs / 6 586 records = 76.6 %), and the deficit is the same records that have no
measured velocity — `(count - rad) == (count - vel)` on 214 of 251 non-empty walks. That is a
bullet's **first** walk: the node is in the layer before `UpdateRadius` has run, and it has no
previous position for a velocity either. It is a one-frame artifact, not a per-record failure,
and the median-disc fallback below is the correct handling.

## 2. `--disc-margin`: the client's disc is a lower bound

The client's hit test is `DistanceSquared(Player.Position) < (Player.Radius + Radius)^2`
(`Projectile.cs:1573`, `:1597`), and the solver reproduced it exactly — which is why a plan
0.01 u outside the disc was "safe". The margin makes the *preference* for a comfortable plan a
hard floor:

```
test radius = (playerRadius + DiscMargin) + threat.Radius
```

Applied **once**, at the snapshot boundary (`DodgeLoop.PlayerRadiusFor`), so every consumer sees
the same number: rules 4/5/6, the `stand` durability test, the `intent` early-out, the rule 6
decision window, `CountUnavoidable` and the escape gate. There is no second geometry and no
per-site margin to forget.

What changes, frame by frame:

* a held heading whose clearance has decayed to the margin is no longer admissible, so
  **hysteresis cannot lock the player onto an eroding plan** (it could before: the held candidate
  stayed admissible down to clearance 0.0);
* the `IntentSafe` early-out only fires when the player's own heading clears by the margin, so
  "the hands asked for it" stops buying a needle-thread;
* `stand` is only durable-safe when it clears by the margin, so the dodge leaves earlier.

`--disc-margin 0` is the client's test, byte for byte, and is what the offline suites and the
managed build use. **0.15** is the default: half a 30 ms sample of a 10 u/s bullet, and about one
step of the player's own body. It is the one number to tune — see §6.

## 3. The gate: "will it be where I am going"

`DodgeSolver.AnyThreatNearPlayer` keeps its cheap test (threat path vs the player's current
disc) and adds, when the player's measured course is valid, one `PlanWalk` per threat with the
player's **course velocity** in place of a candidate. If the walking player and the bullet come
inside the warning radius at any instant in the lookahead, the frame is evaluated.

This is deliberately the same arithmetic rule 6 already uses — two bodies, one clock — so the
gate and the solver cannot disagree about what "near" means. It only ever *opens* frames; it
cannot admit, refuse or move anything. A bullet that merely passes in front of a walking player
is still not a collision course (pinned by an offline check).

## 4. The disc for a first-walk record

`ProjMemThreats.Fill` now computes the **median** of the snapshot's measured discs and uses it
for a record whose own radius has not been read yet, in place of `--bullet-radius 0.16`. The
median (not the maximum) is deliberate: it is a measured value from the same volley and cannot
be dragged up by a single large ability. With no measured disc anywhere the old fallback stands.

## 5. The next run

The run script now turns the per-threat dump on by default (`-NoThreatDump` to suppress) and
carries `--disc-margin` through, so the next log answers the question this one could not: *was
the bullet that hit in the threat set, and what did the host believe about it?*

```powershell
pwsh.exe -NoProfile -Command "Set-Location 'G:\coding\javamapp\drelay'; dotnet build -c Release --nologo -v q .\hook\tools\DodgeHost; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\DodgeHost\Test-DodgeHost.ps1; if ($LASTEXITCODE) { exit 1 }; .\hook\tools\agent\Start-ProjFieldsRun.ps1 -Seconds 900 -Tag projmargin"
```

Play a dungeon and **fire at the enemies** (the ownership negative class needs the player's own
shots, as before).

**What to read afterwards:**

```
hook\obj\native\projmargin-<stamp>\dodge.log
  threat …   one line per threat per decision: live, min, radius, dmg, hitsPlayer, ser, vel, src
  hit …      the enemy hits, joined to the last decision before them

python hook\tools\native\dodge_report.py <dodge.log>          # the standard summary
```

The four numbers that judge this change:

1. **`clear=` p50 on the frames before a hit** — it must rise from 0.046 to at least the
   margin. If it stays at 0.05 while hits continue, the margin is not reaching the score, which
   would be a code defect, not a tuning one.
2. **`NoThreat` share of frames with ≥1 threat** — 51 % before; with the motion-aware gate it
   should fall substantially. A share that does not move means the player's `course` is not
   valid on those frames (`course=-` in the decision line) and the gate has no velocity to use —
   then the fix is in `PlayerMotion`, not in the gate.
3. **enemy hits per minute** — 35 / 304 s ≈ 6.9/min before. This is the outcome, and it is
   noisy: compare against the same dungeon and the same play time.
4. **`NoAdmissible`** — 2 before. If it rises to a meaningful share, the margin is too big for
   the bullet density and should come down (§6 index 1).

## 6. Failure branches, in the order they appear

1. **`NoAdmissible` rises and the character stands in fire.** The margin refuses the whole ring.
   Lower `--disc-margin` (0.10, then 0.05). Do not lower it below 0.10 without also lowering
   `--player-radius`: the two halves of the disc are not independent, and the client's own test
   is the floor.
2. **Hits continue with `clear=` at the margin.** The prediction, not the margin, is wrong. Read
   the `threat` line of the bullet that hit (join by `live` ≈ the hit's `player`): if its `vel`
   points away from the player at the time of the hit, the bullet curved and the memory model's
   straight line (§`ProjMemThreats` header) is the cause. That is the next piece of work — a
   turn-rate term in the record (the two reserved floats are still free) — and it needs this
   run's `threat` lines to choose the representation.
3. **Hits continue on `course=-` frames.** The player's course is not valid (a blocked step, a
   teleport, a pause), so the gate falls back to the fixed-point test. `PlayerMotion` holds the
   course for six frames; a longer hold, or an intent fallback, is the fix. That is a tuning of
   `PlayerMotion`, not of the gate.
4. **`src=R` frames appear.** The memory walk went blind and the wire model decided. That is the
   old problem, not this one: check the probe log's `projmem state=`.
5. **The disc reads `r=0.16` on live frames.** `rad < count` on a walk where `vel == count` —
   i.e. not a first-walk record — would mean the radius read is failing per record. Pin
   `projradius=0x328` and check the `objdump bullet-*` dumps.

## 7. What this change does not fix, and the one to do next

**The trajectory is still a straight line.** `ProjMemThreats` extrapolates the measured velocity
over the 600 ms grid, and nine `Projectile.GetPosition` families curve. The wire-side hit join in
this run says 29 of 35 enemy hits had a straight-line prediction more than 1 u from the player at
the hit instant (p50 2.7 u) — that is the **wire** model, which did not decide, so it is not
proof about the memory model; but it is the right question, and the next run's `threat` lines
are what will answer it. If they do, the fix is a **turn-rate / acceleration term** in
`PmRec` (its two reserved floats, `speed` and `lifetime`, are still zero) and an arc in
`ProjMemThreats.FillTrajectory` — not a second descriptor hunt.

**The speed estimate is a single-frame finite difference.** 161 of 15 223 decision frames read
≥ 20 u/s and 79 read 12–20, because the host polls at 50 Hz while the probe publishes at ~56 Hz:
some frames see a duplicated snapshot (half speed) and some see a double step (double speed).
The candidate budget is `speed × dt`, so a doubled reading buys a step the client will not take.
It is visible in this run (`spd=37.08` on the frame before a hit) but it is rare; it is listed
here so it is not lost. A windowed estimate over ~8 frames, or a probe-published speed, is the
fix.

## 8. The code, in one paragraph

`hook/tools/DodgeHost/HostOptions.cs`: `DiscMargin` (0.15) and `--disc-margin`, validated 0..1.
`DodgeLoop.cs`: `PlayerRadiusFor` = player radius + margin, used by `BuildSnapshot` (so `read`
too), and printed in the start-up line. `hook/managed/Drelay.Bootstrap/DodgeSolver.cs`:
`AnyThreatNearPlayer` gains the course-velocity `PlanWalk` clause (one `PlanWalk` per threat,
only when the player is moving and only after the cheap test fails). `ProjMemThreats.cs`:
`MedianRadius` + the `fallbackRadius` argument on `FillTrajectory`. `Selftest.cs`: five checks
(the margin arithmetic, the collision course, the passing bullet, the margin refusing a
0.05 u-clear plan, the median-disc fallback). `hook/tools/agent/{Start-DodgeRun,Dodge-Live,
Start-ProjFieldsRun}.ps1`: `-DiscMargin`, and `--dump-threats` on by default in the live run.
Docs: this file, `DodgeHost/README.md` (the disc section, the option, the check count).

## 9. Evidence

| path | what |
|---|---|
| `hook/obj/native/dodgerun-projfields-20261210-114144/state.log` | the probe side: all three `projfield` adoptions, `rad`/`count` coverage per walk |
| `hook/obj/native/projfields-20261210-114250/dodge.log` | the decision side: 35 enemy hits, the clearance distribution before them |
| `python hook\tools\native\dodge_report.py <dodge.log>` | the summary quoted in §1 |
