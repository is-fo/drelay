// DungeonMap.cs -- the dungeon's own map, built from the tiles the client streams in.
//
// =====================================================================================
// WHAT THIS IS FOR, AND WHY IT IS A SEPARATE CLASS
// =====================================================================================
//
// `PathPlanner` searches a 128-unit window around the player. That is the right horizon for a
// dodge and the wrong one for a dungeon: a corridor can leave the room at a right angle, a boss
// room can be thirty units away along a route that is eighty cells long, and `GmTiles` delivers
// the map a piece at a time. The local planner cannot answer "which way out of this room" and it
// is not supposed to.
//
// This class is the memory that can answer it. It stores one state byte per map cell, filled from
// the SAME window `DodgeAdapter.RefreshGrid` already reads (collision bytes plus `Tilemap.GetTile`),
// and offers one breadth-first search over what is known. It contains no policy: it does not decide
// where to walk, it answers three geometry questions:
//
//   1. is the goal reachable over known floor? If so, give me the chain of cells;
//   2. if not, where is the nearest reachable floor cell that touches the unknown?
//   3. how far is the reachable floor from the goal, so the caller can tell "a wall away" from
//      "another room away"?
//
// The policy -- commit to one frontier, spend a dead end, backtrack -- belongs to `DungeonSolver`.
// Keeping the two apart is the point of this rewrite: the old module mixed the cache's storage,
// the search and the commitment flags in one static class, and the state was impossible to reset
// without also resetting the map.
//
// =====================================================================================
// FIVE CELL STATES, AND THE LAST TWO ARE THE DUNGEON
// =====================================================================================
//
//   0  UNKNOWN          nothing has been painted here yet.
//   1  FLOOR            a tile exists and it is walkable. The only cell a route may use.
//   2  WALL             a nonzero collision byte, or outside the map. Permanent: the server does
//                       not turn a collision cell into floor.
//   3  PROVISIONAL WALL a `NoWalk` tile. A wall, but a PLACEHOLDER while a map streams in.
//   4  SETTLED          near the character for longer than the streamer's delivery delay and still
//                       not floor. A WALL for every purpose -- no frontier, no boundary, not
//                       optimistically traversable -- but a later FLOOR observation overrides it,
//                       because it is an inference from absence rather than the server's answer.
//
// The third state exists because of a measurement, not a theory. In River Maze one boss-room cell
// read `NoWalk` for seventy frames and then became the boss's floor (`20261020-181445-p4196`). A
// cache that treats that placeholder as permanent closes a room that is still arriving; a cache
// that treats it as unknown turns a real wall into a frontier and the character presses it for the
// rest of the session. So a later FLOOR observation overrides it, and a hard wall never does.
//
// Absent tile is not a wall. `Tilemap` does not arrive with the world, and `GetTile` returns null
// for a cell the streamer has not reached. That is UNKNOWN, and the collision byte is the only
// honest answer: zero bytes are what the server sends for space it has not painted. Reading null
// as a wall is what sealed every dungeon in the 2026-10-20 sessions.
//
// THE FIFTH STATE IS THE INFESTED CELLAR'S SPAWN ROOM. Its walls are void: absent tiles that look
// exactly like the unexplored space beyond a doorway, so every one of them was a frontier and the
// character walked to all of them. A cell that has been within `SettleRadius` of the character for
// `SettleFrames` and is still UNKNOWN or PROVISIONAL is settled by `SettleNear` -- the streamer had
// its chance -- and the walk stops being a wall-cell-by-wall-cell sweep. See `DungeonMap.SettleNear`.
//
// =====================================================================================
// STATE IS PER MAP, AND IT IS INSTANCE STATE
// =====================================================================================
//
// Everything here hangs off a `DungeonMap` instance: dimensions, the cells, the exploration memory
// (`tried`), the search scratch, and the map's identity. `Bind` is the only way to change the map,
// and it reallocates ONLY when the grid array reference or its dimensions change -- the same signal
// the window uses. A world change therefore cannot inherit another map's walls, and a map too large
// to cache is refused by name rather than allocating a gigabyte off a varint.

using System;

namespace Drelay.Bootstrap
{
    /// <summary>
    /// One dungeon's walkability map, filled from the frames the adapter already reads, plus the
    /// breadth-first search over it. No policy and no goal: see the file header.
    /// </summary>
    public sealed class DungeonMap
    {
        // --- The source codes, shared with the trace recorder -------------------------------
        //
        // `DodgeAdapter.RefreshGrid` classifies each cell once and hands the same byte to this map
        // and to `TraceRecorder`. Keeping the vocabulary in one place is what lets an offline replay
        // feed a recording into this class and trust the answer: the replay is not interpreting the
        // grid, it is replaying the adapter's own classification.

        public const byte SourceUnknown = 0;
        public const byte SourceCollision = 1;
        public const byte SourceNoWalk = 2;
        public const byte SourceFloor = 3;
        public const byte SourceOutOfMap = 4;

        // --- The five cell states ------------------------------------------------------------

        public const byte Unknown = 0;
        public const byte Floor = 1;
        public const byte Wall = 2;
        public const byte ProvisionalWall = 3;

        /// <summary>
        /// A cell the streamer has had its chance to paint and did not: the character has been
        /// within <see cref="SettleRadius"/> cells of it for <see cref="SettleFrames"/> frames and it
        /// is still <see cref="Unknown"/> or <see cref="ProvisionalWall"/>.
        ///
        /// THIS IS THE INFESTED CELLAR'S SPAWN ROOM. Its walls are VOID: either no tile at all
        /// (`Unknown`, indistinguishable from an area the streamer has not reached) or a `NoWalk`
        /// placeholder. The map could not tell them from an unexplored opening, so every wall cell
        /// stayed a frontier or a boundary and the character touched the whole room. A cell that has
        /// been beside the character for a second and a half without becoming floor is not an
        /// opening; it is a wall, and walking to it again is the same experiment again.
        ///
        /// IT IS NOT <see cref="Wall"/>, AND THAT DISTINCTION IS DELIBERATE. A settlement is an
        /// inference from absence, not the server's own answer, so a later FLOOR observation still
        /// overrides it (a slow `GmTiles` burst can arrive after the streamer looked dead). A hard
        /// wall stays a hard wall; a settled void is only "do not spend another walk on it".
        /// </summary>
        public const byte Settled = 4;

