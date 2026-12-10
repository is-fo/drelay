# HANDOFF 2026-12-09 — the decision path reads the live bullets

> **The sensor's player model has moved on.** [`HANDOFF-20261209-DODGE-ALGORITHM-PORT.md`](HANDOFF-20261209-DODGE-ALGORITHM-PORT.md)
> ports the managed dodge's remaining sensor half: the measured speed and course, the player's
> own input as intent, the `MoveSpeed` multiplier and the `stand` → `Stop` policy. §2.2/§2.3
> below describe the host as it was before that pass.

**Branch:** `feat/autododge`. **This page supersedes** the decision-path sections (§3 and §5.1)
of [`HANDOFF-20261209-PROJECTILE-MEMORY.md`](HANDOFF-20261209-PROJECTILE-MEMORY.md). Read the
design in [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md) (§2.4 is the published layout) and the
measured `World → Player → Position` chain in [`DIRECT-CALL.md`](DIRECT-CALL.md) §3.

**Where this stands.** Run 10 (`projmem10-20261209-055736`, 05:57) is the acceptance pass for
the **reader**: it refused a zone whose announcements were 5-15 u from every new node, then
learned `0x7ff63c3b0db0` from votes at `dist=0.00` after a World change, published up to 78
live bullets with `count == vel` in 92 of 109 snapshots, and survived **two** zone transitions
including the same-`World` form. So the sensor question is settled; what was missing is the
consumer, and that now exists: `ProjMemThreats` turns `drelayProjMem` into the solver's
trajectories from observed position + measured velocity, keyed by `(zone, serial)`, and
`DodgeHost` decides from it by default (`--source auto`). Offline: **62 probe checks, 0 failed;
25 host checks, 0 failed; 22/22 host selftest** — including an end-to-end `read` against a
fabricated block with no ring at all. **Not yet proven live**: no run has steered from the
memory snapshot. That is the next run.

---

## 1. Run 10 — the reader's acceptance pass

`projmem10-20261209-055736`, 11 588 walks, 639 spawn announcements, three zones.

**The refused zone.** For the first ~970 walks the gate was reachable in the arithmetic sense
and never matched: `projgate new=1026 near=0 spawns=267 votes=0 min=5.66`, and every
`projnear` line named only the static spawn-anchor class at 5-15 u:

```
projnear spawn=(117.35,123.45) ang=1.025 n=1 | 0x7ff63c3ab1b0@7.75 dir=(0.00,1.00)
projnear spawn=(117.53,121.84) ang=1.025 n=1 | 0x7ff63c3ab1b0@6.91 dir=(0.00,1.00)
```

That is the zone the three-vote rule is meant to refuse, and it was refused: **zero votes**.

**The learned zone.** After `projmem world changed 0x22eaeaec4a0 -> 0x22eac6e52a8` (walk 478)
the fight started, and the announcements sat on the bullet nodes:

```
projnear spawn=(1260.83,1419.41) ang=6.017 n=1 | 0x7ff63c3b0db0@0.00 dir=(-0.79,0.62)
projnear spawn=(1231.70,1415.86) ang=2.394 n=3 | 0x7ff63c3b0db0@0.00 | 0x7ff63c3b0db0@0.00 | 0x7ff63c3b0db0@0.00
projfind mt=0x7ff63c3b0db0 LEARNED from 5/7 votes moved=23 after 1025 frames watched=0.80s
          (of 2 tables: 0x7ff63c3b0db0:5/23 0x7ff63c3aa3e0:2/0)
```

`0x7ff63c3b0db0` is the class runs 6 and 9 learned. The two ballots on `0x7ff63c3aa3e0` were
cast at 2.0-2.1 u (`dist=2.13`, `delay=0.000`, `age=0.30-0.32`) and lost on movement, which is
the rule working as designed: the vote count opened the door, `moved=23` chose the class.

**The published set.** `count` rose from 3 to 78 through the fight and `count == vel` in 92 of
109 snapshots; the 17 exceptions are one-to-ten records short and are the burst arriving
(`count=78 vel=70`), not a broken measurement — `projmem vel NONE` never appeared, so every
record carried a velocity by its second walk. **Two snapshots show `vel=0` for every bullet**
(`count=12` at walk 1727, `count=36` at 3970, each one walk long, both at a `nodes=` step):
that is what the consumer's `frozen` field will read as `frozen == count` for one frame, so
the next run's criterion is "rare, one walk, at a layer step", not "never". `costus` 0.39-3.0 ms
(mean 1.2 ms) for 600-790 nodes; `maxus` **47-63 ms** at the layer loads, which is the
cold-walk outlier improving (run 6: 200 ms, run 9: 69 ms). No faults.

