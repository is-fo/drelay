# COLLISION-GRID — the client's own walls, from the traffic it already receives

**Branch:** `feat/autododge`. **Open work item:** `HANDOFF-20261209-DODGE-ALGORITHM-PORT.md` §3
and §7 item 2 (the collision grid). **Status:** the probe decodes `MapInfo` (0x05) and `Tiles`
(0x0A) into the client's own array and publishes a windowed block; `DodgeHost` reads it into
`DodgeSnapshot.Grid`, so `PathPlanner` and `DodgeSolver.Admit`'s wall rules run again.

---

## 1. Why the wire, and what the alternatives cost

The client's collision grid is `byte[MapInfo.Width, MapInfo.Height]`, allocated on `MapInfo`
(`World.cs:14217`) and written directly from every `MapElement.Collision` in a `Tiles` packet
(`World.cs:9674`). The move test is `collision[x, y] == 0` — the server's bytes, not a local
physics query. The mandatory `Tilemap.NoWalk` half is derived from the `Tilemap` *type* table
(client static data), not from the wire; see §5.

| route | what it costs | why not |
|---|---|---|
| **probe wire decode + `drelayMapGrid`** (chosen) | ~300 lines in the probe, one new block, one host reader | the probe already hooks recv and parses `0x56`/`0x66`; `dec_tiles` in `proxy/work/capture-analysis/parse_capture.py` is byte-exact on 129/129 live Tiles packets, so the format is not a research question |
| relay-side decode + bridge | a second process must be running and alive beside the client; a new IPC path and a second clock | `Start-DodgeRun.ps1` launches the client and injects the probe, not the relay; adds a hop and a failure mode for data the probe can see directly |
| memory read of `World`'s `byte[,]` | the AOT image has no reflection; the array pointer is behind an undiscovered field, and `Tilemap` needs another | the exact machinery (reflection / `FieldAccessor`) is what died with the AOT switch; would need a new live discovery pass for something the wire states directly |
| direct call into `Tilemap.CanWalk`/`GetTile` | function address + managed ABI + object graph | `DIRECT-CALL.md`'s machinery for a predicate whose inputs are already on the wire |

The wire route also gets the map identity for free: every `MapInfo` is a new world, which is
exactly the staleness signal this feature needs.

## 2. What the block carries

`drelayMapGrid`, magic `DRMG`, version 1, header 128 bytes, then **128×128 cells**.

| header | meaning |
|---|---|
| `present` | `1` once a `MapInfo` has been seen; the cells belong to the current world |
| `width/height` | published window size (128×128) |
| `originX/originY` | the truncated world cell of window `[0,0]` |
| `mapWidth/mapHeight` | the client's real grid dimensions from `MapInfo` (diagnostic) |
| `generation` | rises on every `MapInfo` / new `byte[W,H]` |
| `windowGeneration` | the generation the cells were copied from |
| `tileFrames/tileRejected/collisionCells` | decode coverage and the full-grid wall count |
| `seq` | odd while a window is being written; the host retries a torn read |

Cells are row-major `[y][x]`, `index = (wy - originY) * 128 + (wx - originX)`, i.e. the exact
layout `CollisionWindow.Cells` reads. In-map cells are the client's collision byte; cells
outside `[0,mapWidth) × [0,mapHeight)` are `1` (the client refuses to move there too), which is
the legacy adapter's out-of-map rule.

The producer keeps the **whole** client grid (a `byte[W,H]`, up to 4096×4096) and copies only
the window. That matters: the Dominion is 2698×2634 (7.1 MB) while the Tavern is 235×208;
publishing the full grid would be a 7 MB modal copy per `Tiles` packet and a 7 MB read per
decision.

## 3. Window and cadence

* **128×128** matches the managed adapter (`DodgeAdapter.GridRadius = 64`), is what
  `PathPlanner`'s synthetic-map research used, and sits comfortably inside its 192×192 fixed
  buffers. A larger window costs more A* and more copying for reach the planner does not use
  (`PathTargetSeconds` is ~1.5 s of travel, ~12 units).
* **Centred on the probe's live player read** (`drelayProjMem.playerX/Y` when the object read
  succeeded, otherwise the wire `Move` position), truncated with the game's `(int)` cast.
* **Published on change**: the tick thread re-copies only when a `Tiles`/`MapInfo` arrived, the
  window origin moved, or the world generation changed. A walking character crosses a cell
  every ~6 logic ticks, so the steady-state cost is a 16 KB copy a few times a second and a
  16 KB host read per decision. The host reuses one `byte[]`; no per-frame allocation.
* **A `MapInfo` invalidates immediately**: the producer sets `present=0` and the new
  generation under the same lock, so the host cannot read the previous world's walls under the
  new generation. The next tick publishes the new (possibly all-zero) window, and the host
  accepts it only when `windowGeneration == generation`.
* **Partial tiles are published as they are.** The client's array is zero-initialised and
  painted by `Tiles` as it streams; the block is the same bytes. An all-zero window is "the
  client knows no collision here", not an invented floor, and it is exactly what the client's
  own move test would use at that instant.

## 4. Decode, exactly as the client does it

```
MapInfo: string8 Name, string8 AssetName, varint Width, varint Height, ... (tail unused)
Tiles:   varint TileCount
         TileCount × { varint Type, varint dX, varint dY }   // running X,Y, stored as short
         varint CollisionRunCount
         CollisionRunCount × varint ((gap << 1) | (collision == 5 ? 1 : 0))
```

