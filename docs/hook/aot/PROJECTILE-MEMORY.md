# PROJECTILE-MEMORY — reading live projectiles from the 5.9.0 client

**Date:** 2026-12-09. **Branch:** `feat/autododge`. **Status:** the reader and the filter
**work live**, and the record now carries a node identity. Run `projmem6` (04:34) was the first
acceptance pass (49 bullets, all with velocity); runs `projmem7`/`projmem8` (05:06, 05:27) each
learned a class that moves but is not projectiles; run `projmem9` (05:42) is the acceptance
pass under the three-vote rule — in its first zone the announcements were 3.75-15 u from any
new node and the walk **refused to learn** from the two stray votes, then the zone change put
the announcements exactly on the bullet nodes (six votes at `dist=0.00`) and it learned
`0x7ff63c3b0db0`, publishing `count=21 vel=21`, `23/23`, `15/15`, `22/22`. `+0xD0` is the
node's **zone-scoped serial** and is now published in the record's `flags` word. Everything
offline is green (71 checks).

Read with: [`HANDOFF-20261209-AUTODODGE-LIVE.md`](HANDOFF-20261209-AUTODODGE-LIVE.md) §4 (why
the wire cannot answer "where is the bullet"), [`DIRECT-CALL.md`](DIRECT-CALL.md) (the
measured `World → Player → Position` chain this builds on),
[`WIRE-STATE-SPEC.md`](WIRE-STATE-SPEC.md) §2.4/§4 (what the spawn packet does and does not
carry).

---

## 0. One page

