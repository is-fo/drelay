# Path planning: what an outside proposal adds, ranked by risk to reward

**Status: research note, not a verified document.** Nothing here has been run against the game.
The numbers in §3 come from a synthetic grid of the size the shipped planner actually searches
(`hook/work/path-research/experiment.py`, reproducible with one command). Where a claim is already
measured against a real session, the citation is to this repository's own records and those numbers
are the ones to trust.

Subject: a proposal (copied from an outside model) to rebuild navigation around a weighted cost grid,
D* Lite or a room/chokepoint portal graph, collider inflation, hazard-weighted edge costs and path
smoothing. The task was to decide what of it is usable here and what it would cost.

---

## 1. The verdict, in one table

Risk is *what breaks or what gets wasted if this is wrong*. Reward is *which measured defect it
moves*. "Effort" assumes an operator who already knows this codebase.

| # | Item | Reward | Risk | Effort | Verdict |
|---|---|---|---|---|---|
| 1 | **Octile heuristic** replacing Euclidean | high — the one measured planner failure the search causes itself | **very low** — stays admissible *and* consistent; path cost unchanged; no change to the cost model, the rules or the waypoint | minutes | **done** (§6) |
| 2 | **Terrain cost from `TileData`** (slow tiles by `Speed`, damaging tiles by `MinDamage/MaxDamage`) | medium — *if* dungeons use such tiles, which is unmeasured | low code risk, **high data risk**: the machinery exists, the content does not | 1 day + 1 session | **instrument first** |
| 3 | **Weighted A\* (ε≈1.2), gated to threat-free frames** | medium — bigger node reduction than (1) | **medium** — the heuristic ignores the danger term, so a weight can prefer a hazard-adjacent route | half a day | only if (1) is not enough |
| 4 | **Health-weighted hazard cost** | low until (2) exists | low | hours | after (2) |
| 5 | **String pulling / LOS smoothing** | low — the actuator already reduces the path to a 2.5-unit waypoint | **medium** — a smoothed segment can re-cut a corner the grid rule forbids | half a day | skip |
| 6 | **Collider inflation (configuration space dilation)** | **negative** | **high** — measured to seal the map's own corridors | — | **do not** |
| 7 | **D\* Lite / incremental replanning** | none measurable | medium — new state to invalidate, a second consistency model, no win available | days | **do not** |
| 8 | **"Unexplored is walkable" (freespace assumption)** | **negative** | high — reproduces a 6 039-frame failure already fixed | — | **do not** |
| 9 | **Room / chokepoint portal graph** | none — already solved at cell granularity | medium — a second graph that can disagree with the first | days | **do not** |

The pattern is blunt: **this project is ahead of the proposal on eight of nine points**, because the
proposal is generic and this codebase has been corrected by measurement, repeatedly, across
[PLAN-AUTOFARM.md](PLAN-AUTOFARM.md) §14.7–§14.13. The one genuine gap is a one-line heuristic.
The one genuine *question* is terrain, and it is a data question, not an algorithm question.

---

## 2. What the proposal says, against what is already built

Each row is a claim from the proposal, the state of it here, and where that is proved.

