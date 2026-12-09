# HANDOFF 2026-12-09 — reading enemy projectiles from memory

**Branch:** `feat/autododge`. **Last commits:** `8326bf8` (the reader), `7fda7b0`
(position offset + scan hardening), `de18f83` (resumable scan), `a4ba9cf` (follow a
replaced World), plus the "learn the moving class" commit that follows this page.

**Where this stands:** the reader **works live, end to end**. Run `projmem4` (03:46) is the
acceptance pass: layer found, Projectile MethodTable learned in a real dungeon, **49 live
bullets published, every one with a measured velocity**, and two zone changes survived
(`count=49 vel=49`, `costus` 350-490 µs). Two later runs (03:48 and 04:13) learned a
*static* class instead — positions that never change, so `vel=0` — and the 04:13 run also
showed that after one burst of six votes on static nodes, no other class got a vote for the
remaining 220 s. That is the signature of a client that creates the projectile node
**before** the spawn packet is decoded, and it is now handled: new nodes are held for 0.6 s
and voted when a matching announcement arrives, either way round, plus a once-a-second
`projmove` survey that names the classes which actually move. The pin and the offline suite
(55 checks) are green; one more dungeon run should confirm.

Read with: [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md) (design, algorithm and log-reading
instructions), [`DIRECT-CALL.md`](DIRECT-CALL.md) §3 (the measured
`World → Player → Position` chain).

---

## 1. What is proven

