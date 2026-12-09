# HANDOFF 2026-12-09 — reading enemy projectiles from memory

**Branch:** `feat/autododge`. **Last commits:** `8326bf8` (the reader), `7fda7b0`
(position offset + scan hardening), `de18f83` (resumable scan), `a4ba9cf` (follow a
replaced World), `0c9d894`/`c39f3ee` (learn the moving class, vote ordering + survey), and
the fallback-window commit that follows this page.

**Where this stands:** the reader **works live**, the filter does not always. Run `projmem6`
(04:34) is the acceptance pass under the second learning rule: the pin armed in the first
frame, the Projectile MethodTable was learned from a 12-vote burst, **49 live bullets were
published, every one with a measured velocity**, and the survey showed the learned class
moving (`41/47`). Run `projmem7` (05:06) then falsified the *third* rule — one vote was enough
— by learning a class of ~50 moving characters from a single coincidental vote: it published
178 "bullets" of which only 26 ever carried a velocity, while the real projectile class from
run 6 moved in the same layer and never got a vote. The movement rule now needs **three**
corroborating votes, and a `projgate` line reports the vote gate's coverage so the next run can
say why the real class was never matched. Identity is down to one candidate (`+0xD0`: unique
per node, stable over 20 walks), with the `bullet-peer` dump added to prove uniqueness.
Offline: 59 checks, 0 failed. The next piece of work is the gate (possibly `listoff=392`),
then identity, then `DodgeHost` consuming `drelayProjMem`.