        /// <summary>
        /// How near, in cells, the character must have been for a cell to count as streamer-settled.
        ///
        /// IT IS DELIBERATELY SMALLER THAN THE STREAMER'S OWN REVEAL. A cell inside this disc has
        /// had the same proximity the streamer uses, so "still unpainted" is the map's answer; a
        /// larger disc would stamp real corridor cells that the reveal radius has not reached yet,
        /// and the settlement would wall off the corridor the character is walking down. The
        /// offline fixtures reveal within three cells, and measured door conversions happen at the
        /// cell beside the character, so two is the honest radius.
        /// </summary>
        public const int SettleRadius = 2;

        /// <summary>
        /// Frames a cell must survive near the character before it is settled. The measured
        /// placeholder-to-floor delay is up to 70 frames (`DUNGEON-SOLVER.md` section 8.1), so 90
        /// leaves a margin for the streamer and still ends the sweep within a second and a half.
        /// </summary>
        public const int SettleFrames = 90;

        /// <summary>
        /// How much a frontier's distance to the goal counts against the path length to reach it.
        ///
        /// A FRONTIER IS CHOSEN TO MAKE THE WALK SHORT, WITH THE GOAL AS A NUDGE. Ranking by goal
        /// distance alone is what produced the operator's *"touch a wall at one end of the room and
        /// then crawl to the other side and then back"*: every wall cell of a void-walled spawn room
        /// is a frontier, the goal is outside the room, and the goal-nearest frontier is often the
        /// opposite end -- so the character crosses the room, touches it, and the next nearest is
        /// behind it again. A quarter of a cell of goal distance per cell of path is enough to
        /// prefer the boss side when two edges are equally near, and not enough to pay a
        /// cross-room walk for (four cells of detour can buy one cell of goal progress).
        /// </summary>
        public const float FrontierGoalWeight = 0.25f;

        /// <summary>
        /// The largest map this will keep a cache for, in cells. A dungeon is 1 024 x 1 024 (1.05 M,
        /// about 30 MB with the search arrays and the settle stamps); a realm is 2 698 x 2 634
        /// (7.1 M, 90 MB) and the realm walk does not need this module. The refusal is in
        /// <see cref="Reason"/>, so a run can tell it from "the map is empty".
        /// </summary>
        public const int MaxCells = 2000000;

        public int Width { get; private set; }
        public int Height { get; private set; }

        /// <summary>True when a valid cache is bound and the search arrays exist.</summary>
        public bool Available { get; private set; }

        /// <summary>Why the cache is unavailable, or "ready". One short line for the report.</summary>
        public string Reason { get; private set; } = "not bound";

        /// <summary>
        /// Bumped on every observation that changes a cell. It is the "the map grew" signal: the
        /// solver uses it to tell a frontier that revealed something from one that did not, without
        /// diffing a million cells.
        /// </summary>
        public long Version { get; private set; }

        public long FloorCells { get; private set; }
        public long WallCells { get; private set; }
        public long ProvisionalCells { get; private set; }
        public long SettledCells { get; private set; }

        private object _key;
        private byte[] _cells;
        private byte[] _tried;
        private byte[] _seen;
        private byte _seenGeneration;
        private int[] _parent;
        private int[] _depth;
        private int[] _queue;
        private int[] _path = new int[0];

        /// <summary>
        /// The frame each cell was first within <see cref="SettleRadius"/> of the character, or 0.
        /// The stamp is what makes "the character has been near it" a measurement rather than a
        /// guess: a cell stamped at frame N is settled at N + <see cref="SettleFrames"/> if it is
        /// still unpainted, whether or not the character is still standing beside it.
        /// </summary>
        private int[] _nearFrame;

        /// <summary>
        /// Cells stamped but not yet settled, oldest first. Kept as a list rather than a full scan
        /// because the map is up to a million cells and this runs on the frame path. A cell is
        /// appended once per lifetime (its first near observation); an upgrade to floor or wall
        /// makes the pending entry a no-op when it is drained.
        /// </summary>
        private int[] _pending = new int[0];
        private int _pendingHead;
        private int _pendingCount;

        // --- The optimistic search's scratch -------------------------------------------------
        //
        // `_blocked` is the mouse's memory of a wall it has bumped into: a provisional cell the
        // character walked up to and the tile did NOT convert. It is separate from `_cells` because
        // a `NoWalk` cell is still provisional -- the streamer may paint it floor later, and
        // `Observe` clears the block when it does. The g/stamp arrays and the binary heap are the
        // A* over Floor + provisional cells; see `SearchOptimistic`.
        private byte[] _blocked;
        private int[] _g;
        private int[] _gStamp;
        private int _searchStamp;
        private int[] _heapNode;
        private int[] _heapCost;
        private int[] _heapScore;
        private int _heapCount;

        /// <summary>
        /// Floor cells the last EXACT search reached. The optimistic search uses the complement as
        /// the doorway signal: a provisional wall with disconnected floor on its far side is much
        /// more likely to be a doorway than a solid wall. This is <see cref="Search"/>'s answer kept
        /// across the optimistic search, which has its own generation.
        /// </summary>
        private int[] _reachable;
        private int _reachableGeneration;

        /// <summary>Nodes in <see cref="_path"/> after the last <see cref="BuildPath"/>, player first.</summary>
        public int PathCount { get; private set; }

        /// <summary>
        /// Reachable floor cells that touch a <see cref="ProvisionalWall"/>, collected by the last
        /// search. THESE ARE THE DUNGEON'S DOORWAYS-AS-PLACEHOLDERS: a room whose whole boundary is
        /// `NoWalk` has no unknown neighbour at all, so the hard-frontier test finds nothing and the
        /// map looks finished. The boundary cells are where a streamer is about to turn a doorway
        /// into floor, and the solver walks them in order.
        /// </summary>
        private int[] _boundary = new int[BoundaryCapacity];

        /// <summary>How many entries of <see cref="_boundary"/> the last search filled.</summary>
        public int BoundaryCount { get; private set; }

        /// <summary>Boundary candidates kept per search. A room has tens; a corridor mouth has one.</summary>
        public const int BoundaryCapacity = 2048;

        // ===================================================================================
        // Binding
        // ===================================================================================

