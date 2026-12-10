# HANDOFF 2026-12-09 — reading enemy projectiles from memory

> **The decision path has moved on.** [`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md)
> records run 10 (`projmem10`, the reader's acceptance pass), the zone generation the walk now
> publishes, and `DodgeHost`'s live consumer (`ProjMemThreats`, `--source auto|ring|mem`). §3 and
> §5.1 below are superseded by that page; everything about the *reader* stands as written.

**Branch:** `feat/autododge`. **Last commits:** `8326bf8` (the reader), `7fda7b0`
(position offset + scan hardening), `de18f83` (resumable scan), `a4ba9cf` (follow a
replaced World), `0c9d894`/`c39f3ee` (learn the moving class, vote ordering + survey), and the
three-probe-fixes that follow this page (fallback window, three-vote rule + `projgate`,
`projnear`).

**Where this stands:** the reader **works live**, and run `projmem9` (05:42) is the acceptance
pass under the three-vote rule. In its first zone the announcements sat 3.75-15 u from every new
node, the walk **refused to learn** from the two stray votes (`projnear` shows the static class
at 10-15 u), then the zone change put the announcements exactly on the bullet nodes (six votes
at `dist=0.00`) and it learned `0x7ff63c3b0db0` — the run-6 projectile class — and published
`count=21 vel=21`, `23/23`, `15/15`, `22/22`. Runs `projmem6` (first acceptance) and
`projmem7`/`projmem8` (two wrong learns, now explained by crowded muzzles) remain the
counter-examples. The record now carries the node's **zone-scoped serial** (`+0xD0`, published
in `flags`; run 9 shows it repeats across a zone transition, so the consumer resets its map
when the World/layer changes). The decision path in `DodgeHost` consumes it as `ProjMemThreats`
([`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md)); the wire
`ThreatBook` remains the fallback while the walk learns. Offline: 71 checks, 0 failed.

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
| **Three votes can still pick a class that is not projectiles** | live run 8: 29 votes, the gate reachable (`near=15`), 22 ballots on the static anchor class, and the movement rule learned a mostly static class (`same=107145`, zero change over 20 walks) while the class that moved most never voted |
| The announcement windows can be read, not guessed | offline: `projnear spawn=(117.85,116.11) ang=0.984 n=2 \| …`; run 9 used it to explain a refused zone (3.75-15 u) and a learned one (`dist=0.00`) |
| **The filter is right when the zone is right** | live run 9: two stray votes refused, six votes at `dist=0.00` after the zone change, `count==vel` (21/21, 23/23, 22/22) for the rest of the run |
| `+0xD0` is the per-node identity, published in the record | live runs 6/7/8: unique within a class at one tick (1866-1869; 515/520/524; 347/349) and stable over 20 walks; run 9: 1457/1458 stable for a moving bullet, and **repeated across a zone transition** (zone-scoped, reset the consumer map on a World/layer change) |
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

## 2.4 The 05:27 run (`projmem8-20261209-052752`) — three votes, another wrong class

Run 8 is exactly the run the three-vote rule was for: 123 s, the client already mid-fight when
the probe attached (8 spawns decoded in the first second), and **29 votes across four tables in
the first second**. It still learned the wrong class:

```
projgate new=389 near=15 spawns=2 votes=13 min=0.46
projvote mt=0x7ff63c3ab1b0 … vote=1 .. 22        (static spawn-anchor class, moved=0)
projvote mt=0x7ff63c3b7df0 … 3 votes             (learned)
projvote mt=0x7ff63c3b0bc0 … 3 votes
projfind mt=0x7ff63c3b7df0 LEARNED from 3/29 votes moved=92 after 27 frames watched=0.34s
projmem state=2 … count ~20 (max 26) vel ~4 (max 11)
projmem vel NONE: 181 frames of 10 bullets … (prevmiss=19 jumps=16 dtzero=26 same=107145)
```