Read with: [`PROJECTILE-MEMORY.md`](PROJECTILE-MEMORY.md) (design, algorithm and log-reading
instructions), [`DIRECT-CALL.md`](DIRECT-CALL.md) §3 (the measured
`World → Player → Position` chain).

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
| **Live bullets are published, with velocity** | run A and run 6: `projmem state=2 … count=49 vel=49`, `projmem vel ok n=12 … vel=(0.00,5.02)`, and run 6's survey pushes the learned table to `41/47` moved |
| A zone change replaces the `World` and the walk recovers | run A: `projmem world changed 0x… -> 0x…` then `frames=` kept rising through two transitions; run 6: returning to the Nexus kept the same `World` but swapped the layer (672→347 nodes) and the walk followed it |
| A **static** class at the spawn point can outvote the real one | run B/5: `projmem vel NONE … (prevmiss=4 jumps=7 dtzero=0)` with `vel=0` forever; the learned class's positions never changed |
| Learning now prefers the class that moves | offline: a fabricated world with a competing static class at each spawn point still learns the moving one (`moved=240` vs the decoy's `0`); live run 6: the learned class moves `41/47` |
| **One vote is not enough** | live run 7: a ~50-node character class got one coincidental vote near a spawn, passed `moved>=3`, and was published as 178 "bullets" (vel at most 26); the movement rule now needs three votes |
| The vote gate reports whether it fires | offline: `projgate new=2 near=2 spawns=1032 votes=2 min=0.00` while learning; run 7 had 880 spawns and 3 votes, and could not have said which failed |
| The vote fallback cannot decide before it has seen movement | run 6 exposed exactly that (`LEARNED … moved=0` in the vote walk); offline: the frozen world now must log `moved=0 watched=≥0.7s` |
| A node created before its spawn packet still votes | offline: `SH_LATESPAWN=1` → `projvote … delay=0.14`, and the moving class is still learned |
| The once-a-second `projmove` survey names the moving classes | offline: `projmove moved/seen 0x…:9/11 … 0x…:0/11`; it always includes the learned table |
| A pinned layer is verified, not trusted, and falls back to the scan | offline: good pin → `pinned layer verified … (no scan)`; wrong pin → `projfind FOUND` by scan; live run 6: armed in the first frame with `count=396 playeridx=50` |
| The walk is cheap in steady state | run 6: `costus` 1.5-2.1 ms for 660-735 nodes, `faults=0`; **one 149-200 ms walk per new layer** (cold reads) is the remaining cost outlier |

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

## 2.2 The 04:34 run (`projmem6-20261209-043434`) — acceptance, and the fallback's last trap

The pin armed in the first frame (`count=396 playeridx=50 (no scan)`), and the client then
spent 28 s in the Nexus (no spawns, no votes). The first dungeon spawn burst (two `0x56`
records, both `type=1824 amount=6`) produced **twelve votes in one walk**, all for one table,
`dist=1.00`, `age=0.026`, `delay=0.000`:

```
projfind mt=0x7ff63c3b0db0 LEARNED from 12/12 votes moved=0 after 1378 frames (of 1 tables: …:12/0)
projmem bullets n=12 first=(186.417,2022.932) vel=(-4.35,2.51) mt=0x7ff63c3b0db0 dt=0.0218
projmem vel ok n=12 at=(187.38,2023.49) vel=(0.00,5.02) max=5.03 dt=0.0218
projmem state=2 mt=0x7ff63c3b0db0 count=49 vel=49 nodes=672 … costus=1538
```

and later surveys show that learned table moving: `0x7ff63c3b0db0:37/43`, then `41/47`, while
the other classes sit at `0/…`. So the movement-first rule and the vote ordering are confirmed
on a live dungeon — but `moved=0` on the `LEARNED` line is a defect, and the same run shows it
precisely: the 600-frame fallback gate had been open since the Nexus (30 s of walking), so the
vote majority decided **in the walk the votes arrived in**, where no node of that table had been
read twice. The class moved on the next walk. Fixed: the fallback now requires
`PM_VOTE_WATCH_SEC` (0.75 s) since the winning table's first vote, and the `LEARNED` line
carries `watched=`. Offline, the frozen world is the negative control (`moved=0 watched=8.08s`).

Two more facts from the run, both in `PROJECTILE-MEMORY.md` §3.0.3:

- **A zone change can keep the same `World`.** Returning to the Nexus at t≈64 s swapped the
  layer (672→347 nodes, `count=0`) with `World=0x21850e631c0` unchanged and **no
  `projmem world changed` line**; `frames=` rose to ~13 000 over the remaining 127 s. Both
  forms of transition are survivable.
- **One 150-200 ms walk per new layer.** `maxus=149293` then `200024` at the two layer loads,
  against 1.5-2.1 ms for 660-735 nodes in steady state. That is the cost item, not the walk.

**Identity.** The four `projdump` bullet dumps (0x180 bytes) nominate `+0xB8/+0xBC` (unit
direction, all four exactly 1.000), `+0xC0`/`+0xE0` (equal scalars 8.116-11.257) and `+0xD0`
(small monotonic int 1866-1869), and refute `+0x15C` again (it is `0x3f3f7a32` on every bullet
here, `1.0f` in the 03:4x runs — per-zone, not per-node). The probe now dumps the first
published bullet of the zone twice, twenty walks apart (`objdump bullet-first` /
`objdump bullet-later`), which is the measurement that names the real key.

## 2.3 The 05:06 run (`projmem7-20261209-050601`) — one vote learned a character class

The identity run lasted 172 s, decoded **880 spawn announcements**, survived a replaced `World`
and published up to **178 "bullets"** — of which only **26 ever carried a velocity**:

```
projvote mt=0x7ff63c3ab1b0 … dist=1.87 vote=1      (static spawn-anchor class)
projvote mt=0x7ff63c3ab1b0 … dist=1.60 vote=2
projvote mt=0x7ff63c3b8100 … dist=2.38 vote=3      (one vote on a ~50-node class)
projfind mt=0x7ff63c3b8100 LEARNED from 1/3 votes moved=12 after 289 frames watched=2.48s
projmem state=2 mt=0x7ff63c3b8100 count=45 … (max count 178, max vel 26)
```

`0x7ff63c3b8100` is a **character** class, not projectiles: in run 6's first 28 s it already
had 45-56 nodes, 13-24 of them moving, while `projectiles frames=0` — nothing had spawned. And
the real projectile class from run 6, `0x7ff63c3b0db0`, was in this run's layer and moving
later (`17/32`, `27/32`, `29/37`) but never got a vote; once a MethodTable is learned the
learning pass stops, so a wrong early learn poisons the run.

The two lessons, both now implemented and pinned offline:

- **A single coincidence may not define the filter.** The movement rule now needs **three**
  corroborating votes (`PM_MOVE_MIN_VOTES`), not one. The fallback is unchanged (six votes,
  75 %, after its 0.75 s observation window).
- **The vote gate has to say whether it fires at all.** The 2 s survey now prints
  `projgate new=N near=M spawns=S votes=V min=D` while learning. Run 7 predates the line; the
  next run will say whether the gate is unreachable (`near=0`, large `min` — then the live
  bullets are probably in `_dynamicList`, `listoff=392`) or merely too few votes per class.

Identity from this run, which is the other half:

- `+0x15C` is refuted again: `ids=0x3f800000` on every bullet (1.0f), per-zone.
- The `bullet-first`/`bullet-later` pair (same node, 20 walks) changed only the position
  (`+0x148/+0x14C`) and two floats (`+0x124/+0x128`); everything else was constant, including
  `+0xB8/+0xBC` (unit direction) and `+0xD0`.
- Across the two vote-time dumps of the **same static class** at the same tick, `+0xD0`
  differs per node (515 vs 520; the character node 524), and it was constant over the 20-walk
  pair — **unique per node and stable over time**. The `bullet-peer` dump added after this run
  is what proves that within the learned class at one tick.
- The zone change was the replaced-`World` form (`projmem world changed 0x1f891c42040 ->
  0x1f8928158d8`) and the walk survived it; cost 122-1 547 µs with one 44.5 ms cold walk.

## 3. The next run (gate coverage + identity)

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild   # expect 0 failed (59)
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem8 -Seconds 900
```

Same in-game script as before: dungeon → take hits → stand still 20-30 s → change zone at
least once → repeat → Enter. Read-only. If the first run shows the gate never fires
(`near=0`), repeat the same session with `listoff=392` (`_dynamicList`) in
`hook/tools/native/StateProbe/bin/drelay-state.ini` — that is the one open layout question.

**Success, in order:**

```
projmem pinned layer verified layeroff=0x728 listoff=8 mode=0 count=2xx playeridx=.. (no scan)
projmove moved/seen 0x...:N/M ...             # some class must move: N > 0
projgate new=N near=M spawns=S votes=V min=D  # M > 0 and V > 0: the gate is reachable
projfind mt=0x... LEARNED from 3+/T votes moved=N watched=...  # movement rule: V >= 3, moved >= 3
projmem vel ok n=... at=(...) vel=(...) max=... dt=0.0...
projmem state=2 mt=0x... count=N vel=M nodes=... costus=...    # M close to N, N in the dozens
objdump bullet-first node=0x... bytes=384 posxoff=0x148
objdump bullet-peer  node=0x... bytes=384 posxoff=0x148       # a second node, same class
objdump bullet-later node=0x... bytes=384 posxoff=0x148       # the first node, 20 walks on
```

Then in the log: `bullet-first` vs `bullet-peer` names the per-node field (`+0xD0` is the
candidate: 515 vs 520 in run 7), and `bullet-first` vs `bullet-later` says whether it is stable.
`count`/`vel` must be close (a class whose published nodes mostly have `vel=0` is characters,
run 7), and a zone change must leave `frames=` rising.

**Failure branches:**

1. `projgate near=0` with `spawns>0` and `min` in the units → the gate never reaches. If the
   first run does this, repeat with `listoff=392` (`_dynamicList`); the live bullets may not be
   in `_children`.
2. `projgate votes>0` but `LEARNED` never appears → votes are on the static class (moved=0) and
   the real class is not being voted for; `projmove` names which class actually moves.
3. `projmove` shows **nothing** moving but the player → the list holds anchors, not live
   nodes: pin `listoff=392` (`_dynamicList`) or `listoff=384`.
4. `pinned layer … did not verify` then a long scan → the layout moved (a different build):
   let the scan find it and pin what it prints.
5. `vel NONE … (same=NNN)` → the published class does not move; see branch 3.
6. `vel NONE … (prevmiss=NNN)` → node pointers are re-created each frame; identity has to
   come from a field, not the pointer.
7. `bullet-later` unreadable or a different node's layout → the node was recycled within the
   20 walks; a bullet's life is ~1 s, so the later dump should be *within its life* or on a
   long-lived class — that is a probe change, not a run instruction.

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

1. **Make the vote gate reach the class that moves** (run 7's open question). The `projgate`
   line answers whether the announcements and the live bullets are in the same list; if
   `near=0` while `projmove` shows a moving class with 20-40 nodes, pin `listoff=392`
   (`_dynamicList`) for a run and compare.
2. **Identity, from the dump trio**: `bullet-peer` (uniqueness at one tick) and
   `bullet-later` (stability over time). `+0xD0` is the candidate (515 vs 520 across two
   static-class nodes; constant over 20 walks; 1866-1869 across four projectile nodes in run
   6); `+0x15C` is refuted for good.
3. **`DodgeHost` consumes `drelayProjMem`** and builds threats from observed position +
   velocity, re-anchored every tick — the old adapter's anchor rule without `ProjDesc`.
   Removal becomes "not in the live set", which retires the ghost class outright. The read
   layer already exists (`ProjMemBlock` in `hook/tools/DodgeHost/ProbeMemory.cs`, printed by
   `DodgeHost projread`, checked offline by `Test-DodgeHost.ps1`); what is missing is the
   decision path: `ThreatBook` still builds every threat from the spawn ring. Matching a live
   record across ticks can start from the pointer (stable within a zone) and switch to the
   identity field once (2) lands.
4. **Cost.** Steady state 1.5-2.1 ms/tick for 660-735 nodes; the remaining outlier is one
   149-200 ms walk per new layer (cold reads), which should be sliced like the discovery scan.
   The cheap steady-state improvement is `listoff=392` (the `_dynamicList`, ~340 nodes, and it
   holds the moving ones).
5. **Ownership.** The live read can carry the node's `HitsPlayer`/`LocalSeedDerived` booleans
   once their offsets are derived the same way; the same `0x180`-byte dump is the input.
6. **`ProjDesc`** (speed/lifetime/family) — a curvature improvement, not a correctness need.

## 6. Evidence

| path | what |
|---|---|
| `hook/obj/native/projmem-20261209-024725/state.log` | run 1: layer found, wrong position offset |
| `hook/obj/native/projmem2-20261209-030050/state.log` | run 2: offset right, scan aborted by the budget |
| `hook/obj/native/projmem3-20261209-030931/state.log` | run 3: first published bullets, wrong (static) class, world lost at the zone change |
| `hook/obj/native/projmem4-20261209-034626/state.log` | **run A: the acceptance pass — `count=49 vel=49`, two zone changes survived** |
| `hook/obj/native/projmem4-20261209-034826/state.log` | run B: static class learned (`vel=0`, `vel NONE`), 45 s discovery, `maxus=192788` |
| `hook/obj/native/projmem5-20261209-041322/state.log` | 04:13 run: pin verified in one frame, but one burst of six static votes and nothing for 220 s (vote ordering) |
| `hook/obj/native/projmem6-20261209-043434/state.log` | **run 6: acceptance under the new rules — 12/12 votes, `count=49 vel=49`, the learned class moves `41/47`, a same-World zone swap, the fallback `moved=0` defect, and the identity dumps** |
| `hook/obj/native/projmem7-20261209-050601/state.log` | **run 7: one vote learned a character class (`count` up to 178, `vel` at most 26), the real class moving and unvoted, `+0xD0` named as the identity candidate, a replaced `World` survived** |
| `hook/obj/native/state-selftest/world.log` | offline: the decoy static class loses to the moving one, and the survey names the learned table |
| `hook/obj/native/state-selftest/world-pinned.log` | offline: a good pin verifies with no scan |
| `hook/obj/native/state-selftest/world-pin-bad.log` | offline: a wrong pin falls back to the scan |
| `hook/obj/native/state-selftest/world-late-announce.log` | offline: a node created before its announcement still votes, and the survey names the moving class |
| `hook/obj/native/state-selftest/world-frozen.log` | offline: the vote fallback waits out its window (`moved=0 watched=8.08s`) and `vel NONE` names the reason |