        /// <summary>
        /// Binds the cache to a map. The identity is the collision grid's ARRAY REFERENCE plus its
        /// dimensions, exactly what `DodgeAdapter` uses to decide that the window is stale: a new
        /// `byte[,]` is a new world (`World.ClearWorld` allocates one), and a route from the old
        /// world would be a route through another map's walls.
        ///
        /// Returns true when a cache was (re)allocated. False means either "already this map" or
        /// "refused"; <see cref="Available"/> and <see cref="Reason"/> name which.
        /// </summary>
        public bool Bind(object key, int width, int height)
        {
            if (key == null || width <= 0 || height <= 0)
            {
                Refuse("no collision grid");
                return false;
            }
            if (Available && ReferenceEquals(key, _key) && width == Width && height == Height)
            {
                return false;
            }

            long area = (long)width * height;
            if (area > MaxCells || area > int.MaxValue)
            {
                Refuse(width + "x" + height + " is " + area + " cells, above the " + MaxCells
                       + "-cell cap");
                return false;
            }

            Width = width;
            Height = height;
            _key = key;
            int cells = (int)area;
            _cells = new byte[cells];
            _tried = new byte[cells];
            _seen = new byte[cells];
            _parent = new int[cells];
            _depth = new int[cells];
            _blocked = new byte[cells];
            _nearFrame = new int[cells];
            _g = new int[cells];
            _gStamp = new int[cells];
            _reachable = new int[cells];
            _reachableGeneration = 0;
            _pending = new int[4096];
            _pendingHead = 0;
            _pendingCount = 0;
            // The optimistic search can push a node more than once (a cheaper route found later);
            // four entries per expanded node is generous and bounds the heap at the budget's order.
            int heap = Math.Min(cells, DungeonSolver.PlanNodeBudget * 4);
            _heapNode = new int[heap];
            _heapCost = new int[heap];
            _heapScore = new int[heap];
            _heapCount = 0;
            // The queue is bounded by the node budget, not by the map: a search that expands more
            // than the budget stops with the best frontier it found, and a queue the size of the
            // map would be another 8 MB at the cap for no benefit.
            _queue = new int[Math.Min(cells, DungeonSolver.PlanNodeBudget)];
            _seenGeneration = 0;
            _path = new int[0];
            PathCount = 0;
            BoundaryCount = 0;
            FloorCells = 0;
            WallCells = 0;
            ProvisionalCells = 0;
            SettledCells = 0;
            Version = 1;
            Available = true;
            Reason = "ready";
            return true;
        }

        /// <summary>Forgets all knowledge but keeps the allocation. Used on a restart or in a test.</summary>
        public void ClearKnowledge()
        {
            if (!Available)
            {
                return;
            }
            Array.Clear(_cells, 0, _cells.Length);
            Array.Clear(_tried, 0, _tried.Length);
            if (_blocked != null)
            {
                Array.Clear(_blocked, 0, _blocked.Length);
            }
            if (_nearFrame != null)
            {
                Array.Clear(_nearFrame, 0, _nearFrame.Length);
            }
            _pendingHead = 0;
            _pendingCount = 0;
            PathCount = 0;
            BoundaryCount = 0;
            FloorCells = 0;
            WallCells = 0;
            ProvisionalCells = 0;
            SettledCells = 0;
            Version++;
        }

        /// <summary>Drops the map completely. The next <see cref="Bind"/> reallocates.</summary>
        public void Reset()
        {
            Available = false;
            _key = null;
            _cells = null;
            _tried = null;
            _seen = null;
            _parent = null;
            _depth = null;
            _queue = null;
            _blocked = null;
            _nearFrame = null;
            _pending = new int[0];
            _pendingHead = 0;
            _pendingCount = 0;
            _g = null;
            _gStamp = null;
            _heapNode = null;
            _heapCost = null;
            _heapScore = null;
            _heapCount = 0;
            _reachable = null;
            _path = new int[0];
            PathCount = 0;
            BoundaryCount = 0;
            Width = 0;
            Height = 0;
            FloorCells = 0;
            WallCells = 0;
            ProvisionalCells = 0;
            SettledCells = 0;
            Version = 0;
            Reason = "not bound";
        }

        private void Refuse(string reason)
        {
            Available = false;
            _key = null;
            _cells = null;
            _tried = null;
            _seen = null;
            _parent = null;
            _depth = null;
            _queue = null;
            _blocked = null;
            _nearFrame = null;
            _pending = new int[0];
            _pendingHead = 0;
            _pendingCount = 0;
            _g = null;
            _gStamp = null;
            _heapNode = null;
            _heapCost = null;
            _heapScore = null;
            _heapCount = 0;
            _reachable = null;
            _path = new int[0];
            PathCount = 0;
            BoundaryCount = 0;
            FloorCells = 0;
            WallCells = 0;
            ProvisionalCells = 0;
            SettledCells = 0;
            Reason = reason;
        }

        // ===================================================================================
        // Observation
        // ===================================================================================

        public bool Inside(int x, int y)
        {
            return x >= 0 && y >= 0 && x < Width && y < Height;
        }

        /// <summary>The cell's state, or <see cref="Unknown"/> outside the map.</summary>
        public byte KindAt(int x, int y)
        {
            if (!Available || x < 0 || y < 0 || x >= Width || y >= Height)
            {
                return Unknown;
            }
            return _cells[(y * Width) + x];
        }

        public byte KindAt(int index)
        {
            if (!Available || index < 0 || index >= _cells.Length)
            {
                return Unknown;
            }
            return _cells[index];
        }

        public bool IsFloor(int x, int y)
        {
            return KindAt(x, y) == Floor;
        }