| claim | evidence |
|---|---|
| The game-object layer is a direct field of `World` at **`+0x728`**, its child list at **`+8`** | every live run: `projfind FOUND layeroff=0x728 listoff=8` (or `projmem pinned layer verified …`) |
| `Node.Position` is a `Vector3` at **`+0x148` (x), `+0x14C` (y), `+0x150` (z)** | run 1 player dump; run A bullets move by exactly `8.00, 3.00 u/s` in the fabricated world and by measured wire speeds live |
| The Projectile MethodTable can be learned from wire spawns on the live client | run A: `projfind mt=0x7ff63c3b0db0 LEARNED … moved=…` |
| **Live bullets are published, with velocity** | run A: `projmem state=2 … count=49 vel=49` and `projmem vel ok n=6 … vel=(-1.70,0.98)` |
| A zone change replaces the `World` and the walk recovers | run A: `projmem world changed 0x… -> 0x…` then `frames=` kept rising through two transitions |
| A **static** class at the spawn point can outvote the real one | run B: `projmem vel NONE … (prevmiss=4 jumps=7 dtzero=0)` with `vel=0` forever; the learned class's positions never changed |
| Learning now prefers the class that moves | offline: a fabricated world with a competing static class at each spawn point still learns the moving one (`moved=3` vs the decoy's `moved=0`) |
| A node created before its spawn packet still votes | offline: `SH_LATESPAWN=1` → `projvote … delay=0.14`, and the moving class is still learned |
| The once-a-second `projmove` survey names the moving classes | offline: `projmove moved/seen 0x…:9/11 … 0x…:0/11` |
| A pinned layer is verified, not trusted, and falls back to the scan | offline: good pin → `pinned layer verified … (no scan)`; wrong pin → `projfind FOUND` by scan |
| The walk is cheap | run A: `costus` 350-490 µs for ~500 nodes, `faults=0` |

**Not proven:** that the movement-based filter picks the right class in every zone (it has
one offline reproduction of the failure, not a live one yet), and that the pinned default
survives a build change (it is verified every run, so a wrong pin costs a scan, not a wrong
read).

## 2. What the two 03:4x runs found

Both runs were `projmem4`; the tags differ only by start time.

**Run A (`projmem4-20261209-034626`) — the acceptance pass.** The player was in a dungeon
with shooters. The reader published bullets within seconds of learning the type, and the
velocity was real:

```
projfind mt=0x7ff63c3b0db0 LEARNED from 10/12 votes (of 2 tables)
projmem bullets n=10 first=(1221.131,603.817) vel=(0.00,0.00) mt=0x7ff63c3b0db0 dt=0.0112
projmem vel ok n=6 at=(1195.63,597.20) vel=(-1.70,0.98) dt=0.0112        # |v| ~2 u/s here
...
projmem state=2 mt=0x7ff63c3b0db0 count=49 vel=49 nodes=544 ... costus=363
```

`count=49 vel=49` is the line that matters: 49 live bullets, every one carrying a measured
velocity, and the walk survived two `world changed` transitions. (The magnitudes are the
game's slow families; `max=` in the `vel ok` line is the fastest bullet that walk.)

**Run B (`projmem4-20261209-034826`) — two defects, both now fixed.**

1. *It learned the wrong class.* `projfind mt=0x7ff63c3ab1b0 LEARNED from 5/6 votes (of 2
   tables)` — the same table run 3 learned. Its nodes never move, so every published bullet
   had `vel=0`, and `projmem vel NONE … (same=…)` says so. A static class sitting near the
   announced spawn position collects votes exactly like a bullet, and the loose vote gate
   (`1.5 + 14·age`, up to 17 u at 1.15 s) let it: run 3's votes were cast at 11-16 u from
   the spawn. The fix has two parts:
   - the vote gate now requires the announcement to be **young** (age < 0.35 s, tolerance
     `1.5 + 8·age`), which is what "a node appearing where a projectile just spawned"
     means;
   - the per-table **movement** counter is the real discriminator: a table whose nodes are
     seen to move wins with a single corroborating vote, and the vote majority is only a
     fallback after ~600 walks (6.7 s), logged with `moved=0` so a static filter is visible
     instead of silent.
2. *Discovery was slow and stalled the frame.* The scan took 45 s (in 50 ms slices, one
   `maxus=192788` — a 192 ms tick). The layer offsets have been `0x728/8` in every run on
   this build, so they are now the **default** (`layeroff=0x728 listoff=8 listmode=0`),
   verified on the first walk by the player-in-the-list witness. A run starts armed in one
   frame; a pin that stops verifying falls back to the scan, and `layeroff=0` restores
   scan-first. `maxus` should now stay at the walk cost, not the scan.

Also refuted: the `+0x15C` candidate serial. It reads `0x3f800000` = `1.0f` for every
bullet, so it is not an id (`ids=0x3f800000,3f800000,…` in both runs). Identity across
ticks still needs a real field — see §5 item 4.

## 2.1 The 04:13 run (`projmem5-20261209-041322`) — vote ordering

The pin did its job: `projmem pinned layer verified layeroff=0x728 listoff=8 mode=0 count=377
playeridx=49 (no scan)` in the first frame, and the walk then ran at 300-330 µs/tick for
14 782 frames. But the filter it learned was again the static class
(`moved=0`, `same=4072`), and the vote log shows why:

```
projvote … mt=0x7ff63c3ab1b0 … dist=0.44 … vote=1     (six votes in one burst)
projfind mt=0x7ff63c3ab1b0 LEARNED from 6/6 votes moved=0 after 1356 frames
projmem vel NONE: 181 frames of 19 bullets … (prevmiss=39 … same=4072)
```

Six votes were cast in the first ~0.2 s, all for nodes that had just appeared at spawn
positions, and **no other class was ever voted for** in 451 spawn announcements. A vote
required "the node is new in this walk AND a young spawn record already exists", so a client
that predicts its own projectile — creating the node a frame or two before the packet is
decoded — can never be voted for. That is the model, and it was wrong.

The fix, and the instrument that would have caught it:

- **pending votes**: new nodes are held for 0.6 s (128-entry ring) and voted when a matching
  young announcement appears, either order. `projvote` now carries `delay=` (how old the node
  was when it was voted), so a delayed vote is visible.
- **`projmove` survey**: once every 2 s, the walk reports `moved/seen` per MethodTable for the
  three classes with the most movement, plus the learned one. The 04:13 log could not answer
  "is there a moving class in this list at all?"; this line answers it.

Offline, `SH_LATESPAWN=1` makes the fabricated host create the node ~150 ms before it
announces it, which is the ordering the live run showed; the vote then comes from the held
node (`delay=0.1x`), the moving class is still the one learned, and the survey shows
`moved/seen` 9/11 for it against 0/11 for the static decoy.

## 3. The next run (acceptance)

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild   # expect 0 failed (55)
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem6 -Seconds 900
```

In game: dungeon → take hits → stand still 20-30 s → **change zone at least once** (portal or
death) → repeat → Enter. Read-only: no keys, `cmdSteer` untouched.

**Success, in order:**

```
projmem: pinned layeroff=0x728 listoff=8 mode=0 mt=0x0 (verifying)
projmem pinned layer verified layeroff=0x728 listoff=8 mode=0 count=2xx playeridx=.. (no scan)
projlearn first new node=0x... pos=(..) age=0.0.. dist=0.0. tol=2.0. spawns=..
projmove moved/seen 0x...:N/M ...            # some class must move: N > 0
projfind mt=0x... LEARNED from ... votes moved=N ...   # N >= 3
projmem vel ok n=... at=(...) vel=(...) max=... dt=0.0...
projmem state=2 mt=0x... count=N vel=M nodes=... costus=...
projmem world changed 0x... -> 0x...      # then frames= keeps rising
```

The two lines to compare: `LEARNED … moved=` must be `>= 3`, and `count`/`vel` in the
snapshot must be non-zero and close to each other. `projmove` is the tie-breaker between the
two remaining unknowns below.

**Failure branches:**

1. `projmove` shows a moving class that is **not** the learned one → the vote still misses it
   (its nodes are not being associated with a spawn at all). Levers: the distance/age gate
   (`projvote … dist=` shows the miss), or the node's `+0x148` is not its spawn position for
   that family.
2. `projmove` shows **nothing** moving but the player → the list holds anchors, not live
   nodes: pin `listoff=392` (`_dynamicList`) or `listoff=384`.
3. `pinned layer … did not verify` then a long scan → the layout moved (a different build):
   let the scan find it and pin what it prints.
4. `vel NONE … (same=NNN)` → the published class does not move; see branch 2.
5. `vel NONE … (prevmiss=NNN)` → node pointers are re-created each frame; identity has to
   come from a field, not the pointer.

## 4. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`, section **“Projectile memory walk”**:
`PmVerifyPinned` (player-in-the-list witness for the configured offsets), `PmDiscover`
(incremental fallback scan of `World[8..0x1000]`), `PmResolve`/`PmLocate` (per-tick re-read of
the layer), `PmWalk` (node loop, position read, velocity from the previous tick, per-table
movement, SEH-guarded), `PmVoteMt`/`PmVoteIndexForMt`/`PmConsiderMt` (learning the Projectile
MethodTable: movement first, votes as the fallback), `PmWorldChanged` (follow a replaced
`World`), `PmPublish` (`drelayProjMem`). Entry point `ProjMemFrame`, called from the
movement-integrator detour with the QPC frame anchor as fallback. Offline: `StateHost
--world` fabricates the same object shape (a competing static class, a second World, a fake
integrator) and `Test-StateProbe.ps1` pins all of it.

## 5. Open work, in priority order

1. **Confirm the new learning live** (the run above): `moved=` non-zero, `vel` tracking
   `count`, and a zone change that keeps `frames=` rising.
2. **`DodgeHost` consumes `drelayProjMem`** and builds threats from observed position +
   velocity, re-anchored every tick — the old adapter's anchor rule without `ProjDesc`.
   Removal becomes "not in the live set", which retires the ghost class outright. It needs
   an identity key first (§5 item 4).
3. **Cost.** 350-490 µs/tick for ~500 nodes (2 % of a 19 ms tick). The cheap improvement is
   `listoff=392` (the `_dynamicList`, ~340 nodes, and it holds the moving ones).
4. **Identity and ownership.** The pointer is not a key (a recycled node would inherit a
   position), and `+0x15C` is `1.0f` (refuted). The next probe of a bullet node should diff
   the node's 0x180 bytes between two ticks: whatever moves with the position *and* is
   unique per node is the id. `HitsPlayer`/`LocalSeedDerived` are booleans in the same dump.
   Until then the host can match by nearest predicted position, but that is a heuristic, not
   a fact.
5. **`ProjDesc`** (speed/lifetime/family) — a curvature improvement, not a correctness need.

## 6. Evidence

| path | what |
|---|---|
| `hook/obj/native/projmem-20261209-024725/state.log` | run 1: layer found, wrong position offset |
| `hook/obj/native/projmem2-20261209-030050/state.log` | run 2: offset right, scan aborted by the budget |
| `hook/obj/native/projmem3-20261209-030931/state.log` | run 3: first published bullets, wrong (static) class, world lost at the zone change |
| `hook/obj/native/projmem4-20261209-034626/state.log` | **run A: the acceptance pass — `count=49 vel=49`, two zone changes survived** |
| `hook/obj/native/projmem4-20261209-034826/state.log` | run B: static class learned (`vel=0`, `vel NONE`), 45 s discovery, `maxus=192788` |
| `hook/obj/native/projmem5-20261209-041322/state.log` | 04:13 run: pin verified in one frame, but one burst of six static votes and nothing for 220 s (vote ordering) |
| `hook/obj/native/state-selftest/world.log` | offline: the decoy static class loses to the moving one |
| `hook/obj/native/state-selftest/world-pinned.log` | offline: a good pin verifies with no scan |
| `hook/obj/native/state-selftest/world-pin-bad.log` | offline: a wrong pin falls back to the scan |
| `hook/obj/native/state-selftest/world-late-announce.log` | offline: a node created before its announcement still votes, and the survey names the moving class |
| `hook/obj/native/projmem6-*` | **the next run** |

Nothing in this work touches the user's game-path changes to the scripts
(`Find-GamePath.ps1` and the `$repo` rewrites) — those are uncommitted in the working tree and
were deliberately left out of the commits.
