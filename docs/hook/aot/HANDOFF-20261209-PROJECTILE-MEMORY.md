# HANDOFF 2026-12-09 — reading enemy projectiles from memory

**Branch:** `feat/autododge`. **Last commits:** `8326bf8` (the reader),
`7fda7b0` (position offset + scan hardening), plus the resumable-scan commit that
follows this page.

**Where this stands:** the live projectile reader is built, the layer is **found on
the live client**, the position field is **measured**, and the offline suite is
green. Two live runs happened; the first found the layer but had the wrong
position offset, the second was cut short by a scan budget that has since been
made resumable. **No run has yet published a bullet.** The next run is the
acceptance test.

Read with: [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md) (design and log-reading
instructions), [`DIRECT-CALL.md`](DIRECT-CALL.md) §3 (the measured
`World → Player → Position` chain, now corrected).

---

## 1. What is proven

| claim | evidence |
|---|---|
| The game-object layer is a direct field of `World` at **`+0x728`**, and its child list is at **`+8`** | live run 1: `projfind FOUND layeroff=0x728 listoff=8 mode=0 count=376`, player at index 41 |
| The same container also holds 75- and 252-node player-containing lists | run 1 candidates at `listoff=384` and `392`: `GameObjectLayer._staticList` / `_dynamicList` |
| `Node.Position` is a `Vector3` beginning at **`+0x148`** (x), `+0x14C` (y), `+0x150` (z) | run 1 player dump: `+0x148 = 119.5`, `+0x14C = 132.5`, `+0x150 = 0.0` against the client's `Move` `(119.50,132.50)` |
| The discovery scan can be made incremental without losing progress | offline: `--world` fabricates the graph and the resumable pass still finds it; 31/31 checks |
| Position offset self-calibrates from the `Move` sample | run 2: `projfind posxoff 0x148 agrees with wire=(107.50,126.50)` |
| The wire side is healthy in a real dungeon | run 1: 1166 spawn lines, 700 `Projectiles` frames, 0 rejected |

**Not proven:** that a live projectile node reaches `drelayProjMem`. Everything
downstream of "the walk enumerates the layer each tick" is offline-verified only.

## 2. Where run 2 failed, and what changed

Run 2 (`projmem2-20261209-030050`) gave up: `projfind none … containers=22
budget=exhausted` then `20 discovery attempts found no layer`. The 120 ms budget
I had added to stop run 1's 6.5 s stall **aborted the pass** instead of resuming,
so the scan never reached `0x728`.

The fix in this commit:

- the scan **resumes** at the offset it reached (`g_pmScanOff`), so a 50 ms budget
  can only split a pass across ticks, never end it (a full pass is ~512 offsets);
- it gives up only after **8 full passes** (`g_pmScanPasses`), not after N attempts;
- lists of **one** node are legal (an empty zone has only the player), which the
  fabricated-world test needed;
- the offset is re-derived when the layer moves (zone change), with the scan
  cursor and pass counter reset.

Offline after the fix: **31/31 checks pass** (`Test-StateProbe.ps1`), including the
fabricated world (discovery → MethodTable learning → live bullet with measured
velocity 8.07, 3.02) and the wrong-`World.Player` fallback.

## 3. The next run (acceptance)

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\native\StateProbe\build.ps1          # bin\DrelayState.dll
.\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild   # expect 0 failed
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem3 -Seconds 900
```

In game: dungeon → let shooters hit you → stand still 20-30 s → Enter. The probe
is read-only (no keys, `cmdSteer` untouched).

**Success** (in `<evidence>\state.log`):

```
projfind posxoff 0x148 agrees with wire=(...)     # or CALIBRATED
projfind FOUND layeroff=0x728 listoff=8 mode=0 count=2xx
projvote ... dist=...                             # spawns correlate with new nodes
projfind mt=0x... LEARNED from 6/6 votes
projmem bullets n=... vel=(...)                   # |v| in 5-15 u/s
projmem state=2 mt=0x... count=N nodes=M costus=...
```

**Failure branches, in order of likelihood:**

1. `projfind resume at layeroff=…` repeating without `FOUND` → the pass is being
   split but completes; give it 30 s in a world before judging.
2. `FOUND` but `votes=0` and `count=0` → the layer is found by the *identity*
   witness but bullets are not in it, or their positions are not at `0x148`.
   Next lever: pin the dynamic list — `layeroff=0x728 listoff=392 mode=0` (the
   252-node `_dynamicList`, where moving nodes live) — and compare.
3. `FOUND` + `projvote` but no `LEARNED` → votes are split across MethodTables;
   the `projvote` lines name each `mt` and distance, which is enough to pick the
   filter by hand (`projmt=0x…`).
4. `posxoff NOT calibrated` → the player object was not where the wire said; check
   `objpos=` vs `wire=` in the `projfind start` line.

## 4. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`, section **“Projectile memory
walk”**: `PmDiscover` (incremental scan of `World[8..0x1000]` for a container
whose `List<T>`/`T[]` contains the player or a node at the player's position),
`PmTryList`/`PmTryArray`/`PmExamArray` (the two witnesses), `PmCalibratePosOff`,
`PmLocate` (per-tick re-read of the layer), `PmWalk` (node loop, MethodTable filter,
velocity from the previous tick, SEH-guarded), `PmVoteMt`/`PmConsiderMt` (learning
the Projectile MethodTable from wire spawns), `PmPublish` (`drelayProjMem`).
Entry point: `ProjMemFrame`, called from the movement-integrator detour (client
logic tick) with the QPC frame anchor as fallback. Ini keys and the log format are
in `StateProbe/README.md` and `PROJECTILE-MEMORY.md` §3.1. Offline: `StateHost
--world` fabricates the same object shape and `Test-StateProbe.ps1` pins it.

## 5. Open work, in priority order

1. **Publish a live bullet** (the acceptance run above).
2. **`DodgeHost` consumes `drelayProjMem`** and builds threats from observed
   position + velocity, re-anchored every tick — the old adapter's anchor rule
   without `ProjDesc`. The wire ring stays for spawns and for the learning pass.
   Removal becomes "not in the live set", which retires the ghost class outright.
3. **Cost.** ~450 µs/tick was measured for 370 nodes (2-4 % of a 19 ms tick). Fine
   for a first live version; the cheap improvements are a smaller prev-hash and the
   `_dynamicList` (252 nodes instead of 376).
4. **Ownership.** `HitsPlayer`/`LocalSeedDerived` are booleans on the node; once a
   bullet is located, a `projdump` of it plus the wire's owner gives the offsets by
   the same dump-and-verify method that found `+0x148`.
5. **`ProjDesc`** (speed/lifetime/family) — only needed for curvature prediction
   once live positions are flowing; not needed to *see* where a bullet is.

## 6. Evidence

| path | what |
|---|---|
| `hook/obj/native/projmem-20261209-024725/state.log` | run 1: layer found, wrong offset, 1166 spawns |
| `hook/obj/native/projmem2-20261209-030050/state.log` | run 2: offset correct, scan aborted by the budget |
| `hook/obj/native/projmem3-*` | **the next run** |

Nothing in this work touches the user's game-path changes to the scripts
(`Find-GamePath.ps1` and the `$repo` rewrites) — those are uncommitted in the
working tree and were deliberately left out of the commits.