        /// <summary>
        /// One cell the adapter has just classified. The precedence is the whole dungeon rule:
        ///
        ///   * FLOOR is final. The streamer does not turn a walkable tile into a wall, and a
        ///     knockback that reads a gap in the window must not erase the map;
        ///   * a nonzero collision byte (or outside the map) is a PERMANENT wall, and it upgrades a
        ///     provisional `NoWalk` wall because it is the server's own answer;
        ///   * a `NoWalk` tile is a PROVISIONAL wall: it can be overridden by a later floor tile,
        ///     which is the 70-frame placeholder measured in River Maze;
        ///   * an absent tile (`SourceUnknown`) is NO INFORMATION: it never changes a cell. It is
        ///     what a frontier is made of, not what a wall is made of.
        /// </summary>
        public void Observe(int x, int y, byte source)
        {
            if (!Available || x < 0 || y < 0 || x >= Width || y >= Height)
            {
                return;
            }
            int index = (y * Width) + x;
            if (source == SourceFloor && _blocked != null)
            {
                // THE TILE ARRIVED AFTER ALL. A blocked provisional wall is the mouse's memory of a
                // bump; a real floor observation is newer evidence and clears it.
                _blocked[index] = 0;
            }
            byte prior = _cells[index];
            if (prior == Floor || prior == Wall)
            {
                // FLOOR IS FINAL AND SO IS A HARD WALL. The streamer does not turn a walkable tile
                // into a wall, and the server's nonzero collision byte does not turn back into
                // floor. Only the provisional `NoWalk` state may be upgraded by a later tile.
                return;
            }

            byte next;
            switch (source)
            {
                case SourceFloor:
                    next = Floor;
                    break;
                case SourceCollision:
                case SourceOutOfMap:
                    next = Wall;
                    break;
                case SourceNoWalk:
                    // A SETTLED CELL HAS ALREADY ANSWERED THIS QUESTION. Re-reading the same
                    // `NoWalk` placeholder must not reopen it, or a solid wall would be settled,
                    // reopened and probed again for ever. Only a FLOOR observation -- the streamer
                    // changing its answer -- overrides a settlement.
                    next = prior == Settled ? Settled : ProvisionalWall;
                    break;
                default:
                    return;
            }
            if (next == prior)
            {
                return;
            }

            AdjustCounts(prior, next);
            _cells[index] = next;
            Version++;
        }

        private void AdjustCounts(byte prior, byte next)
        {
            if (prior == Floor) { FloorCells--; }
            else if (prior == Wall) { WallCells--; }
            else if (prior == ProvisionalWall) { ProvisionalCells--; }
            else if (prior == Settled) { SettledCells--; }

            if (next == Floor) { FloorCells++; }
            else if (next == Wall) { WallCells++; }
            else if (next == ProvisionalWall) { ProvisionalCells++; }
            else if (next == Settled) { SettledCells++; }
        }

        /// <summary>
        /// Records that the character is near a cell, and settles the cells that have had their
        /// chance. THIS IS THE VOID-WALL RULE: a cell the character has been within
        /// <see cref="SettleRadius"/> of for <see cref="SettleFrames"/> and which is still unpainted
        /// (or still a `NoWalk` placeholder) is not an unexplored opening -- it is a wall, and the
        /// solver must stop walking to it.
        ///
        /// WHY THIS IS NOT JUST A LONGER DWELL. A dwell only prunes the cell the character happened
        /// to stand on; the Infested Cellar's spawn room therefore cost one walk and one dwell per
        /// wall cell, and the goal-distance frontier order made it cross the room between them. A
        /// proximity stamp prunes everything the character has passed, keeps the character moving,
        /// and lets the frontier behind it resolve while it walks the next stretch. One perimeter
        /// pass instead of one probe per cell.
        ///
        /// The stamp is recorded on the FIRST near frame and settles at first-near + frames; it does
        /// not require the character to stay, because tile delivery does not either -- the streamer
        /// delivers around the character and a `GmTiles` burst that is late still lands.
        /// </summary>
        public void SettleNear(float x, float y, long frame)
        {
            if (!Available || _cells == null || _nearFrame == null)
            {
                return;
            }
            if (float.IsNaN(x) || float.IsNaN(y) || float.IsInfinity(x) || float.IsInfinity(y))
            {
                return;
            }
            DrainSettled(frame);
            int cx = (int)x;
            int cy = (int)y;
            int radius = SettleRadius;
            for (int dy = -radius; dy <= radius; dy++)
            {
                int ny = cy + dy;
                if (ny < 0 || ny >= Height)
                {
                    continue;
                }
                for (int dx = -radius; dx <= radius; dx++)
                {
                    if ((dx * dx) + (dy * dy) > radius * radius)
                    {
                        continue;
                    }
                    int nx = cx + dx;
                    if (nx < 0 || nx >= Width)
                    {
                        continue;
                    }
                    int i = (ny * Width) + nx;
                    byte kind = _cells[i];
                    if (kind != Unknown && kind != ProvisionalWall)
                    {
                        // Floor, a hard wall and a settled void are not waiting on the streamer.
                        _nearFrame[i] = 0;
                        continue;
                    }
                    if (_nearFrame[i] == 0)
                    {
                        _nearFrame[i] = frame <= 0
                            ? 1
                            : (frame >= int.MaxValue ? int.MaxValue - 1 : (int)frame);
                        EnqueuePending(i);
                    }
                }
            }
        }

        /// <summary>
        /// Settles every stamped cell whose settle time has arrived. The list is appended in frame
        /// order, so the head is always the oldest and the drain can stop at the first live stamp.
        /// </summary>
        private void DrainSettled(long frame)
        {
            while (_pendingHead < _pendingCount)
            {
                int index = _pending[_pendingHead];
                int stamp = _nearFrame[index];
                if (stamp == 0)
                {
                    _pendingHead++;
                    continue;
                }
                if (frame - stamp < SettleFrames)
                {
                    break;
                }
                _pendingHead++;
                byte kind = _cells[index];
                if (kind == Unknown || kind == ProvisionalWall)
                {
                    SetSettled(index);
                }
            }
            if (_pendingHead >= _pendingCount)
            {
                _pendingHead = 0;
                _pendingCount = 0;
            }
        }

        private void EnqueuePending(int index)
        {
            if (_pendingCount == _pending.Length)
            {
                GrowPending();
            }
            _pending[_pendingCount++] = index;
        }

        private void GrowPending()
        {
            int live = _pendingCount - _pendingHead;
            int length = _pending.Length == 0 ? 4096 : _pending.Length * 2;
            int[] grown = new int[length];
            if (live > 0)
            {
                Array.Copy(_pending, _pendingHead, grown, 0, live);
            }
            _pending = grown;
            _pendingHead = 0;
            _pendingCount = live;
        }

