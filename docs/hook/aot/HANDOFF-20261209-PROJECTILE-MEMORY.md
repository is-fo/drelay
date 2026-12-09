# HANDOFF 2026-12-09 — reading enemy projectiles from memory

**Branch:** `feat/autododge`. **Last commits:** `8326bf8` (the reader), `7fda7b0`
(position offset + scan hardening), `de18f83` (resumable scan), plus the zone-change
commit that follows this page.

**Where this stands:** the reader **works live**. Run 3 (`projmem3`, 03:09) found the layer
in a real dungeon, learned the Projectile MethodTable from six agreeing wire spawns, and
published **13 live bullets** with the walk costing 74-601 µs. It then lost the world at a
zone change — the reader had latched the first `World*` and the transition frees it — and
stayed blind for the last 150 s of the run. That is fixed and pinned offline (45/45 checks).
**Next run is the acceptance test for the fix**, and it also has to answer whether a live
velocity is ever measured (run 3 could not tell: the evidence line was gated wrongly).

Read with: [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md) (design and log-reading
instructions, updated with §3.0.1), [`DIRECT-CALL.md`](DIRECT-CALL.md) §3 (the measured
`World → Player → Position` chain).

---

## 1. What is proven

| claim | evidence |
|---|---|
| The game-object layer is a direct field of `World` at **`+0x728`**, and its child list is at **`+8`** | runs 1 and 3: `projfind FOUND layeroff=0x728 listoff=8 mode=0 count=375 playeridx=50 playerpos=1` |
| The same container also holds 80- and 341-node player-containing lists | run 3 candidates at `listoff=384` / `392`: `GameObjectLayer._staticList` / `_dynamicList` |
| `Node.Position` is a `Vector3` beginning at **`+0x148`** (x), `+0x14C` (y), `+0x150` (z) | run 1 player dump; run 3 bullet dumps: `+0x148 = 117.52`, `+0x14C = 114.40` against the wire spawn position that produced the node |
| The Projectile MethodTable can be learned from the wire | run 3: `projfind mt=0x7ff63c3ab1b0 LEARNED from 6/6 votes (of 1 tables)` |
| A live walk publishes live bullets | run 3: `projmem state=2 mt=0x7ff63c3ab1b0 count=13 nodes=380 ...`, a non-zero count in 13 of the 44 snapshots before the transition |
| The walk is cheap enough for a real tick | run 3: `costus` 74-601 µs for ~375 nodes, `faults=0` |
| The wire side is healthy in a real dungeon | run 1: 1166 spawns; run 3: 213 spawns while the walk was armed, 785 by the end |
| A replaced `World` is followed, not latched | offline: `projmem world changed 0x… -> 0x… (state=2 layeroff=0x400 …)` then `count=2 vel=2` from the new zone; `Test-StateProbe.ps1` 45/45 |

**Not proven:** that a live velocity is ever measured (run 3's log line was suppressed by a
bad gate; see §2 item 2), and that the zone-change fix works in the game (offline only).

## 2. What run 3 found, and what changed

Run 3 (`projmem3-20261209-030931`) is the run described above. Two defects:

1. **The `World*` was latched once.** `if (!g_worldPtr) g_worldPtr = world;` in
   `IntegratorDetour`. A zone change hands the integrator a **new** `World` and frees the old
   object, so from t=44 s every discovery attempt failed with
   `projfind World=0x1558b0521e8 is not an object` (thousands of lines) while `frames=` and
   `count=` froze at 3649/0. Fix:
   - the pointer is refreshed on every tick, debounced over two ticks so a call site that
     alternates two pointers cannot reset the walk per frame;
   - `PmWorldChanged` drops the previous-frame node set (dead pointers from the old zone),
     resets the locate-failure counter and the velocity evidence, and keeps the layer offset
     and the learned MethodTable (both build-/process-stable);
   - it logs `projmem world changed 0x… -> 0x… (state=… layeroff=… mt=…)`;
   - the three `projfind <which hop failed>` lines are capped at 3, so a future failure cannot
     bury the log again.
2. **The velocity evidence was unreadable.** The `projmem bullets` line required
   `g_pmRecs[0].vx != 0`, so a first bullet with no previous frame (or a stale one) suppressed
   it even when its neighbours were measured — run 3 published 13 bullets and printed nothing.
   Fix: the first-bullet line now always fires and carries `dt=`; the snapshot gained
   `vel=N` (published bullets that actually carry a measured velocity); `projmem vel ok
   n=… at=(..) vel=(..)` is the first real measurement; after ~2 s of bullets with no
   velocity `projmem vel NONE: … (prevmiss= jumps= dtzero=)` names the gate.

Offline this is pinned by three new/extended scenarios in `Test-StateProbe.ps1`:

- `SH_WORLDHOOK=1` — the walk is driven from a **real detour** on a host function with a
  `World*` argument (the game path, not the frame-anchor fallback);
- `SH_WORLDSWAP=1` — the detour is then handed a **second World object** after the
  MethodTable is learned: the walk must log `world changed`, must not scan the old world
  (no `is not an object`), and must re-arm with `count=2 vel=2` in the new zone;
- `SH_FROZEN=1` — the negative control: bullets that never move must publish
  `count>0 vel=0` and log `vel NONE`.

Suite: **45 checks, 0 failed.** The old "velocity matches the host's 8,3 u/s" check moved to
the `vel ok` line (the first bullet of the first frame has no previous position, so `rec[0]`
is legitimately zero there).