| Proposal | State here | Evidence |
|---|---|---|
| Read the collision layer, **not** visual wall tiles; 2.5D wall overhang makes tiles lie | **Already the design, and better.** The planner searches the server's own `byte[,]` collision grid, merged with `Tilemap.NoWalk` by one function that both the live window and the trace replay call | [DodgeSnapshot.cs:527](../../../hook/managed/Drelay.Bootstrap/DodgeSnapshot.cs#L527) (`MergeCell`), [DodgeAdapter.cs:1402](../../../hook/managed/Drelay.Bootstrap/DodgeAdapter.cs#L1402) |
| Inflate every wall by the player's radius before searching | **Wrong here, and measurably so.** The 8-connected "diagonal only if both orthogonal neighbours are walkable" rule *is* the configuration-space constraint when the footprint (0.4) is smaller than half a cell; dilation would only add walls | [PathPlanner.cs:1373](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs#L1373); §3(E3/E4) |
| Encode hazards as edge cost, not a binary flag, with the danger term scaled by current HP | **Half built.** Cost is already `distance + weight × danger`, with a separate field for enemy bodies, and a danger field the solver probes for future positions. What is missing is *terrain* as a source, and the HP scaling | [PathPlanner.cs:1384](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs#L1384) |
| Slow/swamp tiles cost more | **Available and unused.** `TileData.Speed` is real and the client itself multiplies it into the movement law; the adapter already holds the `TileData` object for every cell it reads, so reading it is one accessor per cell per refresh | `hook/work/decomp/DarzaCore.Data.Map/TileData.cs:62`, `hook/work/decomp/DarzasDominion.Darza.Game/World.cs:12693`, [DodgeAdapter.cs:1493](../../../hook/managed/Drelay.Bootstrap/DodgeAdapter.cs#L1493) |
| Lava/spikes cost 15–50, scaling to 1 000 at low HP | **Data exists, availability unmeasured.** `MinDamage`/`MaxDamage` are parsed for every tile; whether any dungeon tile sets them is not known here. The proposed scale is also wrong for this codebase: the danger weight is a *distance* in world units (1.6), so a 1 000 multiplier would not mean "avoid", it would mean "the search never returns" | `hook/work/decomp/DarzaCore.Data.Map/TileData.cs:48` |
| Treat unexplored space as walkable, cost 1.0, optimistic | **Measured false in this game, and already replaced.** An unpainted cell is first painted `NoWalk` and only later becomes floor (one boss cell: 70 frames). The map cache is five-state — unknown, floor, hard wall, provisional `NoWalk`, and a settled void after the streamer's delivery window — with a *committed* frontier and spent dead ends | [PLAN-AUTOFARM.md](PLAN-AUTOFARM.md) §14.12(a), §14.13(c); [DUNGEON-SOLVER.md](DUNGEON-SOLVER.md) §8.6 |
| Repeated weighted A\* is enough for a 150×150 grid | **Already what ships** — re-searched every frame over a 128×128 window | [DodgeAdapter.cs:204](../../../hook/managed/Drelay.Bootstrap/DodgeAdapter.cs#L204) |
| D\* Lite if the map is large or many agents | **No case here.** One agent, a windowed search, and the target moves every frame (so the backwards cache is invalidated from the other end) | — |
| Room/chokepoint portal graph over local A\* | **Already solved one level down**: a per-map cell cache with frontier selection by breadth-first depth, committed, with dead ends spent and a backtrack | `hook/private/MapRoute.cs:112`, [PLAN-AUTOFARM.md](PLAN-AUTOFARM.md) §14.13(d) |
| Octile heuristic, D = 1, D2 = √2 | **Missing — the search uses Euclidean.** Admissible, but loose; tighten it | [PathPlanner.cs:1509](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs#L1509) |
| Forbid diagonal corner cutting where an orthogonal neighbour is solid or damaging | **Already built** for solid; "or damaging" does not apply (damage is a cost, not an obstacle). There is also a running counter that fails if a returned path ever crosses a corner | [PathPlanner.cs:1373](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs#L1373), [PathPlanner.cs:1440](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs#L1440) |
| String-pull the staircase path with a Bresenham line-of-sight test | **Not built; low value here.** The path never reaches the actuator — the solver takes one 2.5-unit waypoint and scores candidates against its heading | [PathPlanner.cs:811](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs#L811) |
| Frontier portals are "any narrow gap leading into unstreamed black tiles" | **Already refined past this.** A wall and a hole were the same byte, which made every wall cell a frontier for 6 039 frames; the cache now distinguishes collision / `NoWalk` / floor / unknown | [PLAN-AUTOFARM.md](PLAN-AUTOFARM.md) §14.13(b) |

---

## 3. The measurements

Method (`hook/work/path-research/experiment.py`):

* grids 128×128, the adapter's actual window (`GridRadius 64`);
* two generators — cellular-automata caves, and separate rooms joined by 1–2 cell corridors, i.e. the
  dungeon shape the operator keeps reporting;
* the shipped search reproduced exactly: 8-connected, unit/√2 steps, the diagonal rule, cost
  `distance + danger` with danger zero here, and the shipped `PathNodeCap` of 1 200 with the shipped
  "hit the cap and return no path" behaviour;
* 120 start/target pairs 25+ units apart, each also solved with a 200 000-node cap to get the true
  optimum.

```powershell
cd hook\work\path-research
python experiment.py
```

### E1 — Euclidean versus octile

| heuristic | found | node-cap failures | mean expansions | cost / optimum |
|---|---|---|---|---|
| Euclidean (shipped) | 90 / 120 | **30 (25 %)** | 656 | 1.0000 |
| octile | 111 / 120 | **9 (7.5 %)** | 409 (−38 %) | 1.0000 |
| octile × 1.2 | 117 / 120 | 3 (2.5 %) | 212 (−68 %) | **1.0072** |
| octile × 1.5 | 117 / 120 | 3 (2.5 %) | 168 (−74 %) | **1.0132** |

Three things follow, and they are the whole recommendation:

1. **The failure is the heuristic, not the cap.** With the cap lifted, Euclidean finds all 120 —
   it is spending 860 expansions on average and being refused at 1 200.
2. **Octile is free.** Same optimal cost (1.0000), same rules, no new state. It is a strictly tighter
   lower bound on an 8-connected grid: `max(dx,dy) + (√2−1)·min(dx,dy)` versus `√(dx²+dy²)`.
3. **A weight is not free.** ε = 1.2 removes three-quarters of the expansions and costs 0.7 % of path
   length — but ε multiplies a heuristic that knows nothing about the danger term, so on a frame with
   bullets it can prefer a shorter route that passes nearer a hazard. That is why it is ranked below
   the exact heuristic and gated to threat-free frames.

This maps onto a **live, measured failure**: the River Maze session spent its whole 1 200-node budget
on 1 050 of 2 355 frames ([PLAN-AUTOFARM.md](PLAN-AUTOFARM.md) §14.12(b)), and the operator's
symptom was "does not path around walls". A node-cap refusal is not a slow path; it is *no path at
all*, so the path term contributes nothing and the goal term presses the wall.

### E2 — Is collider inflation needed? No

The footprint test is exact and already shipped: `(int)(p−0.4) .. (int)(p+0.4)` on each axis must be
walkable ([DodgeSnapshot.cs:483](../../../hook/managed/Drelay.Bootstrap/DodgeSnapshot.cs#L483), measured live
at 0.401/0.403 nearest approach). Walking the straight segment between successive cell centres of the
optimal path:

* **0 of 120** paths need a single footprint refusal. With a radius under half a cell, the diagonal
  rule already refuses exactly the steps the footprint refuses, and nothing else.
* **Dilation is destructive.** Dilating the solid set by one cell removed every route to the target on
  **64 of 120** maps — including maps with 749 one-cell-wide passage cells. The maps are built from
  1-cell corridors; a 1-cell dilation seals them, and a 0.4-unit footprint does not need it.

So the proposal's inflation step is *unnecessary where it is harmless and harmful where it is not*.
The real corner-cutting risk is not in the search at all; it is in a follower that steers at a distant
waypoint instead of the next node, which is why the waypoint is 2.5 units and why §14.8(b) exists.

### E3 — String pulling: small gain, real risk

Footprint-aware greedy line-of-sight smoothing over the optimal path: node count falls to **6 %**
(the path is described by 6 points instead of 100) and length by **3.4 %** — but **1 of 120** smoothed
paths then violated the footprint, *with the footprint-aware LOS check*, because a sampled segment can
slip between two solid cells. That is exactly the class of defect the diagonal rule exists to prevent,
and the actuator discards most of the benefit anyway (one waypoint, 2.5 units ahead).

---

## 4. What to do, in order

### 4.1 Octile heuristic — do it (risk: very low)

Replace the body of `PathPlanner.Heuristic` with the octile distance, in `float`, no branch change:

```csharp
int dx = Math.Abs(ax - bx), dy = Math.Abs(ay - by);
int lo = dx < dy ? dx : dy, hi = dx < dy ? dy : dx;
return (hi - lo) + 1.41421356f * lo;
```

Why it cannot go wrong: the step costs are exactly 1 and √2, and the danger term only ever *adds* to
an edge, so the octile distance remains a lower bound on every remaining cost (admissible) and still
satisfies the triangle inequality with those step costs (consistent). The file already documents that
`D` must equal the minimum step cost — that is 1.0 and stays 1.0.

Verify, in this order, and write the numbers down:

1. `SolverHarness --scenario dodge` and the farm scenarios: every check still PASS, and the `path`
   line's mean nodes falls. The harness already accepts `--config pathcap=N`, so the "is it the cap?"
   question is answerable with **no code change at all** before touching anything.
2. A trace replay (`--trace <run>/trace.jsonl --goal x,y`) on a dungeon run, comparing `nodecap` and
   `unreachable` — the two counters on `PHASE 3 DODGE PATH`. Replay the River Maze run if it is still
   available; its `nodecap` count is the number to beat.
3. Live: `nodecap` per report must fall, `blocked` beside `Move` must fall, and `PHASE 3 DODGE DETAIL`'s
   per-frame microseconds must not rise.

Cost of the change: one function, one build, no configuration, no new field, nothing to migrate. If it
is wrong, the harness's `G1`/`G3`/`G4`/`G5` and the `WallCrossings` counter are the things that say so.

A cheaper stopgap exists and is worth knowing: `DRELAY_DODGE_PATH_CAP` is already a live knob. Raising
it converts node-cap refusals into paths *without* lowering the per-frame cost much, but it is strictly
worse than (1) — Euclidean needed 860 expansions on average where octile needs 409, so the cap would
have to roughly double, and every one of those frames pays for it.

### 4.2 Terrain cost — instrument first, then decide (risk: low code / high data)

The proposal is right that hazards belong in the edge cost and this planner already has the slot
(`PathStepCostWeight`). What it cannot tell you is whether **Darza's Dominion actually puts slow or
damaging tiles in a dungeon**, and that is the whole value of the item.

Instrumentation, one session, no behaviour change:

* the adapter already resolves `tileData` for every cell of its window on every refresh
  ([DodgeAdapter.cs:1493](../../../hook/managed/Drelay.Bootstrap/DodgeAdapter.cs#L1493)) — add two accessors
  (`Speed`, `MinDamage`) beside the existing `NoWalk` one, and accumulate a histogram of
  `(tile type, speed, min damage)` per report;
* print it on the `PHASE 3 DODGE MAPROUTE` line as `slow=<n> cells, damage=<n> cells` and the tile ids,
  because the *value* is what decides the weight, not the count.

Then, if the content is there, the implementation is small and additive: extend `MapRoute`'s open/wall
classification with a cost byte, and add `tileCost(x, y)` to the edge cost in `PathPlanner` beside
`DangerAt`. Two cautions learned from this repository's own history:

* **keep it a preference, never an admission rule.** Every existing safety property is a preference on
  top of an untouched admission test; a hazard that refuses a step is a character that cannot retreat
  across the only floor it has.
* **do not put terrain cost in `MapRoute`'s breadth-first walk** without care. That walk decides *what
  has been explored*; a cost there means "prefer not to explore the lava room", which is the wrong
  question. Exploration stays uniform-cost; the local planner can price the route it takes through it.

If the histogram comes back empty, the item is worth **zero** and should be recorded as dead rather
than left ambiguous — the same treatment §14.6 got.

### 4.3 Health-weighted hazard cost — after 4.2 only (risk: low)

The proposal's 10 → 1 000 scale is a unit error here: the danger term is measured in world units of
distance at weight 1.6, so the equivalent is a scale of roughly 1–30, not 1 000. And a weight that
moves with HP frame to frame will flip the chosen route whenever HP flaps — which it does, by one
point, constantly from DoT. If done at all: scale by a clamped band (`hp > 60 % → 1.0`,
`hp < 25 % → 3.0`), not a continuous function.

### 4.4 Not worth doing, stated as dead ends

* **Collider inflation.** §3 E2. It would seal 53 % of the maps and buy nothing.
* **D\* Lite.** The plan ahead is 1.5 s on a 128-unit window; the cache would be rebuilt from the
  target side every frame the target moves, which is every frame. The measured alternative after (1)
  is ~400 expansions inside a 50 µs budget.
* **Freespace assumption.** §14.12(a) is the falsification: the map is painted `NoWalk` before it is
  painted floor. Re-introducing "unknown is walkable" re-creates the sealed-room loop.
* **Portal graph.** `MapRoute` already answers the same question (connectivity, not distance) at cell
  granularity, with a committed frontier and spent dead ends. A portal layer on top would be a second
  graph that can disagree with the first, and the disagreement would show up as a route through a wall.
* **String pulling.** §3 E3.

---

## 5. What this note does not settle

1. **Whether dungeons contain slow or damaging tiles.** The data model and the client's speed law
   prove the mechanism; no content sample exists here. One instrumented session settles it.
2. **The real node-cap rate per zone.** The 25 % → 7.5 % figures are synthetic maps built to look like
   the maps the operator reports. The *live* number to beat is the recorded River Maze/Infested Cellar
   `nodecap` count, and that trace is not in this checkout (`hook/obj` holds run directories but no
   `trace.jsonl`), so the replay step above needs a fresh recording.
3. **Whether the danger term ever wants weighting.** E1 says a weight is cheap in path length; it says
   nothing about safety, because a synthetic grid has no bullets. That would need the harness's own
   `corridor`/`dodge` scenarios with the danger field live and the invariant counters (E3, E10,
   `BodyZoneNodes`, `WallCrossings`) unchanged — which is the harness's job, not this script's.

---

## 6. Implementation record — item 1, octile

Landed in [PathPlanner.cs](../../../hook/managed/Drelay.Bootstrap/PathPlanner.cs): the Euclidean `Math.Sqrt`
became `hi + (DiagonalStep - 1) * lo`, and the diagonal step cost was lifted into one constant
(`DiagonalStep`) that both the edge cost and the heuristic read, so the two cannot drift apart. Nothing
else in the file changed: the cost model, the diagonal rule, the node cap, the waypoint rule and the
hysteresis are untouched.

**Verification run, in this checkout.**

| gate | result |
|---|---|
| `dotnet build hook\tools\SolverHarness -c Release` | builds, 0 warnings |
| `dotnet build hook\managed\Drelay.Bootstrap -c Release -t:Rebuild` | builds, 0 warnings (the hook's `/WX` bar) |
| all 18 `SolverHarness` scenarios, Euclidean vs octile | **identical PASS/FAIL counts on every scenario, 0 failures** — the suite is 18 scenarios, 24–26 checks each |
| optimality | every scenario's mean path **length** unchanged except three, all explained below |

The honest part: **on the harness's own fixtures the expansion counts move in both directions** —
`peaceful` 26.2 → 20.6 and `farmer-travel` 27.9 → 25.5, but `corridor` 52 → 55 and `body-close` 16 → 19.
Those fixtures search 10–55 nodes on maps where the 1 200-node cap is never close, so the cap is not
what they measure, and a tighter heuristic changes the tie order among equal-f keys — which is also why
three mean path lengths shift, the largest by 0.7 % (`farmer-orbit`, 10.579 → 10.655 units): a
different equal-cost route at one frame moves every frame after it. `farmer-sealed` still reports 237
node-cap hits either way, which is correct: that fixture's mob is sealed in a box and the search is
*supposed* to exhaust itself.

The node-cap benefit is therefore not visible here and is not claimed here. It is the 128×128
measurement in §3 (30 → 9 refusals out of 120) and, when a recording exists, the live session's
`PHASE 3 DODGE PATH` line: `nodecap` and `mean … nodes` are already columns on it, so the replay is a
read, not a new instrument. `DRELAY_DODGE_PATH_CAP` remains the fallback if a live map is still capped.