        private void SetSettled(int index)
        {
            byte prior = _cells[index];
            if (prior != Unknown && prior != ProvisionalWall)
            {
                return;
            }
            AdjustCounts(prior, Settled);
            _cells[index] = Settled;
            Version++;
        }
        /// <summary>
        /// Marks a frontier as walked and dry. This is the exploration memory and the whole reason a
        /// dead end costs one visit: a tried frontier is never chosen again, so the next choice is
        /// the nearest untried one -- which, from a dead end, is the way back to the junction.
        /// </summary>
        public void MarkTried(int index)
        {
            if (!Available || index < 0 || index >= _tried.Length)
            {
                return;
            }
            _tried[index] = 1;
        }

        public bool IsTried(int index)
        {
            return !Available || index < 0 || index >= _tried.Length || _tried[index] != 0;
        }

        /// <summary>
        /// Spends the boundary cells in a square around a failed probe. Only cells that are still
        /// boundaries (floor beside a provisional wall) are marked, so a hard frontier or a future
        /// doorway revealed elsewhere is not suppressed. Used for boundary probes only: a hard
        /// frontier is a single, specific hole and is spent on its own.
        /// </summary>
        public void MarkTriedAround(int index, int radius)
        {
            if (!Available || index < 0 || index >= _cells.Length)
            {
                return;
            }
            int x = index % Width;
            int y = index / Width;
            for (int dy = -radius; dy <= radius; dy++)
            {
                int ny = y + dy;
                if (ny < 0 || ny >= Height)
                {
                    continue;
                }
                for (int dx = -radius; dx <= radius; dx++)
                {
                    int nx = x + dx;
                    if (nx < 0 || nx >= Width)
                    {
                        continue;
                    }
                    int n = (ny * Width) + nx;
                    if (HasProvisionalNeighbour(n))
                    {
                        _tried[n] = 1;
                    }
                }
            }
        }

        /// <summary>
        /// The mouse's memory of a wall it has bumped into: a provisional cell the solver walked up
        /// to and the streamer did not turn into floor. The optimistic search treats it as solid;
        /// a later floor observation clears it in <see cref="Observe"/>.
        /// </summary>
        public void MarkBlocked(int index)
        {
            if (!Available || _blocked == null || index < 0 || index >= _blocked.Length)
            {
                return;
            }
            _blocked[index] = 1;
        }

        public bool IsBlocked(int index)
        {
            return Available && _blocked != null && index >= 0 && index < _blocked.Length
                   && _blocked[index] != 0;
        }

        /// <summary>
        /// Blocks a provisional wall and its provisional neighbours. A wall that did not convert
        /// under a full dwell is a wall segment, not a single cell; testing the cell next to it is
        /// the same experiment again. Only provisional cells are blocked, so real floor and
        /// collision are untouched, and a later `Observe(Floor)` clears a block.
        /// </summary>
        public void MarkBlockedAround(int index, int radius)
        {
            if (!Available || _blocked == null || index < 0 || index >= _blocked.Length)
            {
                return;
            }
            int x = index % Width;
            int y = index / Width;
            for (int dy = -radius; dy <= radius; dy++)
            {
                int ny = y + dy;
                if (ny < 0 || ny >= Height)
                {
                    continue;
                }
                for (int dx = -radius; dx <= radius; dx++)
                {
                    int nx = x + dx;
                    if (nx < 0 || nx >= Width)
                    {
                        continue;
                    }
                    int n = (ny * Width) + nx;
                    if (_cells[n] == ProvisionalWall)
                    {
                        _blocked[n] = 1;
                    }
                }
            }
        }