The dodge has been steering at **predicted** bullet positions: `Projectiles` (0x56) carries a
spawn and nothing after it, so `DodgeHost` extrapolates a straight line at one average speed.
The old JIT hook did not predict — it read the live `Projectile` objects
(`SensorRead.cs` walked `World.GameObjectLayer.Children`, `TrajectorySampler.cs` read
`Projectile.Position` and called the game's own `ProjDesc.GetPosition`).

This change rebuilds that read natively, in `hook/tools/native/StateProbe`:

- **the layer is discovered** from the `World*` the integrator detour already captures, by
  scanning `World`'s fields for a child collection that **contains the player object** and
  whose player node sits where the client's own `Move` packet says it does;
- **the Projectile MethodTable is learned** from the wire: a node that is new this tick and
  appears near a just-announced spawn is a bullet, and after six agreeing observations its
  MethodTable becomes the filter;
- **live positions and measured velocities** are published to a third shared block,
  `drelayProjMem`, every logic tick.

Nothing is guessed by name: the 5.9.0 image is obfuscated, so `metablob.py find Projectile`
is `ABSENT` and there is no type name to look up. Nothing is guessed by offset either: only
`World+0x3E8` and the position field are measured facts; everything else is found by a witness.

**What is proven, offline.** `Test-StateProbe.ps1` (71 checks) builds the same object shape in
`StateHost --world` and asserts: discovery returns the fabricated offsets exactly
(`layeroff=0x400`, `listoff=0x18`), the MethodTable is learned from the wire spawns, a moving
node is published with the correct velocity (8,3 u/s within tolerance), and the discovery
still succeeds when `World.Player` points at an object that is not in the layer — the case a
wrong player offset produces.

**What is not proven.** That the real layer contains the local player at a field inside
`World`'s first 0x1000 bytes, that the real `Node._children` is at a `List<T>`-shaped offset
inside the layer, and that the real nodes carry `Node.Position` at the same offset. Those are
assumptions with a witness for each; the live log states which one failed if any did.

---

## 1. Why not just call `ProjDesc.GetPosition`?

Because on NativeAOT there is no reflection and no type→vtable map: `ProjDesc` has no name in
the metadata, method records carry no RVA (`NATIVE-MAP.md` §5, `NATIVEAOT-METADATA.md` §4), and
`GetPosition` is virtual. Two facts make the *position* read unnecessary while the descriptor
work is deferred:

1. `Projectile.LateUpdate` commits `Position = AnchorBase() + GetPosition(...)` on every frame
   (`CLIENT-MAP.md` appendix A), so the live `Position` **is** the client's own simulation
   output, curves and homing included;
2. differentiating two consecutive positions gives the velocity, which is all a 600 ms
   horizon needs. The old hook had to model the future because it needed to test candidate
   paths; the host can re-anchor every tick instead, which is exactly the old adapter's
   anchor rule.

The descriptor remains the next step for *families* (a homing bullet's velocity is not
constant), but an observed position plus an observed velocity beats a modelled line at every
frame boundary.

---

## 2. The algorithm

### 2.1 Inputs that are measured, not assumed

| fact | value | source |
|---|---|---|
| `World → Player` | `+0x3E8` | integrator disassembly, `DIRECT-CALL.md` §3 |
| `Node.Position` (x, y, z) | `+0x148 / +0x14C / +0x150` | live object dump, first live run (below) |
| `World*` | the integrator detour's `rcx` | `IntegratorDetour`, `StateProbe.cpp` |
| player position, 5 Hz | client's own `Move` (0x4a) | wire hook |

`Node.Position` is declared on the base `Node`, so the player's offset is the projectile's
offset; that is what the player-node cross-check verifies rather than assumes.

### 2.2 Finding the layer (`projfind`)

For every qword `off` in `World[8 .. 0x1000]` whose value `P` is a sane object (MethodTable in
the image, `u32 flags != 0`, `0x10 < baseSize <= 0x1000`), and for every qword `q` in
`P[8 .. 0x200]`:

- **mode 0** — `*(P+q)` is a `List<T>`: `_items` at +8, `_size` at +0x10 (CoreCLR layout);
- **mode 2** — `P` itself is that `List<T>`;
- **mode 1** — `*(P+q)` is a `T[]`: length at +8, elements at +16.

The backing array is examined over the live prefix and accepted only when **every** element is
a sane object and at least one witness holds:

1. **identity** — one element pointer equals `World+0x3E8`. Then its `Node.Position` is
   compared with the `Move` sample (2 u tolerance, one 200 ms tick of staleness);
2. **position** — one element's `Node.Position` is within 1.5 u of the `Move` sample. This
   still works when `World.Player` is not where the build says it is.

Candidates are logged with `layeroff`, `listoff`, `mode`, `count`, `playeridx`,
`playerdist`, `posmatch`, the first element's MethodTable and its position, and the winner is
the one with the strongest witness (playerpos > identity > position > larger list). If nothing
is found, the World object is hex-dumped once, so a failed run still yields a layout.

**The scan is now the fallback, not the route.** The offsets have been `layeroff=0x728`,
`listoff=8`, `listmode=0` in every run on this build, so they are the default and are
**verified** on the first walk: the local player must still be an element of that list. A
verified pin arms the walk in one frame (`projmem pinned layer verified … (no scan)`); a pin
that keeps failing verification falls back to the scan (run B spent 45 s, in 50 ms slices with
one 192 ms stall, scanning for an offset it already knew). `layeroff=0` restores scan-first.

### 2.3 Learning the Projectile MethodTable

The wire already tells us a spawn happened and where. On each tick the walk records
`(pointer, position)` for every node, so "new this tick" is exact. A node that appears within
`1.5 + 8·age` units of a spawn **younger than 0.35 s** votes for its MethodTable — that is
what "a node materialised where a projectile was just announced" means. (The first version
allowed 1.5 s of age and 14 u/s of tolerance, so a static class sitting 11-16 u from the
announcement was voted in; runs 3 and B learned exactly such a class and then published
positions that never changed.)

**The two events are decoupled.** A client that predicts its own projectiles creates the node
before the spawn packet is decoded, and a vote that requires both "the node is new" and "a
young record exists" in the same tick then never fires — the 04:13 run voted six times in one
burst on static nodes and then nothing for 220 s. So a new node is held for 0.6 s (a 128-entry
ring) and voted when a matching young announcement shows up, in either order; the node's
position is re-read at vote time. `projvote` carries `delay=` (how old the node was), so a
delayed vote is visible.

**Movement, not votes, decides.** A static class can collect more votes than the real one just
by having more instances near the spawn point, so the walk also counts, per table, the frames
in which one of its nodes was seen to move (`moved` in the tally). A table with **three**
corroborating votes and `moved >= 3` wins, most movement first (one vote was the run-7 defect:
a class of ~50 moving characters got a single coincidental vote near a spawn and its 178
members were published as bullets; the same class had already moved in run 6's first 28 s,
before any spawn announcement existed, so it cannot be a projectile). The old rule (six votes
and a 75 % majority) survives only as the fallback after ~600 walks (6.7 s) with no movement at
all, and its line says `moved=0` so a static filter is visible instead of silent:

```
projfind mt=0x... LEARNED from 3/6 votes moved=240 after 241 frames watched=2.48s (of 2 tables: 0x..:3/0 0x..:3/240)
```

**The fallback has its own observation window.** `moved=0` is only a fact once a table's nodes
have been read twice; in the walk where the votes are cast it means "no sample yet". Run 6 made
exactly that mistake: after 30 s of Nexus with no spawns, a 12-vote burst arrived, the 600-frame
gate was already open, and the fallback learned the class in that same walk — printing `moved=0`
for a class that moved on the very next one. It happened to be the right class, but the same
sequence with a static decoy is runs 3/B/5 again. So the fallback may not fire until
`PM_VOTE_WATCH_SEC` (0.75 s) after the winning table's **first vote**; by then the movement rule
has taken the decision whenever the class is alive, and a fallback `moved=0` is a measurement.
`watched=` in the `LEARNED` line says how long the winner was actually observed either way.

**The vote gate reports its own coverage.** While learning, the 2 s survey also prints
`projgate new=N near=M spawns=S votes=V min=D`: new nodes first seen, of which how many fell
inside a young announcement's tolerance (the vote test), announcements seen, votes actually
cast, and the smallest new-node-to-spawn distance. Run 7 had 880 announcements and 3 votes in
172 s; this line says which of the three explanations applies — no spawns (`spawns=0`), new
nodes never near one (`near=0`, large `min`), or votes cast and too few (`votes=near`). It is
measured on first sight, so a node created *before* its announcement (the `SH_LATESPAWN`
ordering) shows up as `near=0` and is still voted by the pending pass; compare it with
`votes=`, not instead of it.

**The first announcement windows are spelled out.** While learning, the first twelve walks
that see new nodes within 15 u of a young announcement print
`projnear spawn=(x,y) ang=A n=K | 0xMT@D dir=(x,y) | …`: the class, distance and unit
direction (`+0xB8/+0xBC`) of each candidate. Runs 7 and 8 learned a class the gate could reach
while the class that moved most never voted; the only honest way to pick the next rule is to
see which class sits where a projectile is announced, and at what distance. Run 9's own
`projnear` is the clearest it has been: in the zone where the walk refused to learn, the
announcements sat 3.75-15 u from every new node (the static class at 10-15 u, `dir=(0,1)`); in
the zone where it learned, the votes came at `dist=0.00`.

**Which classes move at all** is reported too: once every 2 s the walk surveys the layer and
prints `projmove moved/seen <mt>:<moved>/<seen> …` for the three busiest MethodTables **plus
the learned one** (even when it is not in the top three). That line distinguishes "the vote is
missing the moving class" from "this list has no moving class", and a learned entry going to
`0/N` is what "the bullets left this list" looks like — neither was answerable from the log
before.

Every vote is logged (`projvote mt=... pos=... spawn=... age=... dist=... delay=...`) and one
`projlearn first new node=... age=... dist=... tol=...` line is emitted for the first
candidate the pass ever sees, so "votes never start" is diagnosable. The vote is skipped on
the first walked tick (every node is "new" then).

### 2.4 Publishing

`drelayProjMem`, 128-byte header + 512 × 24-byte records `{x, y, vx, vy, mt, serial}`, where
`serial` (the old `flags` word) is the node's `+0xD0` value: unique within a zone at one tick,
stable for a node's life, and repeated across zone transitions — a zone-scoped identity key.

**Player-owned shots are filtered in block version 2, and the offsets are measured, not
assumed.** The first attempt guessed `BaseSize - 96`, read zeros and withheld every threat
(2026-12-09 17:47); it was reverted. The second attempt assumed the C# declaration order was
reproduced verbatim (four consecutive booleans, `Desc` 8 bytes before them, `Damage` 40
before them) — and on 2026-12-10 two live runs published thousands of bullets with
`rad=0 dmg=0 ownknown=0`, i.e. it never adopted anything. The full-object dumps those runs
left behind showed why: NativeAOT packs the class's booleans into a hole near the END of the
object and reorders them, so in the live 5.9.0 client the fields are

| field | node offset | how it is validated |
|---|---|---|
| `Projectile.Radius` | `+0x328` | `radius == 0.2 * size`, where `size` is a float the object repeats; **two different sizes** must agree |
| `Projectile.Damage` | `+0x510` | an `int` equal to a young 0x56 spawn's `dmg`, for two different damages |
| `Projectile.LocalSeedDerived` | `+0x55C` | 1 on the client's own predicted shot |
| `Projectile.HitsPlayer` | `+0x55E` | 1 on every wire-announced (enemy) shot |
| `Projectile.lockRotation` | `+0x55F` | — |
| `Projectile.CriticalHit` | `+0x560` | varies per shot (not an owner signal) |
| `Projectile.PlayerOwned` | `+0x561` | 1 on the client's own shot; `HitsPlayer XOR PlayerOwned` |
| `Projectile.IsAbility` | `+0x562` | — |

The walk discovers each of the three it uses on its own evidence — see
[`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md) — and re-checks
`HitsPlayer XOR PlayerOwned` on every read, so a stale pin publishes no owner bit and the
host keeps its conservative `HitsPlayer = true`. The record's `owner` word carries
`HitsPlayer`/`PlayerOwned` (plus `IsAbility`/`LocalSeedDerived`, unused), a
radius/damage-valid bit and a separate ownership-pair-valid bit, so a bad disc read cannot
disable the filter. A version-1 record, or a run where the pair was never adopted, publishes
every node — the negative control the offline suite pins (`SH_NOOWNER`).
The header's `version` stays 1: the field was reserved and read as 0 by earlier consumers. The
block is double-written under an odd/even `seq`. Velocity is `Δposition / Δtick`, and a delta
larger than 4 u in one tick (a teleport, an anchored re-parent, a recycled previous entry) is
reported as **unknown** rather than as 9000 u/s.

The header also carries the **zone generation** at `+104` (`zone`, mirrored in `drelayState` at
`projZone`, 308). It starts at 0, becomes 1 on the first layer the walk adopts, and rises when
the client replaces the `World` **or** replaces the layer object / child `List` the walk is
reading. That second form is what runs 6 and 10 showed: the same `World` pointer with a
different layer (672→347 and 767→371 nodes) and no `projmem world changed` line. The identity
is the layer's container/list objects, not the backing array: a `List` reallocates its array as
the zone fills up (run 10 grew 371→786 nodes) and that must not read as a zone change. A
consumer keying on `serial` pairs it with `zone`, so a key can never match a different zone's
bullet; nothing else needs resetting, because the sample set is rebuilt from the live record
every walk.

---

## 3. The live run

The run is a **capture**, not a dodge. One command:

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\agent\Start-LiveRun.ps1 -Tag projmem -Seconds 900
```

It writes `drelay-state.ini` (`projmem=1 projfind=1 projdump=1 spawnlog=1 hook=1
frameriva=0x6e91a1 discover=0`), launches the client, enters a world, injects the probe, and
waits for the integrator hook. Then, in game:

1. walk through a portal into a dungeon;
2. let enemies shoot at you — take real hits, do not kite out of range;
3. stand still in the open for 20-30 s while a shooter fires;
4. return to the Nexus or close the client, then press Enter in the console.

Nothing is typed into the game, no key is pressed (discovery is off), and `cmdSteer` is never
set — the probe only reads.

### 3.0 What the first live run found (2026-12-09 02:47, `projmem-20261209-024725`)

The run answered three things and falsified one:

1. **The layer is reachable exactly as designed.** `projfind FOUND layeroff=0x728 listoff=8
   mode=0 count=376` with the player at index 41 — the strict identity witness. The same
   container also held 75- and 252-node lists that contain the player: that is
   `GameObjectLayer` with its `_children`, `_staticList` and `_dynamicList`, which is the shape
   `PHASE2-SCOPE.md` describes. So `World+0x728` is the game-object layer and `+8` is its
   child list.
2. **`Player.Position` begins at `+0x148`, not `+0x14C`.** The player dump shows
   `+0x148 = 119.5`, `+0x14C = 132.5`, `+0x150 = 0.0` — a `Vector3` whose x/y are the wire's
   `player=(119.50,132.50)`. The probe read `+0x14C/+0x150` = `(132.5, 0.0)`, and its reported
   `playerdist=133.14` is exactly `√((132.5−119.5)² + (0−132.5)²)`. That four-byte error is why
   `votes=0`: every candidate position was `(y, 0)`, so no node was ever near a spawn.
   `posxoff` now defaults to `0x148`, and `PmCalibratePosOff` re-derives it from the `Move`
   sample on every discovery, so a build that moves the field is found instead of misread.
3. **A discovery pass can stall the client.** `maxus=6559286` — 6.5 s inside one logic tick —
   because the scan examined large arrays element by element. The pass now has a 50 ms budget that RESUMES at the offset it reached, a
   2048-element cap and an early reject for a list whose third element is not an object.
   (The first version aborted the pass instead of resuming, and the next live run gave up
   22 containers in -- see HANDOFF-20261209-PROJECTILE-MEMORY.md.)
4. **The layer is replaced on a zone change.** After the dungeon transition the walk stopped
   updating (`frames=1478`, then frozen, `costus` 7-39 µs: `PmLocate` rejecting every tick).
   The walk now counts consecutive locate failures and rediscovers after ~150 (~3 s).

The 1166 spawn lines and 700 wire frames in that run are a good corpus: the wire side of the
learning pass was healthy throughout, only the position offset was wrong.

### 3.0.1 The second and third runs (2026-12-09 03:00 and 03:09, `projmem2`, `projmem3`)

Run 2 (`projmem2`) proved the offset (`posxoff 0x148 agrees with wire=(...)`) and then died on
a 120 ms scan budget that aborted the pass instead of resuming it — since fixed (the scan
resumes at the offset it reached; a full pass is ~512 offsets).

Run 3 (`projmem3`) is the first run that published live bullets:

```
projfind FOUND layeroff=0x728 listoff=8 mode=0 count=375 playeridx=50 playerpos=1
projvote mt=0x7ff63c3ab1b0 node=0x155897baab0 pos=(117.52,114.40) spawn=(106.91,126.57) ...
projfind mt=0x7ff63c3ab1b0 LEARNED from 6/6 votes (of 1 tables)
projmem state=2 mt=0x7ff63c3ab1b0 count=13 nodes=380 ...      # 13 bullets this tick
```

Three things it established and one it broke:

1. **The layer and the filter are right in a real dungeon.** The layer was found by the
   identity witness at `+0x728` (375 nodes, player at index 50); the learned MethodTable came
   from six agreeing votes against the wire's own spawn positions; the bullet dumps show
   `+0x148/+0x14C` carrying the spawn's `(x,y)` and no other candidate offset.
2. **The walk is cheap live.** `costus` 74-601 µs for ~375 nodes (2-4 % of a 19 ms tick), with
   no faults.
3. **A zone change replaces the `World` object, not just the layer.** At t=44 s the client
   transitioned; the probe logged `projmem: the layer moved (zone change?); rediscovering` and
   then `projfind World=0x1558b0521e8 is not an object` for the next 150 s — while the client
   was in a live zone with 414 more spawns and a full health bar. The detour kept receiving a
   `World*`, but the probe had latched the *first* one (`if (!g_worldPtr) g_worldPtr = ...`),
   and that object is freed on the transition. Two internal counters stayed frozen at
   `frames=3649`, which is the signature: **the walk stops, the wire does not.**
4. **Velocity is unproven.** No `projmem bullets ... vel=(...)` line ever appeared. The old
   line was gated on `g_pmRecs[0]` having a non-zero velocity, so a first bullet with no
   previous frame (or a stale previous entry) suppressed it even when its neighbours were
   measured — the log cannot distinguish "no velocity" from "no line". The state line now
   carries `vel=N`, and the walk logs `projmem vel ok` or `projmem vel NONE ... (prevmiss /
   jumps / dtzero)` so the next run answers it in one line.

The fix for (3): the `World*` is refreshed on every integrator tick (debounced over two
ticks), and on a change the walk drops its previous-frame node set, re-reads the layer at the
same offset and keeps the learned MethodTable (per-process). `projmem world changed 0x.. ->
0x.. (state=2 layeroff=0x728 mt=0x..); re-reading the layer` is the new evidence line.

Offline this is pinned by two new scenarios in `Test-StateProbe.ps1`: the walk is driven from
a real detour on a host function with a `World*` argument (`SH_WORLDHOOK=1`, the game path and
not the frame-anchor fallback), and the detour is then handed a second World object
(`SH_WORLDSWAP=1`) — the zone change — after which the walk must re-arm and publish a
measured velocity from the new zone. `SH_FROZEN=1` is the negative control: bullets that
never move must log `vel=0` plus `projmem vel NONE`. 71 checks, 0 failed.

### 3.0.2 The fourth pair (2026-12-09 03:46 and 03:48, both `projmem4`)

**Run A (`…-034626`) is the acceptance pass.** In a real dungeon:

```
projfind mt=0x7ff63c3b0db0 LEARNED from 10/12 votes (of 2 tables)
projmem bullets n=10 first=(1221.131,603.817) vel=(0.00,0.00) … dt=0.0112
projmem vel ok n=6 at=(1195.63,597.20) vel=(-1.70,0.98) dt=0.0112
projmem state=2 mt=0x7ff63c3b0db0 count=49 vel=49 nodes=544 … costus=363
```

49 bullets, all with a measured velocity, and two `projmem world changed` transitions that the
walk survived (`frames=` kept rising). The magnitudes are the game's slow families; `max=` in
the `vel ok` line is the fastest of that walk.

**Run B (`…-034826`) exposed two defects.**

1. **It learned a static class.** `projfind mt=0x7ff63c3ab1b0 LEARNED from 5/6 votes (of 2
   tables)` — the same class run 3 learned. Its nodes never move, so every bullet carried
   `vel=0` and the walk finally said so: `projmem vel NONE: … (prevmiss=4 jumps=7 dtzero=0
   same=…)`. Run 3's votes had been cast 11-16 u from the spawn, which the old gate
   (`1.5 + 14·age`, 1.5 s) allowed. Fixed in §2.3: a young-announcement gate plus the
   per-table movement counter.
2. **Discovery cost 45 s and one 192 ms tick.** The scan sliced in 50 ms pieces, `maxus=192788`,
   for an offset every run had already found. Fixed in §2.2: the layer offsets are the
   default, verified by the player witness.

**The 04:13 run (projmem5-…-041322) added vote ordering.** The pin verified in the first
frame (`count=377 playeridx=49 (no scan)`) and the walk ran at 300-330 µs/tick for 14 782
frames, but the filter was static again and the votes came in one burst:

```
projvote … mt=0x7ff63c3ab1b0 … dist=0.44 … vote=1     (six votes in ~0.2 s, all static nodes)
projfind mt=0x7ff63c3ab1b0 LEARNED from 6/6 votes moved=0 after 1356 frames
projmem vel NONE: 181 frames of 19 bullets … (same=4072)
```

After that burst no class was voted for in the remaining 451 spawn announcements, which is why
votes are now held and matched either way round (see §2.3), and why `projmove` exists: it
would have said whether a moving class was in the list at all.

Also refuted: `+0x15C` is not a per-object serial — it is `1.0f` (`0x3f800000`) for every
bullet in both runs, so the `ids=` field is a dead end and identity needs another source.

### 3.0.3 The fifth run (2026-12-09 04:34, `projmem6`) — acceptance under the new rules

The pin armed in the first frame (`projmem pinned layer verified layeroff=0x728 listoff=8
mode=0 count=396 playeridx=50 (no scan)`). After 28 s of Nexus with no spawns the client
entered the dungeon, and the first spawn burst there (two `0x56` records, both `type=1824
amount=6`) produced twelve
votes in one walk, all for one table, at `dist=1.00`, `age=0.026`, `delay=0.000`:

```
projlearn first new node=0x2185213c6c8 pos=(186.51,2022.88) age=0.026 dist=1.00 tol=1.71 spawns=2
projvote mt=0x7ff63c3b0db0 … dist=1.00 … vote=12
projfind mt=0x7ff63c3b0db0 LEARNED from 12/12 votes moved=0 after 1378 frames (of 1 tables: …:12/0)
projmem bullets n=12 first=(186.417,2022.932) vel=(-4.35,2.51) mt=0x7ff63c3b0db0 dt=0.0218
projmem vel ok n=12 at=(187.38,2023.49) vel=(0.00,5.02) max=5.03 dt=0.0218
projmem state=2 mt=0x7ff63c3b0db0 count=49 vel=49 nodes=672 layeroff=0x728 listoff=8 frames=3028 … costus=1538
```

Four things this run establishes, and one defect it exposed:

1. **The learning rules work in a real dungeon.** `count=49 vel=49` (every published bullet
   carries a measured velocity), and the survey independently shows the learned table moving:
   `0x7ff63c3b0db0:37/43`, later `41/47` against `0/…` for the others.
2. **The vote fallback still decided too early.** `LEARNED … moved=0` came from the *same walk*
   the twelve votes were cast in, where no node had been read twice yet — the class moved on
   the next walk. That is §2.3's observation window: correct class by luck of the vote burst,
   and the same sequence with a static decoy would be runs 3/B/5 again.
3. **A zone change does not always replace `World`.** At t≈64 s the player was back in the
   Nexus (`(120.5,126.5)`), the layer dropped 672→347 nodes and `count` went to 0 — with **no
   `projmem world changed` line**: the integrator kept handing over the same
   `World=0x21850e631c0` and the list at `+0x728/+8` had simply become the Nexus list.
   `frames=` rose to ~13 000 over the remaining 127 s. So both forms are survivable: a
   replaced World logs the change, an in-place layer swap needs no action.
4. **Cost has a cold-start spike.** Each new layer costs one expensive walk: `maxus=149293`
   (149 ms) at the first transition and `200024` (200 ms) at the second. The steady state is
   unchanged — `costus` 1.5-2.1 ms for 660-735 nodes (one 6.8 ms outlier right after a load),
   so the first walk on a fresh list is the frame that can be dropped, not the walk itself.
5. **Identity teardown from the vote-time dumps.** The four `projdump` dumps (0x180 bytes
   each) show a unit 2-D direction at `+0xB8/+0xBC` (all four exactly 1.000), the same scalar
   at `+0xC0` and `+0xE0` (8.116, 9.163, 10.210, 11.257), and a small int at `+0xD0`
   (1866, 1867, 1868, 1869 — monotonic within the burst). `+0x15C` is **not** identity: it is
   `0x3f3f7a32` on all four bullets here (it was `1.0f` in the 03:4x runs), so it is
   per-zone, not per-node. The probe now dumps the first published bullet of the zone again
   twenty walks later (`objdump bullet-later`): that pair is the measurement that separates
   "fixed per node" from "changes with the position".

### 3.0.4 The sixth run (2026-12-09 05:06, `projmem7`) — one vote learned a character class

Run 7 was the identity run. It lasted 172 s, decoded **880 spawn announcements**, changed zone
once, and published up to **178 "bullets"** — of which only **26 ever carried a velocity**,
because the class it learned is not projectiles:

```
projvote mt=0x7ff63c3ab1b0 … dist=1.87 vote=1        (the static spawn-anchor class)
projvote mt=0x7ff63c3ab1b0 … dist=1.60 vote=2
projvote mt=0x7ff63c3b8100 … dist=2.38 vote=3        (one vote on a class with ~50 nodes)
projfind mt=0x7ff63c3b8100 LEARNED from 1/3 votes moved=12 after 289 frames watched=2.48s
projmem state=2 mt=0x7ff63c3b8100 count=45 … (max count 178, max vel 26)
```

Three facts make 0x7ff63c3b8100 a character class, not a projectile one:

1. In **run 6's first 28 s**, with `projectiles frames=0` — no 0x56 packet at all — that table
   already had 45-56 nodes and 13-24 of them moving in the survey. Nothing spawned, yet they
   moved: they are actors.
2. Its published set grew to **178** and the vehicles were mostly stationary (`vel` counted at
   most 26 of them); a projectile barrage would carry a velocity for nearly every node whose
   previous frame exists.
3. The **real** projectile class from run 6, `0x7ff63c3b0db0`, was in the same layer later in
   the run and moving (`0x7ff63c3b0db0:17/32`, `27/32`, `29/37`), but it never collected a
   vote, and once a MethodTable is learned the learning pass stops.

So the movement rule's one-vote bar was too low, and the vote gate — not the movement rule — is
where the next diagnosis belongs. The run predates the `projgate` line; one of the two lessons
is that a single coincidental vote must not define the filter (now three votes), the other is
that the coverage counter would have said, in one line, that the gate never fired for the
class that was actually moving.

Also from this run:

- **The zone change was a replaced `World`** (`projmem world changed 0x1f891c42040 ->
  0x1f8928158d8`), the form run 3 could not survive; the walk re-read the layer and kept
  walking (`frames=` rose to 9 000+). Cost stayed at 122-1 547 µs with one 44.5 ms cold walk.
- **`+0x15C` is refuted again**: `ids=0x3f800000` on every published bullet (it was `1.0f` in
  the 03:4x runs and `0x3f3f7a32` in run 6) — per-zone, never per-node.
- **The identity pair now works.** `objdump bullet-first`/`bullet-later` dumped the same node
  20 walks apart, and across that gap only the position (`+0x148/+0x14C`) and two floats
  (`+0x124/+0x128`) changed; everything else was constant, including `+0xB8/+0xBC` (the unit
  direction) and `+0xD0`. Comparing the two vote-time dumps of the *same static class* at the
  same tick, `+0xD0` differs per node (515 vs 520; the character-class node 524) — so `+0xD0`
  is **unique per node and stable over time**, the best identity candidate so far. The
  `bullet-peer` dump added after this run is what proves uniqueness within the learned class at
  one tick; the 20-walk gap alone cannot.

### 3.0.5 The seventh run (2026-12-09 05:27, `projmem8`) — three votes, another wrong class

Run 8 is the run the three-vote rule was for: 123 s, the client already mid-fight when the probe
attached (8 spawns decoded in the first second), and **29 votes across four tables** in the
first second. It still learned the wrong class:

```
projgate new=389 near=15 spawns=2 votes=13 min=0.46
projvote mt=0x7ff63c3ab1b0 … vote=1 .. 22      (the static spawn-anchor class, moved=0)
projvote mt=0x7ff63c3b7df0 … vote=5,7          (3 votes)
projvote mt=0x7ff63c3b0bc0 … vote=6            (3 votes)
projvote mt=0x7ff63c3b8100 … vote=…            (1 vote)
projfind mt=0x7ff63c3b7df0 LEARNED from 3/29 votes moved=92 after 27 frames watched=0.34s
projmem state=2 … count ~20 (max 26) vel ~4 (max 11)
projmem vel NONE: 181 frames of 10 bullets with no velocity (prevmiss=19 jumps=16 dtzero=26 same=107145)
```

Three things now point at the *gate*, not at the vote count:

1. **The gate is reachable.** `near=15` of 389 new nodes in the first window — the announcement
   positions are populated; the ballots simply go to the classes standing there (22 to the
   static anchor class), while the class that moves most (`0x7ff63c3b0db0`, the run-6
   projectile class) appears in the survey later at `27-32/34-38` and never votes.
2. **The learned class is mostly static.** `same=107145` and the identity dump below: the
   class's first published node did not change one byte over 20 walks.
3. **The three-vote rule cannot separate "a class with some moving members" from
   "projectiles".** `moved=92` was enough to win; `same` was not consulted.

The instrumentation this run adds is the answer to (1): `projnear` prints, for the first twelve
announcement windows, every new node within 15 u with its class, distance and unit direction.
The next run's job is to read it, not to guess.

**Identity from this run is settled.** The three dumps of the learned class give a clean
triple: `bullet-first` vs `bullet-later` (same node, 20 walks) — **zero bytes changed**;
`bullet-first` vs `bullet-peer` (same class, same tick) — differences only in pointers,
`+0x0CC`, `+0xD0` (347 vs 349), `+0x0F0/+0x0F4`, `+0x124/+0x128` and the position. So `+0xD0`
is **unique per node and stable over time** (run 7: 515/520/524; run 6: 1866-1869 monotonic),
and it is the identity key. `+0x124/+0x128` are per-node values that change with the position;
`+0x0CC` differs inside one class (2 vs 3) and is not an id. `ids=0x3f800000` again — `+0x15C`
is dead.

### 3.0.6 The eighth run (2026-12-09 05:42, `projmem9`) — the acceptance pass under three votes

Run 9 is the run the three-vote rule and `projnear` were for. It spent its first zone in a
place where the announcements do not sit on the bullet nodes, **refused to learn**, and then
learned the right class the moment the announcement geometry was right:

```
projgate new=13 near=0 spawns=654 votes=1 min=3.75
projnear spawn=(117.78,124.46) ang=4.158 n=1 | 0x7ff63c3b8100@3.75 dir=(0.00,1.00)
projnear spawn=(119.68,126.37) ang=4.162 n=1 | 0x7ff63c3ab1b0@14.97 dir=(0.00,1.00)   (and 10-15 u in 10 more windows)
projvote mt=0x7ff63c3b8100 … dist=3.75 delay=0.178 vote=1        (stray, one of two)
projvote mt=0x7ff63c3b7df0 … dist=4.24 delay=0.022 vote=2        (stray)
      … 28 s later, after the world changed …
projvote mt=0x7ff63c3b0db0 … dist=0.00 age=0.028 vote=3 .. 6     (all four at dist=0.00)
projfind mt=0x7ff63c3b0db0 LEARNED from 4/6 votes moved=4 after 2442 frames watched=0.02s
projmem state=2 mt=0x7ff63c3b0db0 count=7 vel=7  nodes=771 costus=705
projmem state=2 … count=21 vel=21 nodes=662 … count=23 vel=23 … count=15 vel=15 … count=22 vel=22
```

Three conclusions:

1. **The three-vote bar is the safety net.** The first zone produced two votes on two classes
   (3.75 u and 4.24 u from the nearest announcement, both matched late by the pending pass);
   neither could reach three, so the walk kept watching instead of poisoning the filter. Runs
   7 and 8 are what happens when stray votes *do* reach the bar in a crowded muzzle.
2. **`projnear` says which zone is which.** In the refused zone every announcement was
   3.75-15 u from any new node (the static class `0x3ab1b0` at 10-15 u, `dir=(0,1)`); in the
   learned zone the announcements sat exactly on the new nodes (`dist=0.00`). That is the
   difference between runs 8 and 9 in one line.
3. **The published data are right.** `count == vel` in every snapshot afterwards (7/7, 21/21,
   23/23, 15/15, 22/22), `costus` 0.7-2.3 ms, `maxus=69047` (one 69 ms cold walk), no faults.

**Identity, and its one caveat.** The two bullets dumped in the first zone carry `+0xD0` =
1457 and 1458; in the *second* zone (after `world changed`) the first two bullets carry 1457
and 1458 again. So the serial is **unique across the nodes of a class at one tick and stable
for a node's life, but it is zone-scoped**: re-entering a zone re-creates objects with the same
serial values. The record now publishes it (`flags`), and the consumer must reset its id map
when the World/layer changes — which is exactly when it already drops the previous node set.
`+0x15C` changed from `0x3f67d101` to `0x3f800000` between the two zones: still not an id.

### 3.1 Reading the log

The evidence directory is printed; the log is `<evidence>\state.log`. In order of what a run
proves:

| line | meaning |
|---|---|
| `projmem: pinned layeroff=0x728 listoff=8 … (verifying)` then `projmem pinned layer verified … (no scan)` | the configured layout resolved and its player witness held: armed in one frame |
| `projfind start world=... player=... playermt=... objpos=(..) wire=(..) wirefresh=... posxoff=0x...` | the World and Player were resolved; `objpos` is the object's own read, `wire` the client's `Move` sample, and `wirefresh=1` means it is recent enough to be the witness |
| `projfind posxoff CALIBRATED 0x...` | the position field did not agree with the configured offset and was re-derived; `... agrees` means the default was right |
| `projfind cand ...` | one candidate child collection each: `layeroff`, `listoff`, `mode`, `count`, `playeridx`, `posmatch` |
| `projfind FOUND layeroff=... listoff=... mode=... count=...` | the layer was found by the **fallback scan**; `count` is the number of nodes (a real zone is 200-500) |
| `projfind none: ... budget=...` + `objdump world` | nothing matched — the dump says which hop failed |
| `projlearn first new node=… age=… dist=… tol=… spawns=…` | the first candidate the learning pass ever saw. `age` must be well under 0.35 s; a large `age` means the announcement was stale before the node was first seen |
| `projvote ...` / `projfind mt=... LEARNED from V/T votes moved=M after F frames watched=Ss (of K tables: …)` | the Projectile MethodTable. The movement rule needs the winner's **V ≥ 3** and `M >= 3`; `moved=0` means the vote fallback decided, and `watched=S` must be ≥ 0.75 s there (a smaller value would mean it decided before it could have seen movement). `delay=` is how old the node was when it voted (a client that predicts creates it first) |
| `projgate new=N near=M spawns=S votes=V min=D` | while learning, once per survey: new nodes, how many fell inside a young announcement's tolerance, announcements seen, votes cast, smallest new-node-to-spawn distance. `spawns=0` = nothing to correlate; `near=0` with large `min` = the gate never reaches (or the nodes are not where the announcement says); `votes=near` = the pending pass is not converting them |
| `projnear spawn=(x,y) ang=A n=K \| 0xMT@D dir=(x,y) …` | while learning, the first twelve announcement windows: every new node within 15 u of a young announcement, with its class, distance and unit direction. This is the line that says whether the live bullets are at the muzzle (the gate's tolerance is wrong) or in another child list (`listoff=392`) |
| `projmove moved/seen <mt>:<moved>/<seen> … (learned=0x…)` | once every 2 s: the three MethodTables with the most moving nodes **plus the learned one**. A class whose `moved` is 0 over many seconds does not move in this list; a learned entry going to `0/N` means the bullets left the list (or the zone changed) |
| `objdump bullet-first` / `objdump bullet-later` | with `projdump=1`: the first published bullet of a zone and the same node twenty walks later — the pair that separates "changes with the position" from "constant" (`+0xD0`, `+0xB8/+0xBC` candidate fields) |
| `objdump bullet-peer` | a second node of the learned class — with `bullet-first`, the same-tick pair that proves a candidate is unique per node, not per class |
| `projmem bullets n=... first=(..) vel=(..) mt=0x.. dt=.. ser=0x..` | the first published bullet(s). Its `vel` may legitimately be `(0,0)` on the first observed frame; `dt` is the walk's tick interval (~0.011 s live). `ser` is the `+0xD0` node serial, published in the record's `flags` for the consumer |
| `projmem vel ok n=... at=(..) vel=(..) max=.. dt=..` | the first **measured** velocity: `n` bullets had one that walk, `max` is the fastest (5-15 u/s for most families) |
| `projmem vel NONE: ... (prevmiss= jumps= dtzero= same=)` | after ~2 s of bullets with no velocity: which gate rejected them — no previous-frame entry, a previous entry more than 4 u away, an unusable `dt`, or a position that did not change at all (`same=`, the signature of a static class) |
| `projmem world changed 0x.. -> 0x.. (state=2 layeroff=0x728 mt=0x..)` | a zone change: the World object was replaced and the walk re-read the layer in the new one |
| `projmem state=2 mt=... count=... vel=... nodes=... costus=...` | every snapshot: armed, bullets published, of which how many carry a measured velocity, node count, walk cost |
| `projmem: the layer moved (zone change?); rediscovering` | the redetection fired (the layer no longer resolves after ~150 failed walks); the pin is dropped so the scan can run |

**Success** = `state=2`, `count` rising with visible bullets, `nodes` in the hundreds, and
`costus` around 1.5-2 ms for a 400-700 node zone (live; the offline graph is tens of µs).
`count` must also be *plausible*: a few dozen live bullets is a barrage, 178 of them with only
26 velocities is a character class (run 7). **Success across a zone change** = either a
`projmem world changed` line followed by `frames=` still rising, or — the run-6 form — the same
`World`, a changed `nodes=` and `frames=` still rising (run 3's `frames=3649` frozen for 150 s
is what "the walk died at the transition" looks like). **Failure modes and their signatures:**

- `projfind none` with `containers` small → the layer is not a direct field inside
  `World[0..0x1000]`; raise the bound or look at the `objdump world` for a nested scene.
- `projfind none` with `containers` in the tens → the layer was scanned but no candidate had a
  witness: either `World.Player` is wrong (then no `playeridx`, and the position witness also
  failed, so the position field may be wrong for nodes) or the list layout is not the CoreCLR one (the
  `projfind cand` lines will show `count`/`element` nonsense).
- `state=2` but `count=0` forever with `nodes>0` and no `projvote` → the layer is the wrong
  list, or spawns are not reaching the ring (`spawns=` in the snapshot); `projlearn first new
  node … age=` says whether the announcement was fresh when the node was first seen.
- `count` in the hundreds (`> 100`) with most records at `vel=0` and a survey `seen` far above
  the projectile population → the learned class is **characters**, not bullets (run 7: count
  reached 178, vel at most 26). The learning pass cannot recover inside a zone because it stops
  once a MethodTable is learned, so re-inject for the next run; the guard is the three-vote bar.
- `count` in the tens but `same=` enormous (run 8: `same=107145`) and the identity dump showing
  no change over 20 walks → the learned class is mostly **static props/anchors with a few moving
  nodes**. Same recovery: re-inject. `projnear` is the line that would have shown a better
  candidate.
- `projgate near=0` with `spawns>0` and a large `min` → new nodes never appear where the
  announcements say they do. Two levers: the announcement's `pos` may be the shooter's position
  rather than the projectile's (widen the gate or use the angle), or the live bullets are in a
  different child list — try `listoff=392` (`_dynamicList`) or `listoff=384`.
- `LEARNED … moved=0` with `watched=<0.75s` → the fallback decided before it could have seen
  movement; that is the run-6 defect, and it should no longer be possible.
- `LEARNED … moved=0` with `watched≥0.75s`, or `count>0` with `vel NONE … (same=…)` → the
  filter is a **static** class: the layer/list holds spawn anchors rather than live nodes.
  Next lever: `listoff=392` (`_dynamicList`) or `listoff=384`.
- `projwalk fault` → a node pointer went bad between the array read and the field read; counted,
  not fatal.

### 3.2 Pinning what was found

The layer offsets are **already pinned by default** (`layeroff=0x728`, `listoff=8`,
`listmode=0`) and verified on the first walk against the player-in-the-list witness, so a run
does not scan at all while the layout holds. Set `layeroff=0` to force scan-first (a new
build), or point the values elsewhere to try a different list:

```ini
projmem=1
layeroff=0x728       ; 0 = scan
listoff=8            ; 392 = GameObjectLayer._dynamicList
listmode=0
projmt=0x<...>       ; optional; the MethodTable address is per-process due to ASLR
```

A wrong pin is not silent: it fails the witness and falls back to the scan, which prints its
own `FOUND`. `projmt` is only useful within one process; the layer offsets are build-stable.

---

## 4. Next, after the live run

1. **The decision path now consumes the live bullets.** `ProjMemThreats` (`hook/tools/
   DodgeHost`) fills each threat's samples from the observed position and measured velocity,
   re-anchored every walk — the old adapter's anchor rule, without the `ProjDesc` model. The
   wire ring is the fallback until the walk is armed (`--source auto|ring|mem`). A record whose
   velocity is not yet measured is published as a stationary hazard at its observed position
   (never as a guessed direction). Threats are keyed `(zone, serial)`. See
   [`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md).
2. **Watch the zones where the walk refuses to learn.** Run 9 shows the healthy outcome
   (announcements 3.75-15 u from every new node, no filter, then a good zone and 6 votes at
   `dist=0.00`), while runs 7/8 show the unhealthy one (stray votes reaching the bar in a
   crowded muzzle). If a refused zone is where the fight is happening, the lever is the vote
   geometry: distance **and** direction, or `listoff=392`. `projnear` is the input.
3. **Removal stops being a timer**: a bullet whose `(zone, serial)` is no longer in the live
   set is gone, which retires the ghost class (`HANDOFF §4.4` hypothesis 1) outright.
4. **Families**: with live positions, a curved or homing bullet is *observed* to curve; the
   velocity estimate lags by one tick but the position never lags. `ProjDesc` (for a
   curvature prediction) becomes an accuracy improvement, not a correctness requirement.
5. **Ownership — done in the 2026-12-10 field-read build.** The live record carries the
   node's `HitsPlayer`/`PlayerOwned` booleans at the MEASURED offsets (`+0x55E`/`+0x561`,
   three bytes apart, not adjacent), discovered by contrast against the wire (an announced
   shot reads `(1,0)`, a client-predicted own shot `(0,1)`); the host drops `!HitsPlayer`
   and keeps the conservative reading when the pair is unknown. The whole-class
   `bullet-wire`/`bullet-nowire` dumps remain the fallback input for a client update.
6. **The cold-start walk.** A new layer costs one 44-200 ms walk (run 6: `maxus=200024`; run 7:
   44.5 ms; run 9: 69 ms; run 10: 48-63 ms). Spreading the first walk over a few ticks would
   remove the only frame the reader can visibly drop.