The gate is **reachable** (`near=15` of 389 new nodes in the first window) and 22 ballots went
to the static anchor class standing at the announcements. The class that moves most
(`0x7ff63c3b0db0`, run 6's projectile class) appears in the survey at `27-32/34-38` and got no
vote. `moved=92` was enough for the movement rule to win on 3 votes; `same=107145` says most of
its nodes never moved at all.

So this run's deliverable is **data, not another rule**: `projnear` prints, for the first
twelve announcement windows, every new node within 15 u with its class, distance and unit
direction. Read that line before changing the matcher again.

Identity is settled by the same run's dumps: `bullet-first` vs `bullet-later` (the learned
node, 20 walks) changed **zero bytes**; `bullet-first` vs `bullet-peer` (same class, same tick)
differed in pointers, `+0x0CC`, `+0xD0` (347 vs 349), `+0x0F0/+0x0F4`, `+0x124/+0x128` and the
position. `+0xD0` is therefore unique per node and stable over time — the identity key (run 7:
515/520/524, run 6: 1866-1869 monotonic). `ids=0x3f800000` again: `+0x15C` is dead.

## 2.5 The 05:42 run (`projmem9-20261209-054231`) — acceptance under three votes

The run the three-vote rule and `projnear` were for:

```
projgate new=13 near=0 spawns=654 votes=1 min=3.75
projnear spawn=(117.78,124.46) ang=4.158 n=1 | 0x7ff63c3b8100@3.75 dir=(0.00,1.00)
projnear spawn=(119.68,126.37) ang=4.162 n=1 | 0x7ff63c3ab1b0@14.97 dir=(0.00,1.00)   (10-15 u in 10 more)
projvote mt=0x7ff63c3b8100 … dist=3.75 delay=0.178 vote=1     (stray)
projvote mt=0x7ff63c3b7df0 … dist=4.24 delay=0.022 vote=2     (stray)
      … world changed …
projvote mt=0x7ff63c3b0db0 … dist=0.00 age=0.028 vote=3 .. 6  (four at dist=0.00)
projfind mt=0x7ff63c3b0db0 LEARNED from 4/6 votes moved=4 after 2442 frames
projmem state=2 mt=0x7ff63c3b0db0 count=7 vel=7 … then count=21 vel=21, 23/23, 15/15, 22/22
```

1. **The three-vote bar is the safety net.** Two stray votes (3.75 and 4.24 u, both matched
   late by the pending pass) could not reach three, so the walk kept watching instead of
   poisoning the filter. Runs 7/8 are the same situation with stray votes reaching the bar.
2. **`projnear` distinguishes the zones in one line**: in the refused zone every announcement
   was 3.75-15 u from any new node; in the learned zone they sat on the nodes (`dist=0.00`).
3. **The published data are right**: `count == vel` in every later snapshot, `costus` 0.7-2.3 ms,
   one 69 ms cold walk, no faults.