**Three zones, two forms of transition.** The `world changed` line above is form 1. Form 2 is
walk ~4870: `nodes=767` → `nodes=371`, `count=0`, **no** `world changed` line — the same
`World` with a different layer, exactly the run-6 shape. The walk followed both; `frames=`
never stopped. This run is why the zone generation below exists: the second transition is
invisible in the `World` pointer, and the `+0xD0` serial is only unique *within* a zone.

**Identity.** `ser=0x000006eb,000006ec,000006ed` in the first-bullet line (1771-1773) — a third
independent sample of the serial, distinct per node at one tick. `bullet-first`/`bullet-peer` /
`bullet-later` were dumped again; no new identity evidence was needed, and the serial is now
carried in the record's `flags` word and paired with the zone generation (§2).

## 2. What changed in this pass

### 2.1 The probe publishes the zone generation (`zone`, header `+104`)

`serial` is zone-scoped (run 9: 1457/1458 twice; run 10 dumped 1771-1773), so a consumer keyed
on it needs to know when the zone changed. Nothing published before this could say so:
`count` and `nodes` both move for innocent reasons, and a `List` reallocates its backing array
as it fills (run 10: 371 → 786 nodes). The walk now publishes `zone`:

- starts at 0 (no zone adopted), becomes 1 on the first layer the walk reads;
- rises when `PmWorldChanged` fires (replaced `World`);
- rises when the **layer object or its child `List` is replaced**, which is the same-`World`
  form. The identity is the `container`/`list` pointers, *not* the array — `PmResolve` records
  them, `PmWalk` compares them, and a zone-less list reallocation does not bump the counter;
- also rises when the walk loses the layer and re-discovers;
- is mirrored in `drelayState` at `projZone` (308) and printed as `zone=N` on the periodic
  `projmem state=` line, on `projmem world changed ...`, and on a new
  `projmem layer changed (zone=N container=0x... list=0x...)` line.

`version` stays 1: the field came out of the header's reserved tail (`pad2`), so every offset
above it is unchanged and an older consumer reads 0 there and behaves as before.

### 2.2 The consumer: `ProjMemThreats`

New file `hook/tools/DodgeHost/ProjMemThreats.cs`. The model is now

```
position(t) = observed position + measured velocity * t
```

with the sample grid re-anchored on the live position **every walk** — the old adapter's
anchor rule without `ProjDesc`. Specifics that are decisions, not details:

- **A record with no measured velocity is published as a stationary hazard.** Velocity is
  unknown on a node's first walk and on a refused delta. There is no direction to use, and
  guessing one (the wire's average speed) is the error this file exists to remove, so the
  record covers the position it is at and claims nothing about the future. `Frozen` counts
  these, and the summary line prints it. Run 10 says this is a one-walk state in practice.
- **Key = `(zone << 32) | serial`.** Nothing is cached per serial (the samples are rebuilt from
  the live record every walk), so there is no map to reset; the zone in the key is what makes
  two zones' serials distinct by construction. A record whose serial could not be read keeps
  its slot index so two such records stay distinct.
- **`HitsPlayer = true`** for every bullet of the learned class: the memory walk cannot read the
  node's own flag yet. That over-approximates danger (the safe direction) and is the same
  assumption `ThreatBook` makes; it will be retired when the ownership booleans are derived.
- **`Damage = 0`**, and this one has a real consequence: the solver's preventive escape fires
  only when `ProjectedUnavoidableDamage > health * LethalFraction` (`DodgeSolver.cs:1490-1499`),
  so a memory-sourced threat set can never trigger `Escape` — the dodge will still try to move
  out of a burst it cannot outrun. The wire record still carries per-spawn `Damage`; joining a
  live bullet to its spawn (or reading the node's own damage field) is what restores the gate.
  This is the strongest argument for the probe-side ownership/damage read in §5.
  **SUPERSEDED 2026-12-10:** the probe now reads `Projectile.Damage`, `Projectile.Radius` and
  the ownership booleans; see [`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md).
- Cull and cap reuse the host's own knobs (`--cull`, `--max-threats`), the nearest live
  position wins, and samples freeze past `--lifetime` like the wire model.

### 2.3 `DodgeHost` sources and logs

- `--source auto|ring|mem` (default `auto`): the memory walk decides the moment it is **armed**
  (`state=2`), *including* `count == 0` — "the probe sees no bullets" must not be overridden by
  a ring still holding two seconds of spawns. Before it is armed the wire model is used. `mem`
  refuses to start without `drelayProjMem`; `ring` forces the old path (useful to A/B one run).
- `DodgeHost read` prints a `projmem` section (state, bullets, zone, layout, cost, and which
  sensor decided), so the seam is visible without a decision log.
- The decision log carries `src=M|R|N` and `zone=`, and the per-second summary carries
  `src=`, `zone=` and `frozen=`; a run that silently fell back to the ring is detectable.
- The projmem block is opened/read/disposed alongside the ring; a read failure is reported, not
  read as "no bullets".

### 2.4 Offline coverage

- `Test-DodgeHost.ps1` (25 checks): the fabricated `drelayProjMem` now carries `zone`, `projread`
  asserts it, and a new section — **`read` with no ring at all** — proves the whole chain: block
  → `ProjMemThreats` → `DodgeSolver`, with the threat at the live position, the key
  `0x300001457` (zone 3, serial 0x1457) and a `Move` decision on it. The same blocks then drive
  `live --dry-run --source mem` for a second, and the run must report
  `dodge source mem=51 ring=0`: the **production loop** read memory every frame and never the
  wire.
- `Selftest.cs` (22/22): six new checks — observed position + measured velocity and the sample
  grid, the stationary rule, the `(zone, serial)` key, cull/cap keeping the nearest, a live
  head-on bullet producing a safe move, and an armed empty walk publishing nothing.
- `Test-StateProbe.ps1` (62 checks): the zone generation is published, and it rises across the
  fabricated World change (`zone 1 -> 2`) with `zone=` on the changed line.

## 3. The next run — steer from the live bullets

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild     # expect 0 failed (63)
.\hook\tools\DodgeHost\Test-DodgeHost.ps1                       # expect 0 failed (27)
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem11 -Seconds 900
```

The probe must be the rebuilt one (`zone` at header `+104`); an old `DrelayState.dll` still
works (the consumer reads 0 and keys on serial alone) but the run then cannot prove the zone
rule.

In game: dungeon → let shooters fire and take real hits → stand still 20-30 s → change zone at
least once → repeat. The dodge host itself is started separately (it needs `hook=1`):

```powershell
.\hook\tools\DodgeHost\bin\Release\DodgeHost.exe live --dry-run --log hook\obj\native\dodge-projmem11.log
```

**What to read afterwards, in order:**

```
projmem state=2 mt=0x... count=N vel=M ... zone=K          # K must rise at each zone change
projmem layer changed (zone=K ...)                          # the same-World form, named
dodge ... threats=N ... src=mem zone=K frozen=F             # the summary: is memory the source?
dodge frame=... threats=N src=M zone=K ... action=Move      # the decision log
```

**Success:** `src=mem` in the steady state, `zone` rising at each transition, `frozen` small
(a few per burst; run 10 had two one-walk `frozen == count` frames at layer steps, so judge
that shape, not a single sample), `threats` tracking `count` (minus cull/cap), and
`action=Move` with a heading away from the bullet when one is closing.

**Failure branches, in the order they would appear:**

1. `src=ring` for the whole run while `projmem state=2` was available → the host's read path,
   not the walk: check `DodgeHost projread` in the same session (it prints the same header the
   host reads), and whether the run used `--source ring`.
2. `projmem` never reaches `state=2` → the walk, not the consumer: this is the old handoff's
   §3 checklist (`projnear`, `projgate`, `projmove`), unchanged.
3. `frozen` ≈ `count` for many seconds → the velocity never becomes known (`dt` or the
   previous-walk hash); the probe's `projmem vel NONE` line says which reason. A frozen bullet
   is a point hazard, so the dodge will under-react, not over-react.
4. Threats appear/disappear every other walk → the key is changing under a live bullet: the
   `zone=` field in the log says whether the walk bumped the generation, and `bucket`-style
   churn in `count`/`nodes` would point at a `List` reallocation being misread as a zone change
   (the case the container/list identity is meant to exclude).
5. `zone` rises on every walk → the same defect in the other direction: either the layer really
   is being replaced (a `nodes=` step at each bump) or the identity is being taken from the
   array rather than the objects.
6. A bullet is published at a position that is not where the client draws it → the position
   offset (`+0x148`) or the node serial (`+0xD0`) moved in a new build; `objdump bullet-first`
   is the input, and `projmem pinned layer ... did not verify` would have said so first.
7. The character dies on a frame that decided `Move` → look for `Escape` in the log: a
   memory-sourced threat set cannot trigger it (`Damage = 0`, §2.2), so a lethal unavoidable
   burst reads as an ordinary move. Re-running the same fight with `--source ring` is the A/B
   that separates "the sensor's damage is missing" from "the move was wrong".

## 4. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`, section **"Projectile memory walk"**: the zone
generation lives in `PmResolve` (records `g_pmResolvedContainer/List`), `PmWalk` (adopts or
bumps it, logs `layer changed`), `PmWorldChanged` (bumps on a replaced World, invalidates the
adoption), and `PmPublish` (`g_pm->zone`). `hook/tools/DodgeHost/`: `ProjMemThreats.cs` (the
live sensor: `Fill`, `FillTrajectory`, `KeyOf`), `ProbeMemory.cs` (`ProjMemBlock`,
`ProjMemSnapshot.Zone`), `DodgeLoop.cs` (`RefreshProjMem`, `UseMem`, `--source`, the `src=`/
`zone=` fields, the `read` section), `HostOptions.cs` (`--source`), `Selftest.cs` (the six new
checks), `Test-DodgeHost.ps1` (the zone and live-read sections). `ThreatBook.cs` is unchanged
and remains the wire model.

## 5. Open work, in priority order

1. **A live dodge from memory.** §3 is the run; nothing else changes until it exists. The
   remaining integration risk is not the solver (unchanged) but the sensor's assumptions above:
   the one-walk frozen state, `HitsPlayer = true`, `Damage = 0` (the escape gate cannot fire —
   §2.2), and the zone key.
2. **Zone coverage of the learning pass.** Run 10 refines rather than closes it: a zone with
   5-15 u announcements is refused (safe, blind), the fighting zone learned. `listoff=392`
   (`_dynamicList`) remains the untried lever for a *fighting* zone that refuses.
3. **Cost.** `maxus` 47-63 ms at a layer load is the only outlier left; slicing the first walk
   across a few ticks is the fix (the discovery scan already works that way).
4. **Ownership.** Derive `HitsPlayer`/`LocalSeedDerived` from the `0x180`-byte node dump, then
   stop publishing the local player's own projectiles as threats.
   **DONE 2026-12-10** (from the full `0x5a8` node): [`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md).
5. **`ProjDesc`** (speed/lifetime/family): with live velocity it is a curvature improvement,
   not a correctness need. `--lifetime` is still the ring's 2.0 s assumption for live bullets.
   **PARTLY DONE 2026-12-10:** `Desc.Size`/`Speed`/`Lifetime` are read and published (the disc
   and the freeze horizon); the per-family `GetPosition` trajectory is still open.

## 6. Evidence

| path | what |
|---|---|
| `hook/obj/native/projmem10-20261209-055736/state.log` | **run 10: the reader's acceptance pass — refused a zone at 5-15 u, learned `0x7ff63c3b0db0` at `dist=0.00` (5/7 votes, `moved=23`), `count` to 78 with `count==vel` in 92/109 snapshots, three zones in two transition forms, `maxus` 47-63 ms** |
| `hook/obj/native/state-selftest/world-zoneswap.log` | offline: `zone 1 -> 2` across the replaced `World`, and the walk re-arms in the new zone |
| `hook/obj/native/DodgeHost/test-*/read-live.txt` | offline: `read` decides from `drelayProjMem` with **no ring**, key `0x300001457` |
| `hook/obj/native/projmem9-20261209-054231/state.log` | run 9: the reader's acceptance under three votes; the serial repeats across zones (1457/1458) |
| `hook/obj/native/projmem6-20261209-043434/state.log` | run 6: the first same-`World` layer swap (672→347 nodes), and `count=49 vel=49` |