        /// <summary>
        /// The goal-directed optimistic search: A* over FLOOR cells plus PROVISIONAL `NoWalk`
        /// cells, where a provisional cell costs `ProvisionalCost` instead of being impassable.
        ///
        /// THIS IS THE DIFFERENCE BETWEEN A MOUSE AND A WALL SWEEP. The exact search in
        /// <see cref="Search"/> can only answer "is there a way over floor?", and in a streaming
        /// dungeon the answer before a doorway resolves is no -- so the solver used to probe the
        /// whole boundary. This search assumes the placeholder MIGHT be a doorway, walks the
        /// shortest route toward the boss, and returns the FIRST provisional cell on that route
        /// together with the floor cell just before it. The character walks to that floor cell and
        /// waits; if the tile converts, the route opens; if it does not, the caller marks the cell
        /// blocked and the route is recomputed around it. That is exactly the loop a mouse runs.
        ///
        /// Hard walls and unknown cells are never traversed. Only a `NoWalk` placeholder is
        /// optimistic, because that is the state the streamer uses for a cell it has not painted.
        /// </summary>
        public bool SearchOptimistic(int startX, int startY, float goalX, float goalY,
                                     int nodeBudget, out int approach, out int wall)
        {
            approach = -1;
            wall = -1;
            if (!Available || _cells == null || _heapNode == null)
            {
                return false;
            }
            if (startX < 0 || startY < 0 || startX >= Width || startY >= Height)
            {
                return false;
            }
            int start = (startY * Width) + startX;
            if (_cells[start] != Floor)
            {
                return false;
            }

            _searchStamp++;
            if (_searchStamp == int.MaxValue)
            {
                Array.Clear(_gStamp, 0, _gStamp.Length);
                _searchStamp = 1;
            }
            int stamp = _searchStamp;
            _heapCount = 0;

            int goalCellX = (int)goalX;
            int goalCellY = (int)goalY;
            bool goalInside = goalCellX >= 0 && goalCellY >= 0
                              && goalCellX < Width && goalCellY < Height;
            int goalIndex = goalInside ? (goalCellY * Width) + goalCellX : -1;

            _seenGeneration++;
            if (_seenGeneration == 0)
            {
                Array.Clear(_seen, 0, _seen.Length);
                _seenGeneration = 1;
            }

            _g[start] = 0;
            _gStamp[start] = stamp;
            _parent[start] = -1;
            _depth[start] = 0;
            _seen[start] = _seenGeneration;
            HeapPush(start, 0, Heuristic(startX, startY, goalX, goalY));

            int best = start;
            float bestDistance = DistanceSquared(start, goalX, goalY);
            int bestCost = 0;
            int expanded = 0;
            int budget = nodeBudget < 0 ? 0 : nodeBudget;

            while (_heapCount > 0 && expanded < budget)
            {
                int cost;
                int node;
                if (!HeapPop(out node, out cost))
                {
                    continue;
                }
                if (_gStamp[node] != stamp || cost != _g[node])
                {
                    continue;   // a stale entry from before a cheaper route was found
                }
                expanded++;
                float d2 = DistanceSquared(node, goalX, goalY);
                if (d2 < bestDistance || (d2 == bestDistance && cost < bestCost))
                {
                    bestDistance = d2;
                    bestCost = cost;
                    best = node;
                }
                if (node == goalIndex && goalInside)
                {
                    best = node;
                    break;
                }

                int cx = node % Width;
                int cy = node / Width;
                for (int d = 0; d < 4; d++)
                {
                    int nx;
                    int ny;
                    if (d == 0) { nx = cx + 1; ny = cy; }
                    else if (d == 1) { nx = cx - 1; ny = cy; }
                    else if (d == 2) { nx = cx; ny = cy + 1; }
                    else { nx = cx; ny = cy - 1; }
                    if (nx < 0 || ny < 0 || nx >= Width || ny >= Height)
                    {
                        continue;
                    }
                    int n = (ny * Width) + nx;
                    byte kind = _cells[n];
                    int step;
                    if (kind == Floor)
                    {
                        step = 1;
                    }
                    else if (kind == ProvisionalWall && !IsBlocked(n))
                    {
                        // THE DOORWAY SIGNAL. A provisional wall with disconnected FLOOR on its
                        // far side is a doorway with the next corridor already visible through it;
                        // a provisional wall with no floor beyond is a solid wall. Preferring the
                        // first at cost 2 over the second at 40 is what stops a spawn room from
                        // being tested wall-cell by wall-cell before the exit is found.
                        step = HasUnreachableFloorNeighbour(n) ? DoorwayCost : ProvisionalCost;
                    }
                    else
                    {
                        continue;
                    }
                    int next = cost + step;
                    if (_gStamp[n] != stamp || next < _g[n])
                    {
                        _gStamp[n] = stamp;
                        _g[n] = next;
                        _parent[n] = node;
                        _depth[n] = _depth[node] + 1;
                        _seen[n] = _seenGeneration;
                        HeapPush(n, next, next + Heuristic(nx, ny, goalX, goalY));
                    }
                }
            }

            if (best < 0)
            {
                return false;
            }
            int count = BuildPath(best);
            if (count <= 0)
            {
                return false;
            }
            // The first non-floor node on the route is the wall to test; the floor node before it
            // is where the character can stand and let the streamer paint.
            for (int i = 1; i < count; i++)
            {
                int node = _path[i];
                if (_cells[node] != Floor)
                {
                    approach = _path[i - 1];
                    wall = node;
                    return true;
                }
            }
            return false;
        }

        /// <summary>
        /// A `NoWalk` placeholder is worth trying, but at a high price: the search should follow
        /// known floor around a wall when a detour exists, and only cut through the placeholder when
        /// the detour is much longer. That keeps the optimistic route a mouse's plan rather than a
        /// wall-cutting shortcut, and each wall it does test is a real doorway candidate.
        /// </summary>
        public const int ProvisionalCost = 40;

        /// <summary>
        /// A provisional cell with disconnected floor on its far side. It is almost certainly the
        /// doorway the room is looking for, so the optimistic search should take it without first
        /// testing the solid wall next to it.
        /// </summary>
        public const int DoorwayCost = 2;

        /// <summary>True when the last exact search reached this cell.</summary>
        public bool IsReachable(int index)
        {
            return Available && _reachable != null && index >= 0 && index < _reachable.Length
                   && _reachable[index] == _reachableGeneration;
        }

        /// <summary>
        /// True when a 4-neighbour is FLOOR that the exact search did not reach. From the inside of
        /// a room that is the corridor on the far side of a doorway placeholder; from solid rock it
        /// is false.
        /// </summary>
        public bool HasUnreachableFloorNeighbour(int index)
        {
            if (!Available || index < 0 || index >= _cells.Length)
            {
                return false;
            }
            int x = index % Width;
            int y = index / Width;
            if (x + 1 < Width && _cells[index + 1] == Floor && !IsReachable(index + 1)) { return true; }
            if (x > 0 && _cells[index - 1] == Floor && !IsReachable(index - 1)) { return true; }
            if (y + 1 < Height && _cells[index + Width] == Floor && !IsReachable(index + Width)) { return true; }
            if (y > 0 && _cells[index - Width] == Floor && !IsReachable(index - Width)) { return true; }
            return false;
        }

        private int Heuristic(int x, int y, float goalX, float goalY)
        {
            return Math.Abs(x - (int)goalX) + Math.Abs(y - (int)goalY);
        }

        private void HeapPush(int node, int cost, int score)
        {
            if (_heapCount >= _heapNode.Length)
            {
                return;
            }
            int i = _heapCount++;
            _heapNode[i] = node;
            _heapCost[i] = cost;
            _heapScore[i] = score;
            while (i > 0)
            {
                int parent = (i - 1) >> 1;
                if (_heapScore[parent] <= _heapScore[i])
                {
                    break;
                }
                SwapHeap(parent, i);
                i = parent;
            }
        }

        private bool HeapPop(out int node, out int cost)
        {
            node = -1;
            cost = 0;
            if (_heapCount <= 0)
            {
                return false;
            }
            node = _heapNode[0];
            cost = _heapCost[0];
            _heapCount--;
            if (_heapCount > 0)
            {
                _heapNode[0] = _heapNode[_heapCount];
                _heapCost[0] = _heapCost[_heapCount];
                _heapScore[0] = _heapScore[_heapCount];
                int i = 0;
                while (true)
                {
                    int left = (i << 1) + 1;
                    if (left >= _heapCount)
                    {
                        break;
                    }
                    int right = left + 1;
                    int small = right < _heapCount && _heapScore[right] < _heapScore[left]
                        ? right : left;
                    if (_heapScore[i] <= _heapScore[small])
                    {
                        break;
                    }
                    SwapHeap(i, small);
                    i = small;
                }
            }
            return true;
        }