**Identity caveat.** The first zone's two bullets carry `+0xD0` = 1457/1458; after `world
changed`, the next zone's first two bullets carry 1457/1458 again. The serial is unique at one
tick and stable over a node's life, but **zone-scoped** — reset the consumer's map on a
World/layer change (which is when the walk already drops its node set). It is published in the
record's `flags` word now. `+0x15C` moved from `0x3f67d101` to `0x3f800000` between the zones.

### 2.6 The 17:47 run (`dodge-20261209-174756`) — the own-shot filter discarded everything

The first dodge run with the own-shot filter armed. The probe learned
`mt=0x7ff797f50db0` from a 17-vote burst at `dist=0.00`, resolved its "owner" pair on five
samples and immediately stopped publishing anything:

```
projmem state=2 mt=0x7ff797f50db0 count=0 vel=0 nodes=530 … own=1020 …
projmem state=2 mt=0x7ff797f50db0 count=0 vel=0 nodes=541 … own=3130 …
… own climbs ~2 000-4 000 per second for the rest of the run
projmem owner filter: hits=0x548 owned=0x54a from 5 samples (mt base=0x5a8)
```

`dodge.log` is the other half: 3 593 decision frames, **zero `Move`**, `threats=0` on every frame,
the memory source throughout — "it discards all threats now". The operator's verdict.

The bug is the offset assumption, not the node layout. `BaseSize - 96 = 0x548` falls in
the middle of the class's scalar fields (the decompiled `Projectile` puts the four booleans
next to `CriticalHit`/`Desc`, not in a 96-byte tail), and those bytes read `0` on every
bullet — as do `0x54a` and the third candidate. Zero-zero satisfies the only test the
filter made ("the two booleans are never both true"), so the candidate won on the first
five samples and `!HitsPlayer` then discarded every projectile. Offline this was
invisible: the fake host wrote the booleans at **both** `BaseSize - 96` and
`BaseSize - 104`, so the test could never tell which offset was real.

**Resolution of the 2026-12-10 merge: the own-shot filter was reverted.** The discovery
redesign (scan `BaseSize - 0x300 … BaseSize - 4` for both shot kinds, publish unfiltered
while undecided) was written and never proved live, so it did not go into the merged build:
the walk publishes every record of the learned class, exactly as
[`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md) §2.2 says,
and the local player's own projectiles are still treated as threats. The redesign is kept
on `backup/wip-projfilter-20261210` (and this handoff's Git history) for the day the
`0x180`-byte node dump names the real offset. What the test suite kept from it is the
negative-control fake: an object with no boolean run must still publish its bullets
(`SH_NOOWNER=1`), which is the guard against another withhold-everything regression.

Consequence for the next live run: every live bullet is published and every one is
`HitsPlayer = true`, so an own shot can be dodged. That over-approximation is the safe
direction and is stated in `ProjMemThreats.cs`; it is remote's open work item #4.

### 2.7 The 2026-12-10 field read — measured offsets, each discovered on its own evidence

> **Superseded within the day.** This section first described an "anchored discovery" that
> assumed the 5.8.2 declaration order (four CONSECUTIVE booleans, `Damage` 40 bytes before
> them, `Desc` 8 before). Two live runs at 02:55 and 02:59 published thousands of bullets
> with `rad=0 dmg=0 ownknown=0` and zero adoption lines: the live NativeAOT layout does not
> reproduce that order. The current design reads the fields where they live — see
> [`HANDOFF-20261210-PROJDESC.md`](HANDOFF-20261210-PROJDESC.md) §2 for the measured table.

| field | node offset | discovered by |
|---|---|---|
| `Projectile.Radius` | `+0x328` | `radius == 0.2 * size`, `size` repeated by the object, two different sizes |
| `Projectile.Damage` | `+0x510` | equal to a young 0x56 spawn's `dmg`, two different damages |
| `Projectile.HitsPlayer` | `+0x55E` | `1` for every wire-announced bullet |
| `Projectile.PlayerOwned` | `+0x561` | `(0,1)` for a NEW bullet no announcement explains |

No sample is ever dropped while a field is undecided: the record's `owner` word is 0 and the
host keeps its conservative `HitsPlayer = true`.

The record is block **version 2** (48 bytes, `ProbeMemory.cs` refuses an unknown version):
`x,y,vx,vy,radius,speed,lifetime,damage,mt,serial,owner,size`. `owner` bit0 HitsPlayer, bit1
PlayerOwned, bit2 IsAbility, bit3 LocalSeedDerived (not read), bit4 radius/damage valid,
**bit5 ownership pair valid**. `ProjMemThreats` drops a record when `OwnerKnown &&
!HitsPlayer` — the client's own `Hit()` dispatch, the same exclusion the old JIT sampler's
`CannotHitPlayer` applied. Bit5 is independent of bit4 on purpose: a disc that could not be
read must not disable the own-shot filter.

The full node dump also grew from `0x180` to the learned class size rounded to 32 bytes
(`bytes=1472`, `0x5c0` live). `projdump=1` emits `bullet-wire` (first new node a young
announcement explains) and `bullet-nowire` (first new node none explains) per zone, so a
run where a field is *not* adopted still yields the labelled bytes for the next diff.

Offline evidence (2026-12-10, field read): `Test-StateProbe.ps1` 83 checks, 0 failed —
including the fabricated class at the MEASURED offsets (`BaseSize 0x5c0`), the repeated-0.5
trap that only the two-size rule rejects, the never-announced own shot, and the fail-open
controls (`SH_NOOWNER`, `SH_NOFIELDS`, a wrong `projhits` pin). `Test-DodgeHost.ps1` 45
in-process + 39 script checks, all pass — including a version-2 memory block naming one enemy
and one own record, where only the enemy becomes a threat, and a version-1 block that must
stay hostile because ownership is unknown.

**Live acceptance, in order:**

```
projfield radius=+0x328 (0.180 = 0.2 * size 0.900, N sizes)      # the disc
projfield damage=+0x510 (wire damage 72, N distinct)             # the rolled damage
projfield owner hits=+0x55e owned=+0x561 (N announced, M own)    # the ownership pair
projmem state=2 … count=N vel=M … rad=R dmg=D owner=K ownknown=K
dodge source mem=… ring=0 …
```

If a `projfield` line never appears, that field's own evidence did not confirm: the
`bullet-wire` vs `bullet-nowire` full-node dumps are the input for the next offset, the
offsets can be pinned (`projradius`/`projdmg`/`projhits`/`projown`), and the host is still
publishing every record (safe). If `owner=0` with `ownknown=N>0`, no player-owned shot was
in flight, or the player did not fire during the run.

## 3. The next run (the memory sensor steering the dodge)

The host now consumes `drelayProjMem` (`--source auto`), so this is a dodge run, not a capture:

```powershell
cd C:\Users\isvac\drelaysuite\src
.\hook\tools\native\StateProbe\build.ps1
.\hook\tools\native\StateProbe\Test-StateProbe.ps1 -NoBuild   # expect PASS 0 failed (83)
.\hook\tools\DodgeHost\Test-DodgeHost.ps1                    # expect 45/45 + all script checks
.\hook\tools\agent\Start-DodgeRun.ps1 -Seconds 900 -Tag projfilter -ProjDump
```

`-ProjDump` adds `projdump=1` to the probe's ini, which is what writes the full-class
`bullet-wire`/`bullet-nowire` pair. Without it the run still discovers (and steers on) the
ownership pair; it just has no bytes to diff if a `projfield` line does not appear.

Walk into a dungeon with shooters before pressing Enter. `Start-DodgeRun.ps1` writes
`projmem=1`, `projfind=1`, `hitlog=1` and waits for the pinned layer to verify. The host's
console summary says `src=ring` while the walk is still learning the projectile class and
`src=mem` once it is steering on memory; `dodge.log`'s `threat` lines carry
`src=mem ser=0x... vel=(...)`. `--source mem` refuses to use the wire fallback, and
`--source ring` reproduces the previous build.

What to check afterwards, in order: did the probe learn (`projfind mt=... LEARNED`,
`projmem state=2 count==vel`), did the host switch (`src=mem` in dodge.log), and what
`projnear` says about a zone where it refused. If a fighting zone refuses to learn and
`projnear` shows no moving class near the announcements, repeat with `-ListOff 392`
(`_dynamicList`) on `Start-DodgeRun.ps1`.

**Success, in order:**

```
projmem pinned layer verified layeroff=0x728 listoff=8 mode=0 count=2xx playeridx=.. (no scan)
projmove moved/seen 0x...:N/M ...             # some class must move: N > 0
projgate new=N near=M spawns=S votes=V min=D  # M > 0 and V > 0: the gate is reachable
projnear spawn=(x,y) ang=A n=K | 0xMT@D dir=(x,y) …   # who is around the announcement
projfind mt=0x... LEARNED from 3+/T votes moved=N watched=...  # V >= 3, moved >= 3
projmem bullets n=N … ser=0x...               # the zone-scoped node serial
projmem vel ok n=... at=(...) vel=(...) max=... dt=0.0...
projmem state=2 mt=0x... count=N vel=M nodes=... costus=...    # M == N for live bullets
objdump bullet-first node=0x... bytes=384 posxoff=0x148
objdump bullet-peer  node=0x... bytes=384 posxoff=0x148       # a second node, same class
objdump bullet-later node=0x... bytes=384 posxoff=0x148       # the first node, 20 walks on
```

`projnear` is the input that ends the guessing: if the moving class sits 3-10 u from the
announcement while the static anchor class sits on it, the matcher needs the distance/direction
of the moving one; if the moving class is absent from the window, the live bullets are in
another child list. `count`/`vel` must be close (a class whose published nodes mostly have
`vel=0` is characters or props — runs 7 and 8), and a zone change must leave `frames=` rising.

**Failure branches:**

1. `projnear` shows a moving class at a few units **and** it never votes → the pending pass
   is dropping it (age/`delay` in `projvote`), not the distance gate; widen the pending hold or
   the age window.
2. `projnear` shows **no** moving class near any announcement → the live bullets are not in
   `_children`: repeat with `listoff=392` (`_dynamicList`), then `listoff=384`.
3. `projgate near=0` with `spawns>0` and a large `min` → same conclusion as (2), and the run
   will not learn anything (safe but blind).
4. `projgate votes>0` but the learned class is mostly static (`vel NONE … same=NNN`, an
   identity dump with no change) → the votes are on the static anchor class; `projmove` names
   the class that actually moves and `projnear` says where it sits.
5. `pinned layer … did not verify` then a long scan → the layout moved (a different build):
   let the scan find it and pin what it prints.
6. `vel NONE … (prevmiss=NNN)` → node pointers are re-created each frame; identity has to
   come from a field (`+0xD0`), not the pointer.
7. `bullet-later` unreadable or a different node's layout → the node was recycled within the
   20 walks; a bullet's life is ~1 s, so the later dump should be *within its life* or on a
   long-lived class — that is a probe change, not a run instruction.

## 4. The code, in one paragraph

`hook/tools/native/StateProbe/StateProbe.cpp`, section **“Projectile memory walk”**:
`PmVerifyPinned` (player-in-the-list witness for the configured offsets), `PmDiscover`
(incremental fallback scan of `World[8..0x1000]`), `PmResolve`/`PmLocate` (per-tick re-read of
the layer), `PmWalk` (node loop, position read, velocity from the previous tick, per-table
movement, SEH-guarded), `PmVoteMt`/`PmVoteIndexForMt`/`PmConsiderMt` (learning the Projectile
MethodTable: movement first, votes as the fallback), `PmMoveSurvey`/`projmove`/`projgate`
(what moves, and whether the vote gate reaches), `projnear` (the nodes around the first
announcement windows), `PmWorldChanged` (follow a replaced
`World`), `PmPublish` (`drelayProjMem`). Entry point `ProjMemFrame`, called from the
movement-integrator detour with the QPC frame anchor as fallback. Offline: `StateHost
--world` fabricates the same object shape (a competing static class, a second World, a fake
integrator) and `Test-StateProbe.ps1` pins all of it.

## 5. Open work, in priority order

1. **`DodgeHost` consumes `drelayProjMem`** and builds threats from observed position +
   velocity, re-anchored every tick — the old adapter's anchor rule without `ProjDesc`.
   Removal is "not in the live set", which retires the ghost class outright. **Done in this
   session** (`ProjMemThreats.cs`, `--source auto|ring|mem`): the host keys by
   `(zone, serial)` (the serial is zone-scoped, so the key already carries the generation it
   was learned in), follows the walk's live player position, and keeps the
   wire model as the fallback while the walk is still learning the class. The live read has
   no owner fields yet, so every live record is treated as hostile, as the ring model does.
2. **Zone coverage.** Run 9 shows the rule refusing to learn where announcements are 3.75-15 u
   from any new node, then learning cleanly where they sit on the nodes. If a fighting zone is
   the refusing one, the lever is the vote geometry (distance **and** direction) or
   `listoff=392`; `projnear` is the input. Runs 7/8 are the mirror failure (stray votes in a
   crowded muzzle) and the three-vote bar is what keeps them rare.
3. **Cost.** Steady state 1.5-2.1 ms/tick for 660-735 nodes; the remaining outlier is one
   44-200 ms walk per new layer (cold reads), which should be sliced like the discovery scan.
   The cheap steady-state improvement is `listoff=392` (the `_dynamicList`, ~340 nodes, and it
   holds the moving ones).
4. **Ownership — done in the 2026-12-10 build.** The live record carries the four client
   booleans (`owner` bits 0-3) plus an independent ownership-valid bit; see §2.7. The anchor
   is the declaration-order `Damage` validated against the wire spawn, and the host drops
   `!HitsPlayer || LocalSeedDerived`. Fail-open: unwired/undecided ⇒ publish.
5. **`ProjDesc`** — the same build now carries radius/damage and (after the speed check)
   speed/lifetime. That is an accuracy improvement, not a correctness need; a failed
   descriptor read leaves `rad=0 dmg=0` and never blocks ownership.
6. **Read the real collision grid for the pathfinder.** Without a grid the host leaves
   `DodgeSnapshot.Grid = default`, so `PathPlanner` and the solver's wall rules are inert (the
   client's own collision is the only wall handling). A local grid feed existed on the local
   branch and was **not** merged (reverted 2026-12-10, preserved on
   `backup/wip-projfilter-20261210`); the old adapter's recipe is `World`'s only `byte[,]`,
   dimensions from the array, window centred on the player. A native reader should publish that
   window (or a `drelayGrid` block) so the route also respects walls.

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
| `hook/obj/native/projmem8-20261209-052752/state.log` | **run 8: 29 votes, three-vote rule still learned a mostly static class (`count` ~20, `same=107145`); `projgate` reachable (`near=15`); `+0xD0` proven unique per node and stable over 20 walks** |
| `hook/obj/native/projmem9-20261209-054231/state.log` | **run 9: the acceptance pass under three votes — two stray votes refused, then six at `dist=0.00` after the zone change, `count==vel` (21/21, 23/23, 22/22); `projnear` shows the refused zone at 3.75-15 u; the `+0xD0` serial is zone-scoped (1457/1458 twice)** |
| `hook/obj/native/projmem10-20261209-055736/state.log` | **run 10: the reader's acceptance pass again — a zone refused at 5-15 u (`projnear` naming only the static anchor class), then `0x7ff63c3b0db0` learned from votes at `dist=0.00` (5/7, `moved=23`), `count` to 78 with `count==vel` in 92/109 snapshots, three zones in both transition forms, `maxus` 47-63 ms. See [`HANDOFF-20261209-PROJMEM-CONSUMER.md`](HANDOFF-20261209-PROJMEM-CONSUMER.md)** |
| `hook/obj/native/dodgerun-dodge-20261209-174633/state.log` | **the own-shot-filter regression (features since reverted): learned `mt=0x7ff797f50db0`, "resolved" `hits=0x548 owned=0x54a`, then `count=0 vel=0` for the rest of the run** |
| `hook/obj/native/dodge-20261209-174756/dodge.log` | **the same run from the host: 3 593 decision frames, `threats=0`, 0 `Move` — the offset guess read a zero field and withheld every threat** |
| `hook/obj/native/state-selftest/world-noowner.log` | offline: a zero-filled object resolves no owner run and still publishes `count=8` (the guard the 12-09 defect left behind) |
| `hook/obj/native/state-selftest/world.log` | offline: the decoy static class loses to the moving one, and the survey names the learned table |
| `hook/obj/native/state-selftest/world-pinned.log` | offline: a good pin verifies with no scan |
| `hook/obj/native/state-selftest/world-pin-bad.log` | offline: a wrong pin falls back to the scan |
| `hook/obj/native/state-selftest/world-late-announce.log` | offline: a node created before its announcement still votes, and the survey names the moving class |
| `hook/obj/native/state-selftest/world-frozen.log` | offline: the vote fallback waits out its window (`moved=0 watched=8.08s`) and `vel NONE` names the reason |