The collision run index is the **flat tile-list position**, not the cell; each run stamps that
tile slot. Then **every tile in the packet is applied** to `grid[X,Y] = Collision` (including
the zero ones), because that is what `World.cs:9674` does — a later packet can clear a wall.
A packet is accepted only when the walk consumes it exactly; a short/trailing walk is rejected
whole, never partially applied.

`Type` is consumed but discarded. That is the scope boundary in §5.

## 5. The `NoWalk` caveat (out of scope, named)

`CollisionWindow.MergeCell` has two halves: a nonzero server collision byte, and a `Tilemap`
tile that exists and says `NoWalk`. The second half is client static data keyed by the tile
`Type`; it is what stops the planner routing across the black void. This block carries the
first half only.

**Consequence.** In a dungeon the planner can still aim a path across unpainted void where the
client's collision byte is zero but `Tilemap.NoWalk` would refuse. The character may then walk
toward a cell it cannot enter and look stuck. The client's own move test still refuses it, so
this is a steering/planning defect, not a wall-clipping one. Rules 1/2/3 — the ones the
collision grid exists for — need only the server bytes.

**Why it can be closed later without new offsets.** `Type` is already the fourth varint in the
tile list and is currently skipped. The 67 observed types can be mapped to `NoWalk` from the
client's own data table (`Tilemap.UpdateTiles` / `GetTile`), then merged by the existing
`CollisionWindow.MergeCell`. That is a follow-up, not a prerequisite.

## 6. Logging: "absent" vs "present and did nothing"

The host carries both on lines that can be grepped:

```
dodge   12.3s threats= 1 Move      OverrideUnsafe   ... grid=on gen=7 path=Found paths=41/41 nogrid=0 nopath=0 wallx=0
dodge source mem=1512 ring=0 ... grid=1512/0 path=38/38 nogrid=0 nopath=0 wallx=0 bodyzones=0
```

* `grid=off`, `path=Disabled` and `nogrid` climbing → the block is not reaching the solver
  (old probe, `--no-grid`, or a generation mismatch).
* `grid=on` but `path=NoGrid` → the block is present and the planner still refused it (read the
  `read` command's `mapgrid` section).
* `grid=on path=NoTarget` → the planner ran and refused the goal ray (the cell on the ray is
  solid). This is not the same failure as no grid.
* `paths=41/41` means 41 searches and 41 `Found`; `wallx>0` would be a corner cut and must stay
  0.

`DodgeHost read` prints the block and a `Walkable` probe for the player's cell and the first
few wall cells.

## 7. Offline evidence

* `Test-StateProbe.ps1` — the synthetic host sends a fabricated `MapInfo` + two `Tiles` chunks
  + a second `MapInfo`/`Tiles` (map change) over the real loopback socket; the probe decodes
  them and the host asserts `mapgrid fixture A/B PASS` against literal expected cells,
  including a wall cleared by a later chunk and a wall removed by the map change.
* `Test-DodgeHost.ps1` — `selftest` drives `PathPlanner` with a wall + gap: `Found`, a path
  longer than the straight line, `WallCrossings == 0`; the same frame with no grid is
  `NoGrid`; and toggling only `WeightPath` on the same grid changes the chosen score by ~1.0
  (the term is no longer multiplied by an empty waypoint). The `read` layer builds a
  `drelayMapGrid` block and asserts the resulting `Walkable()` for the player and a wall.

## 8. The live run, and the A/B

Prerequisite: the probe must be the rebuilt one. `Start-DodgeRun.ps1` rebuilds when
`bin\DrelayState.dll` is missing **or older than `StateProbe.cpp`**, so a run from a source
checkout picks the new block up; a stale DLL would otherwise still dodge with no walls. The
probe log carries `mapgrid world gen=1 map=…`, and `mapgridlog=1` adds the periodic window line.

```powershell
.\hook\tools\agent\Start-DodgeRun.ps1 -Tag lean20
```

(`-Tag lean20` is the only change from the default config; the bare command already carries
`-Tag disc20 -DirectionLean 2.0 -DiscMargin 0.1`. The run ends on Ctrl+C.)

In game: dungeon with shooters, walls and corners; walk into the open, stand still, let them
fire, change zone at least once.

What to read, in order:

```
mapgrid world gen=1 map=…x…                      # probe: a world was adopted
dodge … grid=on gen=… path=Found paths=N/N …     # host: walls live, path found
dodge source … grid=F/A path=found/searches …    # host: the whole run
```

**A/B.** Same session shape, same preset, one flag apart:

```powershell
.\hook\tools\agent\Start-DodgeRun.ps1 -Tag grid-on
.\hook\tools\agent\Start-DodgeRun.ps1 -Tag grid-off -NoGrid
```

Compare hit count, `WallCrossings` (must be 0), `NoAdmissible`/`NoPath` shares, and the
`dodge_report.py` bins. `--no-grid` is the pre-grid build's behaviour in the same binary.

**If the dodge still grinds on corners**, the grid is present and the next suspects are
ordered: (1) `path=NoTarget`/`StartBlocked` share — the planner is refusing the ray because the
goal cell is solid, so raise `PathPointSnapCells` coverage or pick the goal point at the wall
face; (2) the missing `NoWalk` half (§5) — add the Type→NoWalk merge; (3) the window is too
small for the detour the planner wants — raise it toward 192 (the planner's cap) only after
(1)/(2) are ruled out, because a bigger window without `NoWalk` routes across more void;
(4) `Admit` refuses the only escape (the character is inside a footprint) — the `startClear`
branch is the existing answer and the decision log's `admiss=0` frames say whether that is the
state.