        private void SwapHeap(int a, int b)
        {
            int node = _heapNode[a]; _heapNode[a] = _heapNode[b]; _heapNode[b] = node;
            int cost = _heapCost[a]; _heapCost[a] = _heapCost[b]; _heapCost[b] = cost;
            int score = _heapScore[a]; _heapScore[a] = _heapScore[b]; _heapScore[b] = score;
        }

        /// <summary>True when this floor cell has a 4-neighbour that has never been painted.</summary>
        public bool HasUnknownNeighbour(int index)
        {
            if (!Available || index < 0 || index >= _cells.Length || _cells[index] != Floor)
            {
                return false;
            }
            int x = index % Width;
            int y = index / Width;
            if (x + 1 < Width && _cells[index + 1] == Unknown) { return true; }
            if (x > 0 && _cells[index - 1] == Unknown) { return true; }
            if (y + 1 < Height && _cells[index + Width] == Unknown) { return true; }
            if (y > 0 && _cells[index - Width] == Unknown) { return true; }
            return false;
        }

        /// <summary>
        /// True when this floor cell has a 4-neighbour that is a PROVISIONAL wall (`NoWalk`). That
        /// is not a frontier -- the map has been painted there -- but it is a doorway that may be a
        /// placeholder. See <see cref="_boundary"/>.
        /// </summary>
        public bool HasProvisionalNeighbour(int index)
        {
            if (!Available || index < 0 || index >= _cells.Length || _cells[index] != Floor)
            {
                return false;
            }
            int x = index % Width;
            int y = index / Width;
            if (x + 1 < Width && _cells[index + 1] == ProvisionalWall) { return true; }
            if (x > 0 && _cells[index - 1] == ProvisionalWall) { return true; }
            if (y + 1 < Height && _cells[index + Width] == ProvisionalWall) { return true; }
            if (y > 0 && _cells[index - Width] == ProvisionalWall) { return true; }
            return false;
        }

        /// <summary>One reachable boundary cell collected by the last search.</summary>
        public int BoundaryAt(int index)
        {
            if (index < 0 || index >= BoundaryCount)
            {
                return -1;
            }
            return _boundary[index];
        }

        /// <summary>True when the last search reached this cell.</summary>
        public bool WasReached(int index)
        {
            return Available && index >= 0 && index < _seen.Length
                   && _seen[index] == _seenGeneration;
        }

        /// <summary>
        /// The number of floor cells that touch a provisional wall and have not been spent. A scan,
        /// paid once per report; it is the number that says whether a sealed-looking room still has
        /// doorways to try.
        /// </summary>
        public long EdgeCount()
        {
            if (!Available)
            {
                return 0;
            }
            long count = 0;
            for (int i = 0; i < _cells.Length; i++)
            {
                if (_tried[i] == 0 && HasProvisionalNeighbour(i))
                {
                    count++;
                }
            }
            return count;
        }

        /// <summary>
        /// The number of cells this map would be willing to walk to next: a floor cell with an
        /// unpainted neighbour that has not already been spent. It is a scan, paid once per report.
        /// </summary>
        public long FrontierCount()
        {
            if (!Available)
            {
                return 0;
            }
            long count = 0;
            for (int i = 0; i < _cells.Length; i++)
            {
                if (_tried[i] == 0 && HasUnknownNeighbour(i))
                {
                    count++;
                }
            }
            return count;
        }

        // ===================================================================================
        // Search
        // ===================================================================================

        /// <summary>What one breadth-first walk found. All indices are into the map's arrays.</summary>
        public struct SearchResult
        {
            /// <summary>True when the search actually started (the player's cell is known floor).</summary>
            public bool Started;

            /// <summary>The goal's own cell, when it is known floor and the walk reached it; else -1.</summary>
            public int GoalNode;

            /// <summary>The untried frontier nearest by path length; -1 when there is none.</summary>
            public int FrontierNode;

            /// <summary>Path length in cells to <see cref="FrontierNode"/>.</summary>
            public int FrontierDepth;

            /// <summary>The reachable floor cell nearest the goal, whether or not it is a frontier.</summary>
            public int NearestGoalNode;

            /// <summary>Squared distance in cells from <see cref="NearestGoalNode"/> to the goal point.</summary>
            public float NearestGoalSquared;

            /// <summary>Floor cells this walk expanded.</summary>
            public int Visited;

            /// <summary>True when <see cref="DungeonSolver.PlanNodeBudget"/> stopped the walk early.</summary>
            public bool BudgetHit;
        }