## 3. The next run (acceptance)

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\native\StateProbe\build.ps1          # bin\DrelayState.dll
.\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild   # expect 0 failed (45)
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem4 -Seconds 900
```

In game: dungeon → let shooters hit you → stand still 20-30 s → **walk back through a portal
(or die and return) so the zone changes at least once** → repeat → Enter. The probe is
read-only (no keys, `cmdSteer` untouched).

**Success** (in `<evidence>\state.log`), in this order:

```
projfind posxoff 0x148 agrees with wire=(...)
projfind FOUND layeroff=0x728 listoff=8 mode=0 count=2xx
projvote ... / projfind mt=0x... LEARNED from 6/6 votes
projmem bullets n=... first=(...) vel=(...) mt=0x... dt=0.0... ids=0x...   # ids: the +0x15C lead
projmem vel ok n=... at=(...) vel=(...) dt=0.0...     # |v| in 5-15 u/s
projmem state=2 mt=0x... count=N vel=M nodes=... costus=...
projmem world changed 0x... -> 0x... (state=2 layeroff=0x728 mt=0x...)
projmem state=2 ... count=N vel=M ... frames=still rising after the change
```

**Failure branches, in order of likelihood:**

1. `projmem vel NONE ... (dtzero=NNN)` → the walk's `dt` is unusable (two walks in the same
   QPC tick, or a stride problem). Next lever: differentiate against a fixed 1/90 s instead of
   the measured `dt`, or drop the `dt > 0.001` gate.
2. `projmem vel NONE ... (jumps=NNN)` → the position we read for a bullet is not updated per
   tick (it jumps >4 u or stands still). Next lever: `projdump` a bullet twice a few frames
   apart and compare `+0x148`, and try the `_dynamicList` (`listoff=392`) where moving nodes
   live.
3. `projmem vel NONE ... (prevmiss=NNN)` → node pointers are re-created each frame; then the
   identity key for the previous frame must become something else (e.g. the node's id field).
4. `world changed` never printed although you changed zones → the transition kept the same
   `World` after all, and the "layer moved" path (`PmLocate` fails 150x → rediscover) is the
   one that has to work; check that `projfind FOUND` appears a second time.
5. `FOUND` but `votes=0` and `count=0` for 30 s → same as before: try the dynamic list, or
   `projmt=0x…` pinned from the previous run (per-process due to ASLR).

## 4. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`, section **“Projectile memory walk”**:
`PmDiscover` (incremental scan of `World[8..0x1000]` for a container whose `List<T>`/`T[]`
contains the player or a node at the player's position), `PmTryList`/`PmTryArray`/
`PmExamArray` (the two witnesses), `PmCalibratePosOff`, `PmWorldChanged` (follow a replaced
`World`), `PmLocate` (per-tick re-read of the layer), `PmWalk` (node loop, MethodTable filter,
velocity from the previous tick, SEH-guarded), `PmVoteMt`/`PmConsiderMt` (learning the
Projectile MethodTable from wire spawns), `PmPublish` (`drelayProjMem`). Entry point:
`ProjMemFrame`, called from the movement-integrator detour with the QPC frame anchor as
fallback. Offline: `StateHost --world` fabricates the same object shape (plus a second world
and a fake integrator for the zone change) and `Test-StateProbe.ps1` pins it.

## 5. Open work, in priority order

1. **Publish a live bullet across a zone change** (the acceptance run above), and see `vel ok`.
2. **`DodgeHost` consumes `drelayProjMem`** and builds threats from observed position +
   velocity, re-anchored every tick — the old adapter's anchor rule without `ProjDesc`. The
   wire ring stays for spawns and for the learning pass. Removal becomes "not in the live
   set", which retires the ghost class outright.
3. **Cost.** 74-601 µs/tick was measured for ~375 nodes (2-4 % of a 19 ms tick). The cheap
   improvements are a smaller prev-hash and the `_dynamicList` (341 nodes, and it holds the
   moving ones).
4. **Ownership and identity.** `HitsPlayer`/`LocalSeedDerived` are booleans on the node; once a
   bullet is located, a `projdump` of it plus the wire's owner gives the offsets by the same
   dump-and-verify method that found `+0x148`. For identity, the run-3 dumps carry what looks
   like a per-object serial at `+0x15C` (player `0x36`; bullets `0x2ce`, `0x2d1`, `0x2d2`,
   `0x2d3`). The first-bullet line now publishes the first four (`ids=0x...`), so the next run
   either confirms them (distinct, constant per bullet) or refutes them with evidence — the
   consumer needs that key before it can retire the ghost class.
5. **`ProjDesc`** (speed/lifetime/family) — only needed for curvature prediction once live
   velocities are flowing.

## 6. Evidence

| path | what |
|---|---|
| `hook/obj/native/projmem-20261209-024725/state.log` | run 1: layer found, wrong offset, 1166 spawns |
| `hook/obj/native/projmem2-20261209-030050/state.log` | run 2: offset correct, scan aborted by the budget |
| `hook/obj/native/projmem3-20261209-030931/state.log` | run 3: **live bullets published**, zone change lost the world at t=44 s |
| `hook/obj/native/state-selftest/world-zoneswap.log` | offline: detour path + a replaced World, walk re-arms with `vel=2` |
| `hook/obj/native/state-selftest/world-frozen.log` | offline: negative control, `vel NONE` explains a zero velocity |
| `hook/obj/native/projmem4-*` | **the next run** |

Nothing in this work touches the user's game-path changes to the scripts
(`Find-GamePath.ps1` and the `$repo` rewrites) — those are uncommitted in the working tree and
were deliberately left out of the commits.