        /// <summary>
        /// One breadth-first walk from the player over known FLOOR cells. It answers the three
        /// questions in the file header in a single pass, because a dungeon asks all three every
        /// time the map grows and a second pass would double the frame cost.
        ///
        /// It is a breadth-first walk and not an A*: the map is uniform-cost, the search is bounded
        /// by a node budget, and the frontier's answer is "nearest by path length", which is the
        /// depth BFS gives for free. A tie between two frontiers is broken by distance to the goal,
        /// so exploring toward the boss costs nothing when the distances are equal.
        /// </summary>
        public SearchResult Search(int startX, int startY, float goalX, float goalY, int nodeBudget)
        {
            SearchResult result = default(SearchResult);
            result.GoalNode = -1;
            result.FrontierNode = -1;
            result.NearestGoalNode = -1;
            result.NearestGoalSquared = float.MaxValue;
            if (!Available || _cells == null || _queue == null)
            {
                return result;
            }
            if (startX < 0 || startY < 0 || startX >= Width || startY >= Height)
            {
                return result;
            }
            int start = (startY * Width) + startX;
            if (_cells[start] != Floor)
            {
                return result;
            }
            result.Started = true;

            _seenGeneration++;
            if (_seenGeneration == 0)
            {
                Array.Clear(_seen, 0, _seen.Length);
                _seenGeneration = 1;
            }
            _reachableGeneration++;
            if (_reachableGeneration == int.MaxValue)
            {
                Array.Clear(_reachable, 0, _reachable.Length);
                _reachableGeneration = 1;
            }
            int reachableStamp = _reachableGeneration;

            int goalCellX = (int)goalX;
            int goalCellY = (int)goalY;
            int goalIndex = -1;
            if (goalCellX >= 0 && goalCellY >= 0 && goalCellX < Width && goalCellY < Height)
            {
                int candidate = (goalCellY * Width) + goalCellX;
                if (_cells[candidate] == Floor)
                {
                    goalIndex = candidate;
                }
            }

            int head = 0;
            int tail = 0;
            _queue[tail++] = start;
            _seen[start] = _seenGeneration;
            _reachable[start] = reachableStamp;
            _parent[start] = -1;
            _depth[start] = 0;

            float bestScore = float.MaxValue;
            float bestGoal2 = float.MaxValue;
            int budget = nodeBudget < 0 ? 0 : nodeBudget;
            BoundaryCount = 0;

            while (head < tail)
            {
                if (result.Visited >= budget)
                {
                    result.BudgetHit = true;
                    break;
                }
                int current = _queue[head++];
                result.Visited++;

                if (current == goalIndex)
                {
                    result.GoalNode = current;
                    break;
                }

                float d2 = DistanceSquared(current, goalX, goalY);
                if (d2 < result.NearestGoalSquared)
                {
                    result.NearestGoalSquared = d2;
                    result.NearestGoalNode = current;
                }

                if (_tried[current] == 0 && HasUnknownNeighbour(current))
                {
                    int depth = _depth[current];
                    // THE WALK IS SHORT; THE GOAL IS A TIE-BREAK. `depth` is the path length to
                    // this frontier -- the travel it costs -- and the goal distance is a small
                    // preference on top. Goal-distance-first was the fix for one 1 108-cell
                    // Infested Cellar component and the cause of the operator's cross-room wall
                    // sweep: every void wall cell is a frontier, so "nearest the boss" is an edge at
                    // one end of the room and the next one is at the other. See
                    // `FrontierGoalWeight` for the measurement and the arithmetic.
                    float goalDistance = (float)Math.Sqrt(d2);
                    float score = depth + (goalDistance * FrontierGoalWeight);
                    if (result.FrontierNode < 0 || score < bestScore
                        || (score == bestScore && d2 < bestGoal2))
                    {
                        bestScore = score;
                        bestGoal2 = d2;
                        result.FrontierNode = current;
                        result.FrontierDepth = depth;
                    }
                }
                if (_tried[current] == 0 && BoundaryCount < _boundary.Length
                    && HasProvisionalNeighbour(current))
                {
                    // A DOORWAY THAT IS STILL A PLACEHOLDER. It is not a hard frontier -- the map
                    // has been painted -- but it is the only kind of edge a sealed room has. The
                    // solver ranks these by whether a disconnected floor patch is on the other side
                    // (that is the exit corridor), which is why the candidate list is kept.
                    _boundary[BoundaryCount++] = current;
                }

                int cx = current % Width;
                int cy = current / Width;
                int nextDepth = _depth[current] + 1;
                for (int d = 0; d < 4; d++)
                {
                    int nx;
                    int ny;
                    if (d == 0) { nx = cx + 1; ny = cy; }
                    else if (d == 1) { nx = cx - 1; ny = cy; }
                    else if (d == 2) { nx = cx; ny = cy + 1; }
                    else { nx = cx; ny = cy - 1; }
                    if (nx < 0 || ny < 0 || nx >= Width || ny >= Height)
                    {
                        continue;
                    }
                    int n = (ny * Width) + nx;
                    if (_seen[n] == _seenGeneration || _cells[n] != Floor)
                    {
                        continue;
                    }
                    _seen[n] = _seenGeneration;
                    _reachable[n] = reachableStamp;
                    _parent[n] = current;
                    _depth[n] = nextDepth;
                    if (tail < _queue.Length)
                    {
                        _queue[tail++] = n;
                    }
                }
            }
            return result;
        }

        /// <summary>
        /// The parent chain to <paramref name="target"/>, player first, in the map's own reusable
        /// path buffer. Returns the node count, or 0 when the target was not reached by the last
        /// search or the chain is not a finite parent walk.
        ///
        /// THE BOUND IS THE MAP'S OWN SIZE. A parent chain in a breadth-first tree cannot loop, but
        /// `_parent` is a plain array and a stale entry from another generation is a plausible
        /// number; the bound turns a corrupt chain into "no path" rather than a spun frame.
        /// </summary>
        public int BuildPath(int target)
        {
            PathCount = 0;
            if (!Available || _cells == null || target < 0 || target >= _cells.Length)
            {
                return 0;
            }
            if (_seen[target] != _seenGeneration)
            {
                // THE TARGET WAS NOT REACHED BY THE LAST SEARCH. `_parent` is a plain array and a
                // stale entry from an earlier generation is a plausible number; building a route
                // from it would walk a path that was never computed.
                return 0;
            }
            int count = 0;
            for (int node = target; node >= 0 && count <= _cells.Length; node = _parent[node])
            {
                count++;
            }
            if (count <= 0 || count > _cells.Length)
            {
                return 0;
            }
            if (_path.Length < count)
            {
                // Grow once to the chain length; a route is re-used for its lifetime.
                _path = new int[count < 16 ? 16 : count];
            }
            int index = count - 1;
            for (int node = target; node >= 0 && index >= 0; node = _parent[node])
            {
                _path[index--] = node;
            }
            PathCount = count;
            return count;
        }

        /// <summary>One node of the path built by <see cref="BuildPath"/>, player first.</summary>
        public int PathNodeAt(int index)
        {
            if (index < 0 || index >= PathCount)
            {
                return -1;
            }
            return _path[index];
        }

        /// <summary>
        /// The breadth-first parent of a node from the last search, or -1 for the start. It is the
        /// "way in" to a committed frontier, which is what tells a frontier that OPENED (a floor
        /// neighbour other than the way in) from one that closed (only the way back).
        /// </summary>
        public int ParentOf(int index)
        {
            if (!Available || index < 0 || index >= _parent.Length || _seen[index] != _seenGeneration)
            {
                return -1;
            }
            return _parent[index];
        }

        // ===================================================================================
        // Geometry
        // ===================================================================================

        public float CellX(int index) => (index % Width) + 0.5f;

        public float CellY(int index) => (index / Width) + 0.5f;

        public float DistanceSquared(int index, float x, float y)
        {
            float dx = CellX(index) - x;
            float dy = CellY(index) - y;
            return (dx * dx) + (dy * dy);
        }

        public float Distance(int index, float x, float y)
        {
            return (float)Math.Sqrt(DistanceSquared(index, x, y));
        }
    }
}
