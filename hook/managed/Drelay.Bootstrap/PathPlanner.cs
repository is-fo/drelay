// PathPlanner.cs -- Spike 3.2, HANDOFF-DIRECTED-DODGE.md section 4: an opinion about the future.
//
// =====================================================================================
// WHY THIS FILE EXISTS
// =====================================================================================
//
// Measured in HANDOFF-DIRECTED-DODGE.md section 3, on `tools/dodge_direction_report.py`: the dodge
// OUTRUNS on 40-50 % of its own moves, and on three of the five recordings outrunning is the single
// most common thing it does. The design reason is stated there in one sentence and it is worth
// repeating where the consequence lives:
//
//     "Every candidate is one step, scored in isolation ... Nothing in the candidate set can
//      express 'this step is bad because of the step after it'."
//
// The score has one term about direction (`GoalProgress`, which rewards moving along the player's
// own line) and the safety terms are all about this frame. So on a frame where the player is walking
// away from the shooter, "away from the shooter" and "along my own line" are the same direction, and
// the biggest step wins. There is no way for a single step to know that the step after it is worse.
//
// THIS FILE IS THE MISSING OPINION, AND IT IS DELIBERATELY NOT A CANDIDATE. The actuator takes one
// heading and one magnitude per frame; the path never reaches the input. What it produces is a
// WAYPOINT -- a point the character would like to be walking toward once this step is over -- and the
// solver scores each already-admissible candidate by its alignment with that waypoint. The admission
// rules are untouched, so `HANDOFF-DIRECTED-DODGE.md` section 5.3's doctrine holds unchanged: a
// preference term can only rank options that already passed the safety boundary.
//
// =====================================================================================
// THE FOUR DECISIONS INSIDE THIS FILE, AND THE ALTERNATIVE EACH ONE REJECTED
// =====================================================================================
//
//   1. THE SEARCH RUNS ON THE CLIENT'S OWN GRID, one world unit per cell, through
//      `CollisionWindow` -- which is the same `byte[,]` rule 2 already tests against, windowed and
//      read by the same truncating `(int)world - Origin` conversion the game itself uses. There is
//      no second collision model here and there must never be one: a pathfinder that disagrees with
//      the client about where a wall is would steer the player into it, and the disagreement would
//      only be visible as a death.
//
//   2. COST IS DISTANCE PLUS DANGER, AND THE DANGER IS IN SPACETIME. This is the part that makes it
//      a DODGE path rather than a nav route, and it is the same one-clock model `PlanWalk` uses: the
//      player is at cell `c` at time `t`, where `t` is how long the path took to get there at the
//      player's own speed, and the question asked of every projectile is where ITS BODY IS AT THAT
//      INSTANT. A cell is not "dangerous"; a cell is dangerous for a player who arrives at time `t`.
//      That is what lets a path thread a volley instead of treating the bullet's whole remaining
//      trajectory as a static wall.
//
//   3. THE TARGET IS A CELL ON THE GOAL RAY, NOT A DESTINATION. The goal is the player's held
//      direction (section 13), and a ray has no cell to search to. The target is the cell the
//      character would reach by walking along that ray for `PathTargetSeconds`, and a target that is
//      behind a wall or inside a projectile is a legitimate and important case: the search then
//      routes around the obstacle toward it, which is the behaviour this whole file exists to make
//      possible. When the target is not reachable at all, the answer is `NoPath` and the solver falls
//      back to the goal term it had before -- a pathfinder that can produce no answer must not be
//      able to produce no move.
//
//   4. THE WAYPOINT IS THE FIRST NODE MORE THAN ONE STEP AWAY, HELD BY ITS OWN HYSTERESIS. A path
//      recomputed every frame changes its mind every frame, and a dodge that follows it changes its
//      mind with it; section 10.4 and section 13.2 are both recorded lessons about smoothing an
//      angle. The hold is dropped the moment the waypoint is no longer on the path -- the same
//      discipline `Hysteresis` applies to a heading, and for the same reason.
//
// =====================================================================================
// WHAT THIS FILE MAY TOUCH, WHICH IS NOT A STYLE RULE
// =====================================================================================
//
// `DodgeSnapshot.cs` may name no game type, and neither may this. Everything here is a float, an int,
// a bool or an array of them, and the file is compiled into `Drelay.Bootstrap` AND into
// `tools/SolverHarness` through the same `Compile Include` mechanism as the solver's other two
// sources -- so a change that reaches for a game type breaks the offline build immediately, which is
// exactly when you want to find out.
//
// AND IT ALLOCATES NOTHING ON THE FRAME PATH. Every buffer below is a field sized once, at
// construction, for the largest grid the class is willing to search; a `List<Node>` per frame is the
// one thing this project has measured repeatedly and refused.

using System;
using System.Globalization;

namespace Drelay.Bootstrap
{
    /// <summary>Why the planner produced no waypoint. A closed set, so a log can be counted.</summary>
    public enum PathReason
    {
        /// <summary>A waypoint was produced.</summary>
        Found = 0,

        /// <summary>The pathfinder is switched off in this configuration.</summary>
        Disabled = 1,

        /// <summary>The frame carries no collision grid -- the honest degradation. See `CollisionWindow.Present`.</summary>
        NoGrid = 2,

        /// <summary>The grid is larger than the planner's fixed buffers. Refused, never truncated silently.</summary>
        GridTooLarge = 3,

        /// <summary>No goal direction was measured this frame, so there is no ray to aim at.</summary>
        NoGoal = 4,

        /// <summary>The target cell itself is a wall or lies outside the grid window.</summary>
        NoTarget = 5,

        /// <summary>The search expanded its node cap without reaching the target.</summary>
        NodeCap = 6,

        /// <summary>The search completed and the target is genuinely unreachable behind walls.</summary>
        Unreachable = 7,

        /// <summary>The player's own cell is a wall -- pinned against scenery, which is a real state and not an error.</summary>
        StartBlocked = 8,
    }

    /// <summary>
    /// The planner's own numbers, for the harness's report and for the `--decisions` columns.
    ///
    /// THE REASON A PATHFINDER NEEDS THIS IS NOT TIDINESS. `HANDOFF-DIRECTED-DODGE.md` section 6:
    /// "A pathfinder that is silently absent prints as 'the outrun ratio did not move', which is the
    /// same output as a pathfinder that ran and did nothing." Every field here is a column in the
    /// decision dump, so "the path was never found" and "the path was found and had no effect" are
    /// two different lines in one file.
    /// </summary>
    public sealed class PathStats
    {
        /// <summary>Searches run since the last <see cref="PathPlanner.ResetCounters"/>.</summary>
        public long Searches;

        /// <summary>Searches that hit the node cap. See <see cref="PathReason.NodeCap"/>.</summary>
        public long NodeCapHits;

        /// <summary>Frames on which no waypoint was produced, for any reason.</summary>
        public long NoPath;

        /// <summary>Frames on which the waypoint came from the previous frame's hold rather than a fresh path.</summary>
        public long Held;

        /// <summary>
        /// CORNER CUTS THE SEARCH PRODUCED: path steps whose two cells are both walkable but whose
        /// diagonal crosses a solid pair. Must be 0 on every frame of every scenario and recording.
        ///
        /// WHY THIS IS A COUNTER AND NOT A TEST. The diagonal rule -- a diagonal step is allowed only
        /// when both orthogonal neighbours are walkable -- is the one part of this file that can put a
        /// path THROUGH a wall, and the consequence would be a dodge that steers confidently into
        /// scenery. The scenario suite has walls (`corridor`: 165 solid cells) and its paths are 24.7
        /// units against `dodge`'s 12, which is *consistent* with going round -- but a longer path is
        /// inference, and this project's own rule is that a number which cannot be read off a file is
        /// not evidence. The check is cheap enough to run on every search rather than in a unit test
        /// nothing calls: one walk of a path that is at most a few dozen nodes, once per frame.
        /// </summary>
        public long WallCrossings;

        /// <summary>
        /// PATH NODES THAT SIT INSIDE AN ENEMY EMITTER DISC: the enemy-side twin of
        /// <see cref="WallCrossings"/>, and it exists for the same reason.
        ///
        /// `PLAN-ENEMY-THREATS.md`'s E3 says the emitter pad's whole claim is "the path routes AROUND
        /// a body rather than through it", and that claim has exactly the shape the corner-cut
        /// counter was built for: a longer path and a larger `pathcost` are *consistent* with going
        /// round and are not evidence of it, because both are also what a pad that costs nothing
        /// prints. This walks the path the search RETURNED and counts node centres inside any body's
        /// `DangerRadius`, so a zero here against a non-zero pad is the measurement and not the
        /// inference.
        ///
        /// A NODE CENTRE AND NOT THE EDGE. The centre is the cell's own representative point --
        /// `WorldX`/`WorldY` -- and it is the same point `DangerAt` was asked about when the edge was
        /// costed, so the counter reads back the search's own arithmetic rather than a second model.
        /// It is only meaningful while `EnemyEmitter` is on; with the emitter off bodies are still in
        /// the envelope but their radius is zero, so a path through them is expected and this count
        /// is not the claim.
        /// </summary>
        public long BodyZoneNodes;

        /// <summary>Searches since the last <see cref="PathPlanner.ResetCounters"/> in which a path was found.</summary>
        public long PathsFound;
        /// <summary>Sum of `Nodes` over every path found, for the mean.</summary>
        public long NodesTotal;

        /// <summary>Sum of `Length` over every path found, for the mean.</summary>
        public double LengthTotal;

        /// <summary>Total microseconds spent inside <see cref="PathPlanner.Plan"/>.</summary>
        public double MicrosecondsTotal;

        /// <summary>Why the most recent failure happened. Counted separately because one reason is not the others.</summary>
        public long NoGridFrames;
        public long DisabledFrames;
        public long UnreachableFrames;
        public long NoGoalFrames;

        /// <summary>
        /// Searches refused because the search's END cell was solid. <see cref="PathReason.NoTarget"/>.
        ///
        /// IT EXISTED AND WAS NOT COUNTED, AND THAT COST A LIVE SESSION ITS DIAGNOSIS. `Plan`'s
        /// `BeginFrame`-failed path increments `Searches` and returns without touching `NoPath`, so
        /// the 2026-10-19 report read `868 search: 541 found, 0 none` while 327 frames had a goal the
        /// planner could not aim at -- and those are precisely the frames where the path term
        /// contributes nothing and the goal term walks the character into the wall. A refusal that
        /// `NoPath` does not count is a refusal the report calls a success.
        /// </summary>
        public long NoTargetFrames;
    }

    /// <summary>
    /// A bounded A* over the client's collision grid, with a spacetime danger cost, producing one
    /// waypoint per frame. See this file's header for the design and for what each decision rejected.
    /// </summary>
    public sealed class PathPlanner
    {
        /// <summary>
        /// The largest window the fixed buffers will search, per axis.
        ///
        /// IT IS A BUFFER SIZE AND NOT A MAP SIZE. The snapshot's window is what it is
        /// (`CollisionWindow`), and a window larger than this is REFUSED with
        /// <see cref="PathReason.GridTooLarge"/> rather than searched partially: a search that
        /// silently ignored the far half of its own grid would be a path that steers confidently into
        /// a region it never looked at.
        /// </summary>
        public const int MaxGridWidth = 192;
        public const int MaxGridHeight = 192;

        /// <summary>8-connected neighbourhood, orthogonals first so the cheaper step is tried first.</summary>
        private static readonly int[] DirX = { 1, -1, 0, 0, 1, 1, -1, -1 };
        private static readonly int[] DirY = { 0, 0, 1, -1, 1, -1, 1, -1 };

        /// <summary>
        /// THE DIAGONAL STEP'S COST, IN ONE PLACE. It is used by the edge cost in `Search` and by
        /// `Heuristic`, and the two must agree: a heuristic that quoted a different diagonal cost
        /// from the one the search charges would stop being a lower bound, and an over-estimating
        /// heuristic makes A* return a path that is not the cheapest one -- which reads as a dodge
        /// that takes a longer route for no reason, not as a broken search.
        /// </summary>
        private const float DiagonalStep = 1.41421356f;

        private DodgeConfig _config;

        // --- The grid, as this frame sees it, cached per frame ---------------------------------
        private CollisionWindow _grid;
        private int _gridW;
        private int _gridH;
        private int _cells;
        private float _playerX;
        private float _playerY;
        private float _speedPerSecond;
        private bool _targetSet;
        private int _targetIndex;

        /// <summary>
        /// True when THIS frame's search target was the farmer's POINT rather than a cell on the goal
        /// ray. It changes one thing -- how far along the path the waypoint is taken -- and the reason
        /// is a measured defect rather than a preference.
        ///
        /// `PLAN-AUTOFARM.md` SECTION 4.4's W2 FIXTURE IS WHAT FOUND IT. That fixture puts a wall
        /// across the straight line from the player to the target, and the character does not go
        /// round it: it walks up to the wall and slides along it. The cause is the waypoint's
        /// DISTANCE, which is `PathWaypointFraction` (0.75) of the path's length. That fraction is
        /// right for a RAY goal and the handoff says why ("a path that detours only at its far end
        /// still points at the goal for its whole first half", `HANDOFF-DIRECTED-DODGE.md` section
        /// 4.3) -- with a ray goal the detour is always near the END of the path, so a waypoint 75 %
        /// along is in the region where the route has committed to it. **It is wrong for a POINT
        /// goal, where the obstruction is wherever it happens to be** -- and a wall immediately in
        /// front of the character puts the detour at the START, where the 75 % waypoint cannot see it
        /// because it is on the far side of the wall.
        ///
        /// So a point goal takes its waypoint at `PathWaypointUnits` instead: the first two and a
        /// half world units of the route, which is inside the initial detour and still beyond the
        /// one-cell quantisation the same field exists to avoid. `WeightPath` then bends the walk
        /// east along the wall, the gap is reached, and the route completes.
        ///
        /// IT CANNOT AFFECT A NON-FARM FRAME. The flag is only ever set when `FarmMode` is on and the
        /// snapshot carries a point, so `farm=0` is byte-identical -- which the harness's T9
        /// comparison against the pre-farmer build asserts over every scenario.
        /// </summary>
        private bool _pointTarget;

        /// <summary>
        /// The emitter disc of the body that IS the farmer's point goal, resolved once in
        /// `BeginFrame` so the body-zone counter can exempt it. See the exemption's own comment.
        ///
        /// `_goalBodyFound` IS FALSE WHEN THE POINT IS NOT ON A BODY, and then nothing is exempt: a
        /// route to a bare coordinate must still go round every mob, and a target that is a
        /// coordinate rather than a mob (a route waypoint, `PLAN-AUTOFARM.md` section 7) is exactly
        /// the case where the old strictness is right.
        /// </summary>
        private bool _goalBodyFound;
        private float _goalBodyX;
        private float _goalBodyY;
        private float _goalBodyRadius;

        // --- The per-threat danger envelope, resolved once per frame ---------------------------
        //
        // ONE TIGHT RADIUS PER THREAT, WHICH IS THE WHOLE COST OPTIMISATION HERE. The honest question
        // is "how close does this threat's body come to this cell, at the time the player would be
        // there", and answering it by walking 21 samples of all 48 threats for every expanded node
        // would be a hundred thousand distance tests a frame. Two facts make that unnecessary: a
        // bullet's body is within `collisionRadius` of its own path, and its path is sampled at 30 ms
        // -- so a sample whose position is further than `radius + pad + half a sample step` from a
        // cell cannot make that cell dangerous, at any time. `_threatNear` is that bound, per threat,
        // computed once; the per-node test is then a subtraction and a compare.
        private Trajectory[] _threats = new Trajectory[0];
        private int _threatCount;
        private float[] _threatNear = new float[0];
        private float[] _threatRadius = new float[0];
        private float[] _threatStepMs = new float[0];
        private int[] _threatSamples = new int[0];

        /// <summary>
        /// WHICH ENTRIES OF THE ENVELOPE ARE ENEMY BODIES, WHICH IS NOW: NONE OF THEM.
        ///
        /// This field is kept as a one-line answer to a question a reader will ask -- "where are the
        /// bodies in this array?" -- and the answer is `_bodyCost`. The first version put them here as
        /// one-sample trajectories, which is exact and costs a distance test per body per expanded
        /// node; `_bodyCost` is the same answer precomputed per cell. See `_bodyCost` for the
        /// measurement that settled it.
        /// </summary>
        private bool[] _threatIsBody = new bool[0];

        /// <summary>
        /// THE ENEMY BODIES' OWN DANGER FIELD: one value per grid cell of the frame's window.
        ///
        /// WHY BODIES ARE NOT IN THE PER-THREAT LOOP, AND WHY THAT IS THE HONEST SPLIT RATHER THAN AN
        /// OPTIMISATION. A bullet needs the per-threat machinery because its position is a function of
        /// TIME and its path between knots has to be interpolated; a body is a stationary disc, so
        /// "is this cell inside an emitter disc" is a property of the CELL and a constant of the
        /// frame. Folding bodies into the trajectory loop -- which the first version did -- made every
        /// expanded node pay a distance test against every body, and the measurement was blunt:
        /// `bodyfence` `decide()` p50 136 us against 28 us on the same solver with the bodies in the
        /// snapshot and not in the envelope. A* expands ~1400 nodes a frame here, so eight bodies cost
        /// ~17 000 distance tests a frame for an answer that does not change.
        ///
        /// So the discs are SPRAYED ONCE, into the cells whose centres fall inside
        /// `body.DangerRadius`, and `DangerAt` adds one array read. The cost is O(cells in disc) per
        /// body -- about five cells each at the shipped pad -- assembled in the same
        /// `BuildDangerEnvelope` call that already runs once per frame.
        ///
        /// THE VALUES ARE `[0,1]` LIKE EVERY OTHER DANGER IN THIS FILE, so the two parts compose in
        /// one sum and `PathStepCostWeight` means one thing. A cell inside a disc is `1` and a cell
        /// outside is `0`: the emitter is a disc and not a gradient, and inventing a falloff would be
        /// inventing a range model, which is exactly what §3.2 refuses.
        ///
        /// THE INDEXING IS THE CLIENT'S, VIA `_grid`. `IndexOf` truncates exactly as the game does, and
        /// a cell outside the window gets no body danger -- the same "no evidence" convention
        /// `CollisionWindow.At` uses, and safe here because the search never expands outside its own
        /// window.
        /// </summary>
        private float[] _bodyCost = new float[0];

        /// <summary>
        /// Cells the current frame's emitter discs cover -- the body half's own "is there anything
        /// in the field" count, maintained by <see cref="BuildBodyField"/> as it sprays.
        ///
        /// IT EXISTS BECAUSE `FieldReady` IS ABOUT BULLETS. See <see cref="BodyFieldReady"/>: a
        /// frame with a mob in it and nothing in flight has an emitter field and no trajectory
        /// envelope, and a consumer that asked `FieldReady` was told there was no field at all.
        /// </summary>
        private int _bodyCells;

        // --- The search buffers, sized once -----------------------------------------------------
        private float[] _gScore = new float[0];
        private float[] _costScore = new float[0];
        private int[] _cameFrom = new int[0];
        private bool[] _closed = new bool[0];
        private bool[] _inOpen = new bool[0];
        private int[] _heap = new int[0];
        private float[] _heapKey = new float[0];
        private int _heapCount;

        // --- The result --------------------------------------------------------------------------
        private int[] _pathIndex = new int[0];
        private int _pathCount;

        private float _waypointX;
        private float _waypointY;
        private float _waypointHeading;
        private bool _waypointValid;

        private float _heldX;
        private float _heldY;
        private bool _holdValid;
        private float _heldTakenMs;

        private PathReason _reason = PathReason.Disabled;
        private int _nodes;
        private float _length;
        private float _cost;
        private bool _fresh;
        private bool _fieldReady;
        private readonly PathStats _stats = new PathStats();

        /// <summary>
        /// <see cref="PathStats.BodyZoneNodes"/> for the LAST search alone, for the `--decisions`
        /// column. The aggregate cannot give a frame's own number, and a per-frame column that is
        /// really a running total is worse than no column: it changes on every frame whether or not
        /// that frame did anything.
        /// </summary>
        private int _bodyZoneNodes;

        public PathPlanner(DodgeConfig config)
        {
            _config = config;
            EnsureCapacity(MaxGridWidth, MaxGridHeight);
        }

        /// <summary>
        /// Replaces the configuration. The hook re-reads it when the world changes, so the planner
        /// must search the new world's numbers on the frame the map does.
        /// </summary>
        public void Configure(DodgeConfig config)
        {
            _config = config;
        }

        /// <summary>
        /// True when the last <see cref="Plan"/> left a danger field that a reader may use.
        ///
        /// IT IS NOT "THE PATH EXISTS" AND THE DIFFERENCE MATTERS. A path can fail for reasons that
        /// have nothing to do with the danger field -- an unreachable target, a blocked start -- while
        /// the field is perfectly well built, and a caller asking "is there danger in front of me"
        /// must not be told no because the route to a goal behind a wall could not be found. It is
        /// true when the frame had a grid and at least one threat to put in the envelope.
        /// </summary>
        public bool FieldReady => _fieldReady;

        /// <summary>
        /// True when the last <see cref="Plan"/> left an EMITTER field that a reader may use.
        ///
        /// IT IS THE PARALLEL QUESTION TO <see cref="FieldReady"/> AND NOT A WIDENING OF IT, and
        /// the two must stay apart. `FieldReady` means "there is a trajectory envelope", which is
        /// what `ProjectedDanger` and `ProbeRadius` are about, and they are built out of BULLETS --
        /// `ProbeRadius` takes the first threat's tight radius. A frame with a mob in it and
        /// nothing in flight has no bullets and therefore no envelope, but it does have an emitter
        /// field, and the enemy-danger term was asking `FieldReady` and being told there was no
        /// field at all. So the pad was inert on exactly the frames the pad exists for: the
        /// fraction of a second before the bullet exists.
        ///
        /// IT IS FALSE WHEN THE FIELD IS EMPTY AS WELL AS WHEN IT WAS NOT BUILT: no grid, no
        /// bodies, the emitter off, or discs that cover no cell centre. "No field" and "an empty
        /// field" are the same answer to the caller, which is the convention `CollisionWindow.At`
        /// and `DangerOverBodies` already use.
        /// </summary>
        public bool BodyFieldReady => _bodyCells > 0;

        /// <summary>
        /// The half-width of the patch a projected-danger probe reads around a future position.
        ///
        /// IT IS THE COLLISION DISC AND NOT A TUNING FUDGE. The danger field is non-zero only within
        /// `player radius + bullet radius + pad` of a bullet's body, so a probe read at a single point
        /// asks "is a bullet exactly here", which is the wrong question and answered no everywhere. At
        /// this radius the nine reads of a 3x3 patch ask "is a bullet near here", which is the
        /// question that decides whether a step leads somewhere better.
        ///
        /// It is built from the last frame's envelope -- the pad and the player's own radius -- so it
        /// tracks the game's own geometry rather than a constant, and it falls back to the configured
        /// pad alone when no envelope exists.
        /// </summary>
        public float ProbeRadius
        {
            // The FIRST threat's tight radius stands for the frame's, which is honest here: the tight
            // radius is `player.Radius + threat.Radius + pad`, and the threat radius varies by a
            // couple of tenths across a session's bullets while the player's half is constant. Taking
            // one number per frame keeps the probe the same size for every candidate of that frame,
            // which is what makes the term comparable across the ring.
            //
            // THE ENVELOPE IS BULLETS ONLY NOW. An earlier version of this change folded bodies in
            // here as one-sample entries and had to special-case `[0]` for them; they live in
            // `_bodyCost` instead, so "the first threat" means what it always meant and the special
            // case -- and the class of bug it was guarding -- is gone rather than defended against.
            get { return _threatCount > 0 ? _threatNear[0] : 0.5f; }
        }

        /// <summary>The planner's counters. Read by the harness; reset by <see cref="ResetCounters"/>.</summary>
        public PathStats Stats => _stats;

        /// <summary>True when the last <see cref="Plan"/> produced a usable waypoint.</summary>
        public bool WaypointValid => _waypointValid;

        /// <summary>
        /// True when this frame's search aimed at the farmer's POINT rather than a cell on the goal
        /// ray. See <see cref="_pointTarget"/> -- the harness reads it to tell a farm route from a
        /// dodge route in the same column.
        /// </summary>
        public bool PointTarget => _pointTarget;

        /// <summary>The waypoint's world position, valid when <see cref="WaypointValid"/>.</summary>
        public float WaypointX => _waypointX;
        public float WaypointY => _waypointY;

        /// <summary>The world heading from the player toward the waypoint, radians.</summary>
        public float WaypointHeading => _waypointHeading;

        /// <summary>Path nodes the last search expanded.</summary>
        public int Nodes => _nodes;

        /// <summary>Path length in world units, as the search found it.</summary>
        public float Length => _length;

        /// <summary>Total edge cost including danger, in the same units as length when danger is zero.</summary>
        public float Cost => _cost;

        /// <summary>Why the last search produced no path, or <see cref="PathReason.Found"/>.</summary>
        public PathReason Reason => _reason;

        /// <summary>True when the last waypoint came from the hold rather than from this frame's path.</summary>
        public bool Held => _waypointValid && !_fresh;

        /// <summary>
        /// The danger field's own value at a point and time, for the harness's `--frame N` dump.
        ///
        /// IT IS PUBLIC BECAUSE THE FIELD NEEDS AN INSTRUMENT AND NOT BECAUSE IT NEEDS AN API. The
        /// first version of this planner produced a path whose cost equalled its length on 90 % of
        /// frames and did not change at a danger weight of 20 -- which is a field that returns zero,
        /// and one that is either broken or honestly empty. `pathcost`/`pathlen` cannot tell those
        /// apart; one probe can, and this is it. It reads the envelope built by the last `Plan`, so it
        /// is meaningful only immediately after one.
        /// </summary>
        public float DebugDangerAt(float x, float y, float seconds)
        {
            return DangerAt(x, y, seconds);
        }

        /// <summary>
        /// The danger field's value at a point and time, in `[0,1]`, for the SOLVER as well as the
        /// instrument.
        ///
        /// THE FIELD IS THE PLANNER'S MOST USEFUL EXPORT AND THE PATH IS ONLY ITS FIRST CUSTOMER.
        /// `SPIKE3.2-OFFLINE-SOLVER.md` section 15.5 measured why the first version was only a partial
        /// fix: the retreat is paid for by `resolve` and `clearance`, which are both right about one
        /// step, and a waypoint is a DIRECTION -- so a preference built on it cannot say "this step is
        /// bad because of the step after it", which is the sentence the whole task starts from.
        ///
        /// This answers that sentence directly for any point and any time, so
        /// `DodgeSolver.ProjectedDanger` can ask it about where a candidate LEADS. It is the same
        /// one-clock question `PlanWalk` asks, from the same samples and the same envelope, so a
        /// candidate scored this way is scored on the model's own geometry and not on a second one.
        ///
        /// It reads the envelope built by the last `Plan`, so it is meaningful only after one; with no
        /// threats, no grid or the planner disabled it returns 0 and costs a loop over an empty array.
        /// </summary>
        public float Danger(float x, float y, float seconds)
        {
            return DangerAt(x, y, seconds);
        }

        /// <summary>
        /// The same field over ENEMY BODIES alone, for `DodgeSolver`'s enemy-danger term.
        ///
        /// IT IS THE SAME FIELD AND NOT A SECOND MODEL: bodies are part of `DangerAt`'s answer through
        /// the precomputed cell field (`_bodyCost`), and this is that part alone -- what the bullets
        /// contribute is simply not added. It is 0 wherever no emitter disc covers the point, which is
        /// also what makes `DRELAY_DODGE_W_ENEMY` an A/B of one thing, and 0 everywhere when
        /// `EnemyEmitter` is off.
        /// </summary>
        public float DangerOverBodies(float x, float y)
        {
            return BodyCostAt(x, y);
        }

        /// <summary>
        /// One threat's own numbers, as the danger field sees them, for the harness's frame dump.
        /// This is the same probe as <see cref="DebugDangerAt"/> one level down: it reports what the
        /// early-out compared, not what it concluded.
        /// </summary>
        public string DebugThreat(int i)
        {
            if (i < 0 || i >= _threatCount)
            {
                return "none";
            }
            Trajectory t = _threats[i];
            if (t == null || t.Count <= 0)
            {
                return "empty";
            }
            return "kind=bullet"
                 + " radius=" + _threatRadius[i].ToString("0.###", CultureInfo.InvariantCulture)
                 + " near=" + _threatNear[i].ToString("0.###", CultureInfo.InvariantCulture)
                 + " samples=" + _threatSamples[i]
                 + " stepMs=" + _threatStepMs[i].ToString("0.###", CultureInfo.InvariantCulture)
                 + " count=" + t.Count
                 + " first=(" + t.Xs[0].ToString("0.##", CultureInfo.InvariantCulture) + ","
                 + t.Ys[0].ToString("0.##", CultureInfo.InvariantCulture) + ")";
        }

        /// <summary>Threats in the last frame's danger envelope. See <see cref="DebugDangerAt"/>.</summary>
        public int DebugThreatCount => _threatCount;

        /// <summary>The tight radius used for threat <paramref name="i"/>. See <see cref="DebugDangerAt"/>.</summary>
        public float DebugThreatNear(int i)
        {
            return i >= 0 && i < _threatCount ? _threatNear[i] : 0.0f;
        }

        /// <summary>
        /// Whether envelope entry <paramref name="i"/> is an enemy body. **Always false**: the envelope
        /// is bullets, and the bodies are the frame's precomputed cell field.
        ///
        /// IT IS KEPT BECAUSE IT IS THE ANSWER TO A QUESTION A READER WILL ASK, and because a reader
        /// who cannot ask it will infer the wrong one. `PLAN-ENEMY-THREATS.md` section 4.3's warning --
        /// "a body in the envelope reads as a bullet with a strange speed" -- is now answered by the
        /// envelope not containing bodies at all, and this line is where that is said.
        /// </summary>
        public bool DebugThreatIsBody(int i)
        {
            return i >= 0 && i < _threatCount && _threatIsBody[i];
        }

        /// <summary>
        /// Cells the frame's emitter discs cover, for the frame dump and for `--decisions`.
        ///
        /// This replaces the body count the envelope used to carry, and it is the more useful number:
        /// "eight bodies" says nothing about whether the danger field is doing anything, while "1 200
        /// cells are inside an emitter disc" says exactly how much of the search's world the emitter
        /// owns.
        ///
        /// IT IS THE COUNT `BuildBodyField` MAINTAINS AS IT SPRAYS, not a second scan of the array,
        /// and it is the same number <see cref="BodyFieldReady"/> tests -- so the column an operator
        /// reads and the gate the solver acts on cannot disagree about whether the frame had a body
        /// field.
        /// </summary>
        public int DebugBodyCount => _bodyCells;

        /// <summary>The last search's own <see cref="PathStats.BodyZoneNodes"/>, for the frame dump.</summary>
        public int DebugBodyZoneNodes => _bodyZoneNodes;

        /// <summary>Drops the held waypoint and the counters. A zone change, or a disabled dodge.</summary>
        public void Reset()
        {
            _holdValid = false;
            _waypointValid = false;
            _reason = PathReason.Disabled;
            ResetCounters();
        }

        /// <summary>Zeroes the report counters without touching the held waypoint.</summary>
        public void ResetCounters()
        {
            _stats.Searches = 0;
            _stats.NodeCapHits = 0;
            _stats.NoPath = 0;
            _stats.Held = 0;
            _stats.WallCrossings = 0;
            _stats.BodyZoneNodes = 0;
            _stats.PathsFound = 0;
            _stats.NodesTotal = 0;
            _stats.LengthTotal = 0.0;
            _stats.MicrosecondsTotal = 0.0;
            _stats.NoGridFrames = 0;
            _stats.DisabledFrames = 0;
            _stats.UnreachableFrames = 0;
            _stats.NoGoalFrames = 0;
        }

        private void EnsureCapacity(int width, int height)
        {
            int cells = width * height;
            if (_gScore.Length < cells)
            {
                _gScore = new float[cells];
                _costScore = new float[cells];
                _cameFrom = new int[cells];
                _closed = new bool[cells];
                _inOpen = new bool[cells];
            }
            int heapCap = cells + 8;
            if (_heap.Length < heapCap)
            {
                _heap = new int[heapCap];
                _heapKey = new float[heapCap];
            }
            if (_pathIndex.Length < cells)
            {
                _pathIndex = new int[cells];
            }
        }

        // ===================================================================================
        // The per-frame entry
        // ===================================================================================

        /// <summary>
        /// One frame: build the danger envelope, search from the player's cell to a cell on the goal
        /// ray, and reduce the path to a single waypoint.
        ///
        /// IT IS CALLED ONCE PER FRAME, NOT ONCE PER CANDIDATE. 77 candidates times an A* each is not
        /// a thing the frame budget survives; `HANDOFF-DIRECTED-DODGE.md` section 4.1 states the
        /// budget as "under 50 us, because the sampler and the sensor share the 300".
        /// </summary>
        /// <param name="snapshot">The frame. Its grid, threats and player are read; nothing is written.</param>
        /// <param name="goalRadians">The world heading of the forward goal, already resolved by the solver.</param>
        /// <param name="goalValid">Whether that heading is a measurement rather than a default.</param>
        /// <param name="stepRadius">
        /// One full step, `budget`. The waypoint is the first path node beyond it, so the steer cannot
        /// jitter between the current cell and the next.
        /// </param>
        /// <param name="budget">The player's own coverage this frame, world units.</param>
        /// <param name="playerRadius">The player's collision radius, already defaulted.</param>
        public void Plan(DodgeSnapshot snapshot, float goalRadians, bool goalValid,
                         float stepRadius, float budget, float playerRadius)
        {
            long startTicks = System.Diagnostics.Stopwatch.GetTimestamp();

            _nodes = 0;
            _fieldReady = false;
            _length = 0.0f;
            _cost = 0.0f;
            _fresh = false;
            _waypointValid = false;
            // The point-goal flag belongs to the frame that resolved it: a reader that asks after an
            // early return must not be handed the previous frame's answer. See `_pointTarget`.
            _pointTarget = false;
            _goalBodyFound = false;

            if (!_config.PathEnable)
            {
                Fail(PathReason.Disabled, snapshot);
                _stats.Searches++;
                _stats.DisabledFrames++;
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }

            if (!goalValid)
            {
                Fail(PathReason.NoGoal, snapshot);
                _stats.Searches++;
                _stats.NoGoalFrames++;
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }

            // --- The grid, and the frame's danger envelope. ---------------------------------
            if (!BeginFrame(snapshot, goalRadians, budget, playerRadius))
            {
                Fail(_reason, snapshot);
                _stats.Searches++;
                // COUNTED HERE, BECAUSE `BeginFrame`'s REFUSALS ARE THE ONES `NoPath` DOES NOT SEE.
                // `NoTarget` returns through this branch; `NoGrid` is counted by `Fail`; the rest of
                // `Plan`'s refusals increment `NoPath` at their own sites.
                if (_reason == PathReason.NoTarget)
                {
                    _stats.NoTargetFrames++;
                }
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }

            _stats.Searches++;

            int startIndex = IndexOf(_playerX, _playerY);
            if (startIndex < 0 || !WalkableIndex(startIndex))
            {
                // THE PLAYER'S OWN CELL IS A WALL. This happens for real -- pinned against scenery is
                // the state three of Spike 3.1's eight phases ended in -- and the honest answer is not
                // to search from the nearest walkable cell, which would be a path that starts
                // somewhere the player is not. No path, and the goal term decides as before.
                Fail(PathReason.StartBlocked, snapshot);
                _stats.NoPath++;
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }

            if (!Search(startIndex, _targetIndex))
            {
                Fail(_reason, snapshot);
                _stats.NoPath++;
                if (_reason == PathReason.NodeCap)
                {
                    _stats.NodeCapHits++;
                }
                else if (_reason == PathReason.Unreachable)
                {
                    _stats.UnreachableFrames++;
                }
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }

            _stats.PathsFound++;
            _stats.NodesTotal += _nodes;
            _stats.LengthTotal += _length;

            // --- The waypoint, and its hysteresis. ------------------------------------------
            //
            // THE WAYPOINT IS A POINT ALONG THE PATH, AND WHERE ALONG IT IS THE WHOLE DESIGN
            // QUESTION. Two earlier answers were wrong in the same way, and both measurements are
            // worth keeping because the second one is a geometric fact rather than a bug:
            //
            //   "The first node beyond one step" (the handoff's section 4.3) measured nothing. A path
            //   node is one world unit wide and a step is `budget`, about 0.14 units, so the waypoint
            //   was the first cell centre and its direction was the grid's own rounding: it alternated
            //   sides of the goal on adjacent frames (`p26156` frame 26 `wp 60`, frame 27 `wp -60`,
            //   goal -135 on both).
            //
            //   "A fixed distance along the path" fixed the noise and changed nothing else, and the
            //   reason is the shape of the answer: **a path that detours only at its far end still
            //   points at the goal for its whole first half.** Every node up to the obstacle carries
            //   the goal direction, so a waypoint near the player is the goal term wearing a
            //   pathfinder's name -- which is exactly what the danger measurement showed: cost minus
            //   length 0 on 90 % of frames, and `|wp - goal|` 0.3 degrees at the median.
            //
            // So the waypoint is a point a FRACTION of the way along the path, where the route has
            // had the distance to commit to its detour: `PathWaypointFraction` of the path's length,
            // never less than `PathWaypointUnits`. The first node beyond that distance is the
            // waypoint, and a path shorter than that is its own far end.
            int waypointNode = -1;
            // THE WAYPOINT'S DISTANCE IS A FACT ABOUT WHICH KIND OF GOAL THIS IS, and the farmer's
            // point goal is a different kind. See `_pointTarget` for the measurement that forced it.
            // THE WAYPOINT'S DISTANCE IS A FACT ABOUT WHICH KIND OF GOAL THIS IS, and the farmer's
            // point goal is a different kind. See `_pointTarget` for the measurement that forced it.
            //
            // AND A POINT GOAL OUTSIDE THE WINDOW IS THE SAME KIND, WHICH IT WAS NOT BEFORE.
            //
            // `_pointTarget` is false for a goal further than the 128-unit window, so the target was
            // the RAY's end and the waypoint was `PathWaypointFraction` (0.75) of the whole path --
            // which is fine in open ground and WRONG the moment the route turns a corner. On the
            // operator's stuck frames the path was 36.9 units with its first steps east and its 0.75
            // point south-west, so `WaypointHeading` pointed 150 degrees at a wall while the only
            // free direction was 30 degrees: the path term could not vote for the step that was
            // actually available, and the character never took the turn. The waypoint a follower
            // needs is the LOCAL direction of the route, so a far point goal uses
            // `PathWaypointUnits` (2.5) exactly as a near one does. The fraction stays for a pure
            // ray, where there is no place to arrive at and the far end is the only information.
            bool farPoint = !_pointTarget && _config.PointGoal && snapshot.GoalHasPoint;
            float waypointReach = (_pointTarget || farPoint)
                ? _config.PathWaypointUnits
                : _length * _config.PathWaypointFraction;
            if (waypointReach < _config.PathWaypointUnits)
            {
                waypointReach = _config.PathWaypointUnits;
            }
            if (waypointReach <= 0.0f)
            {
                waypointReach = stepRadius;
            }
            float waypointDist2 = waypointReach * waypointReach;
            for (int i = 0; i < _pathCount; i++)
            {
                float wx = WorldX(_pathIndex[i]);
                float wy = WorldY(_pathIndex[i]);
                float dx = wx - _playerX;
                float dy = wy - _playerY;
                if ((dx * dx) + (dy * dy) >= waypointDist2)
                {
                    waypointNode = i;
                    break;
                }
            }
            if (waypointNode < 0 && _pathCount > 0)
            {
                waypointNode = _pathCount - 1;   // a path shorter than the waypoint distance: its far end is the direction
            }
            if (waypointNode < 0)
            {
                Fail(PathReason.Unreachable, snapshot);
                _stats.NoPath++;
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }

            float newX = WorldX(_pathIndex[waypointNode]);
            float newY = WorldY(_pathIndex[waypointNode]);

            _fresh = true;
            if (_holdValid && OnPath(_heldX, _heldY) && WithinDwell(snapshot))
            {
                // THE HELD WAYPOINT IS STILL A NODE OF THIS FRAME'S PATH, so the world did not change
                // its mind about it and neither does the dodge. The hold is not "ignore the new path":
                // the new path has been computed and it still contains the old answer, which is the
                // strongest form of agreement available.
                _waypointX = _heldX;
                _waypointY = _heldY;
                _fresh = false;
                _stats.Held++;
            }
            else
            {
                _waypointX = newX;
                _waypointY = newY;
                _heldX = newX;
                _heldY = newY;
                _holdValid = true;
                _heldTakenMs = snapshot.ClockMs;
            }

            float hx = _waypointX - _playerX;
            float hy = _waypointY - _playerY;
            if ((hx * hx) + (hy * hy) < 1e-6f)
            {
                Fail(PathReason.Unreachable, snapshot);
                _stats.NoPath++;
                _stats.MicrosecondsTotal += Elapsed(startTicks);
                return;
            }
            _waypointHeading = (float)Math.Atan2(hy, hx);
            _waypointValid = true;
            _reason = PathReason.Found;
            _stats.MicrosecondsTotal += Elapsed(startTicks);
        }

        private bool WithinDwell(DodgeSnapshot snapshot)
        {
            float dwellMs = _config.PathHysteresisDwellSeconds * 1000.0f;
            return snapshot.ClockMs - _heldTakenMs < dwellMs;
        }

        /// <summary>True when the held waypoint is one of this frame's path nodes, within half a cell.</summary>
        private bool OnPath(float x, float y)
        {
            for (int i = 0; i < _pathCount; i++)
            {
                float dx = WorldX(_pathIndex[i]) - x;
                float dy = WorldY(_pathIndex[i]) - y;
                if ((dx * dx) + (dy * dy) <= 0.25f)
                {
                    return true;
                }
            }
            return false;
        }

        private void Fail(PathReason reason, DodgeSnapshot snapshot)
        {
            _reason = reason;
            _waypointValid = false;
            if (reason != PathReason.Found && reason != PathReason.Disabled && reason != PathReason.NoGoal
                && reason != PathReason.NoGrid && reason != PathReason.GridTooLarge)
            {
                // The hold is dropped on every failure that could have had a path. A hold that
                // survives a frame with no path is a direction from a world that no longer exists --
                // the same reasoning the adapter uses when it clears a pending command every frame.
                _holdValid = false;
            }
            if (reason == PathReason.NoGrid && snapshot != null && !snapshot.Grid.Present)
            {
                _stats.NoGridFrames++;
            }
        }

        // ===================================================================================
        // The frame's own quantities
        // ===================================================================================

        /// <summary>
        /// Resolves the grid, the player, the target cell and the per-threat danger envelope. False when
        /// the frame cannot be searched; <see cref="_reason"/> says which of the ways it cannot.
        /// </summary>
        private bool BeginFrame(DodgeSnapshot snapshot, float goalRadians, float budget, float playerRadius)
        {


            // THE BODY FIELD BELONGS TO THIS FRAME OR TO NO FRAME. It is cleared here, ahead of the
            // grid checks, so a frame that fails them leaves an EMPTY body field rather than the
            // previous frame's: `BodyFieldReady` reads this count, and a disc left over from
            // another window is a hazard nobody put there.
            _bodyCells = 0;

            CollisionWindow grid = snapshot.Grid;
            if (!grid.Present || grid.Cells == null || grid.Width <= 0 || grid.Height <= 0)
            {
                _reason = PathReason.NoGrid;
                return false;
            }
            if (grid.Width > MaxGridWidth || grid.Height > MaxGridHeight)
            {
                _reason = PathReason.GridTooLarge;
                return false;
            }

            EnsureCapacity(grid.Width, grid.Height);
            _grid = grid;
            _gridW = grid.Width;
            _gridH = grid.Height;
            _cells = _gridW * _gridH;


            _playerX = snapshot.Player.X;
            _playerY = snapshot.Player.Y;
            _speedPerSecond = snapshot.Player.SpeedPerSecond;
            if (_speedPerSecond <= 0.0f)
            {
                _speedPerSecond = budget > 0.0f && snapshot.FrameSeconds > 0.0f
                    ? budget / snapshot.FrameSeconds
                    : 1.0f;
            }

            // --- The target: one cell on the goal ray, at a fixed travel time. ----------------
            //
            // `PLAN-AUTOFARM.md` SECTION 4.1 ITEM 4 PUTS ONE CASE IN FRONT OF THAT RAY: when the
            // farmer has published a POINT and the point is inside the grid window, the target is the
            // point's own cell. That is the whole of 2a's pathfinding work -- the search, the danger
            // envelope, the diagonal rule, the waypoint hysteresis and the `WallCrossings` self-check
            // are all unchanged, so "walk to that enemy" costs one target and nothing else.
            //
            // THE OUT-OF-WINDOW CASE KEEPS TODAY'S BEHAVIOUR ON PURPOSE, and it is not a fallback
            // that got left in. The window is 128 cells across and the planner reaches
            // `PathTargetSeconds` of travel -- about 12 units -- so a target inside the window is
            // within reach of the search and a target outside it is not something this search can
            // route to. Clamping the ray to the window edge is "the furthest cell along the direction
            // to it", which is exactly what the plan asks for here: the character walks the right way
            // and re-plans next frame, by which time the target is nearer.
            //
            // A WALL CELL IS REFUSED, NOT ROUNDED. `PathReason.NoTarget` is this planner's existing
            // honest degradation (`BeginFrame` already returns it when the ray's clamped cell is
            // solid), and the consequence is the documented one: no path, so `WeightPath` contributes
            // nothing and the goal term decides as before. The character still walks at the enemy --
            // it just does not get a route it cannot have.
            float reach = _speedPerSecond * _config.PathTargetSeconds;
            float tx;
            float ty;
            bool pointTarget = _config.PointGoal && snapshot.GoalHasPoint
                               && _grid.InWindow(snapshot.GoalX, snapshot.GoalY);
            _pointTarget = pointTarget;
            if (pointTarget)
            {
                tx = snapshot.GoalX;
                ty = snapshot.GoalY;
                // WHICH BODY, IF ANY, THE POINT IS ON. See `_goalBodyFound`: only a point that lands
                // on an enemy gets the counter exemption, because only a route to an enemy has to end
                // inside an emitter disc.
                float bestD2 = 0.75f * 0.75f;
                for (int b = 0; b < snapshot.Bodies.Count; b++)
                {
                    EntityBody body = snapshot.Bodies[b];
                    float bx = body.X - tx;
                    float by = body.Y - ty;
                    float d2 = (bx * bx) + (by * by);
                    if (d2 <= bestD2)
                    {
                        bestD2 = d2;
                        _goalBodyFound = true;
                        _goalBodyX = body.X;
                        _goalBodyY = body.Y;
                        _goalBodyRadius = body.DangerRadius;
                    }
                }
            }
            else
            {
                tx = _playerX + (reach * (float)Math.Cos(goalRadians));
                ty = _playerY + (reach * (float)Math.Sin(goalRadians));
            }

            // AND IT IS PULLED INSIDE THE WINDOW BEFORE IT IS INDEXED. A goal ray that leaves the
            // recorded window is the normal case, not an error: the window is ~128 units across and a
            // 1.5 s lookahead at 8.2 units/s is 12.3 units, but the player is not always at the
            // centre of play. Clamping keeps the search inside the region the client's grid actually
            // covers, which is the only region this planner is entitled to have an opinion about.
            //
            // IT IS A NO-OP FOR THE POINT CASE, AND THAT IS BY CONSTRUCTION RATHER THAN BY LUCK: the
            // branch above only took a point it had already proved `InWindow`.
            if (!_grid.InWindow(tx, ty))
            {
                tx = Clamp(tx, _grid.OriginX + 1.0f, _grid.OriginX + _gridW - 2.0f);
                ty = Clamp(ty, _grid.OriginY + 1.0f, _grid.OriginY + _gridH - 2.0f);
            }

            _targetIndex = IndexOf(tx, ty);
            _targetSet = _targetIndex >= 0 && WalkableIndex(_targetIndex);
            if (!_targetSet && pointTarget)
            {
                // A POINT GOAL ON A SOLID CELL IS NOT "NO TARGET", IT IS "END BESIDE IT".
                //
                // The ray case's answer (refuse, and let the goal term decide) is right for a ray:
                // the heading is the information and there is nowhere to route. A POINT is
                // different -- it names a place, and the place is usually an OBJECT: a portal stands
                // on a tile, a mob's centre can be over a wall corner, a route waypoint can land on
                // a rock. Refusing the search there produced the operator's bug report ("it never
                // walks to a portal"), because the character then has no route and, with a portal
                // goal, stands at the arrival radius doing nothing.
                //
                // SO THE TARGET SNAPS TO THE NEAREST WALKABLE CELL, in rings so the first hit is the
                // nearest, first within `PathPointSnapCells`. THE WIDER RETRY IS THE TRAVEL FIX: a
                // roam waypoint 25 units away is covered by the window but can sit deep inside the
                // void (the 2026-10-19 session's first freeze, 3 700 frames at one spot), and a
                // three-cell search finds nothing there. The second pass searches the whole window,
                // so the target becomes the closest walkable cell toward the waypoint and the route
                // is the part of the way the map allows. The goal POINT is untouched -- the score
                // terms, the goal distance and the arrival policy still see the real place -- and
                // only the search's end cell moves. If the window contains no walkable cell at all
                // (nowhere to go from here) the search still refuses, honestly, as before.
                int nearRings = PathPointSnapCells;
                if (!TrySnapToWalkable(_targetIndex, nearRings, out int snapped)
                    && !TrySnapToWalkable(_targetIndex, _gridW > _gridH ? _gridW : _gridH,
                                          out snapped))
                {
                    _reason = PathReason.NoTarget;
                    return false;
                }
                _targetIndex = snapped;
                _targetSet = true;
            }
            else if (!_targetSet && !pointTarget)
            {
                // AND THE RAY GETS THE SAME TREATMENT, WITH A SHORT REACH, BECAUSE THE OLD ANSWER WAS
                // "GIVE UP" ON THE FRAMES THAT NEED A ROUTE MOST.
                //
                // The ray's end is `PathTargetSeconds` of travel (~12 units at the measured speed)
                // along the direction of the goal. When the goal is a marker in the next room, that
                // direction points AT A WALL, so the end cell is solid and the search never ran:
                // the 2026-10-20 Frost Cavern session (`20261020-175713-p15344`) reads
                // `PHASE 3 DODGE PATH | 8054 search: 1576 found, 0 none (... notarget 6478 ...)` --
                // **80% of the session's frames had a goal the planner refused to aim at**, which is
                // exactly the frames where the character was pressed against the room's wall with
                // nothing but the goal term to guide it. Replayed offline with the same goal, 3684 of
                // 8385 frames refused for the same reason (`SolverHarness --trace <run> --goal`).
                //
                // THE REACH IS SHORT ON PURPOSE. A ray names a DIRECTION, not a place, so snapping it
                // across the whole window would let it jump backwards to ground behind the player and
                // produce a route that has nothing to do with the goal. A few cells is "end beside the
                // wall" -- the waypoint is then the local direction of the route along it, which is
                // the most a ray can mean. A ray whose end is deep inside a wall still refuses, and
                // that refusal is the honest one.
                if (!TrySnapToWalkable(_targetIndex, PathPointSnapCells, out int snapped))
                {
                    _reason = PathReason.NoTarget;
                    return false;
                }
                _targetIndex = snapped;
                _targetSet = true;
            }
            if (!_targetSet)
            {
                _reason = PathReason.NoTarget;
                return false;
            }

            BuildDangerEnvelope(snapshot, playerRadius);
            // THE FIELD IS READY EVEN WHEN THE PATH IS NOT. See `FieldReady`: a frame with threats in
            // it has a danger field whether or not a route to the goal could be found, and the
            // projected-danger term is a question about the field.
            _fieldReady = _threatCount > 0;
            return true;
        }

        /// <summary>
        /// True when a world position lies inside the emitter disc of the body the farmer is walking
        /// at. See `_goalBodyFound` and the exemption in `Search`'s body-zone counter.
        ///
        /// IT USES THE SAME DISC THE SEARCH ITSELF COSTED -- centre and `DangerRadius` -- rather than
        /// a second distance test, for the reason the counter's own comment gives: a counter that
        /// re-derived "inside a disc" would agree with the search until it did not.
        /// </summary>
        private bool BodyIsTheTarget(float x, float y)
        {
            if (!_goalBodyFound || _goalBodyRadius <= 0.0f)
            {
                return false;
            }
            float dx = x - _goalBodyX;
            float dy = y - _goalBodyY;
            return (dx * dx) + (dy * dy) < (_goalBodyRadius * _goalBodyRadius);
        }

        private static float Clamp(float v, float lo, float hi)
        {
            if (v < lo) { return lo; }
            if (v > hi) { return hi; }
            return v;
        }

        /// <summary>
        /// One tight radius per threat, and the per-threat numbers the danger test needs.
        ///
        /// THIS IS NOT AN OPTIMISATION OF THE ANSWER, IT IS THE ANSWER. See the comment on the fields:
        /// a bullet's body is within its collision radius of its own sampled path, so a cell further
        /// than that from every sample cannot be hit by it whenever the player arrives. Everything
        /// inside that bound is tested exactly, by interpolation, below.
        /// </summary>
        private void BuildDangerEnvelope(DodgeSnapshot snapshot, float playerRadius)
        {
            int n = snapshot.Threats.Count;
            if (_threats.Length < n)
            {
                int cap = n < 8 ? 8 : n;
                _threats = new Trajectory[cap];
                _threatNear = new float[cap];
                _threatRadius = new float[cap];
                _threatStepMs = new float[cap];
                _threatSamples = new int[cap];
            }
            _threatCount = 0;
            for (int i = 0; i < n; i++)
            {
                Trajectory t = snapshot.Threats[i];
                if (t == null || t.Count <= 0)
                {
                    continue;
                }
                float step = t.StepMs > 0.0f ? t.StepMs : 30.0f;
                // HALF A SAMPLE STEP IS THE OTHER HALF OF THE BOUND. The path between two knots is
                // covered by the segment test below, but a cell that is off the path by less than the
                // distance the bullet covers between knots can still be crossed between samples.
                float near = playerRadius + t.Radius + _config.PathDangerPadUnits + (0.5f * step * 0.001f * SpeedOf(t, step));
                _threats[_threatCount] = t;
                _threatNear[_threatCount] = near;
                _threatRadius[_threatCount] = playerRadius + t.Radius;
                _threatStepMs[_threatCount] = step;
                _threatSamples[_threatCount] = t.Count;
                _threatCount++;
            }

            BuildBodyField(snapshot);
        }

        /// <summary>
        /// THE ENEMY BODIES, SPRAYED INTO THE GRID ONCE PER FRAME. See `_bodyCost` for why they are a
        /// field of their own rather than entries in the trajectory arrays.
        ///
        /// IT IS CLEARED AND REBUILT, NOT ACCUMULATED. The array belongs to the frame's window and
        /// outlives a `Clear()`; a stale disc from the previous frame's window would be a hazard
        /// nobody put there, and the cheaper thing (clearing only the cells that were set) is the one
        /// that breaks silently when a body moves.
        ///
        /// `EnemyBodies=0` LEAVES THE FIELD EMPTY, and `EnemyEmitter=0` writes an empty field too --
        /// a body is then rule 7 alone, which is exactly what §3.1 requires. Both are the same code
        /// path as "no bodies in range", so none of the three can drift from the others.
        /// </summary>
        private void BuildBodyField(DodgeSnapshot snapshot)
        {
            if (_bodyCost.Length < _cells)
            {
                _bodyCost = new float[_cells];
            }
            for (int i = 0; i < _cells; i++)
            {
                _bodyCost[i] = 0.0f;
            }
            // COUNTED AS IT SPRAYS, AND COUNTED ONCE PER CELL. Two overlapping discs set the same
            // cell, so the counter is guarded rather than incremented at every set -- otherwise
            // "cells covered" would read as a count of (disc, cell) pairs and stop meaning what
            // `DebugBodyCount` and `BodyFieldReady` need it to mean.
            _bodyCells = 0;

            if (!_config.EnemyBodies || !_config.EnemyEmitter)
            {
                return;
            }

            for (int b = 0; b < snapshot.Bodies.Count; b++)
            {
                EntityBody body = snapshot.Bodies[b];
                float emitter = body.DangerRadius;
                if (emitter <= 0.0f)
                {
                    continue;
                }

                // THE CELL RANGE THE DISC CAN POSSIBLY TOUCH, clamped to the window. The centres are
                // tested exactly, so the range only has to be a superset -- one cell of slack either
                // way covers the truncation `IndexOf` performs.
                int minX = (int)(body.X - emitter) - _grid.OriginX;
                int maxX = (int)(body.X + emitter) - _grid.OriginX;
                int minY = (int)(body.Y - emitter) - _grid.OriginY;
                int maxY = (int)(body.Y + emitter) - _grid.OriginY;
                if (minX < 0) { minX = 0; }
                if (minY < 0) { minY = 0; }
                if (maxX > _gridW - 1) { maxX = _gridW - 1; }
                if (maxY > _gridH - 1) { maxY = _gridH - 1; }

                float e2 = emitter * emitter;
                for (int cy = minY; cy <= maxY; cy++)
                {
                    for (int cx = minX; cx <= maxX; cx++)
                    {
                        float cellX = _grid.OriginX + cx + 0.5f;
                        float cellY = _grid.OriginY + cy + 0.5f;
                        float dx = cellX - body.X;
                        float dy = cellY - body.Y;
                        if ((dx * dx) + (dy * dy) < e2)
                        {
                            int index = (cy * _gridW) + cx;
                            if (_bodyCost[index] == 0.0f)
                            {
                                _bodyCost[index] = 1.0f;
                                _bodyCells++;
                            }
                        }
                    }
                }
            }
        }

        /// <summary>
        /// The body field's value at a world position, in `[0,1]`.
        ///
        /// THE CELL IS THE GAME'S OWN TRUNCATION and this is the only place that reads `_bodyCost`, so
        /// there is one conversion and not two. A position outside the window reads 0 -- the same "no
        /// evidence" answer `CollisionWindow.At` gives, and the search never expands outside its own
        /// window, so the case cannot arise on the path.
        /// </summary>
        private float BodyCostAt(float x, float y)
        {
            int index = IndexOf(x, y);
            return index >= 0 && index < _cells ? _bodyCost[index] : 0.0f;
        }

        /// <summary>The threat's own speed, from its first two samples; 0 when they coincide.</summary>
        private static float SpeedOf(Trajectory t, float stepMs)
        {
            if (t.Count < 2 || stepMs <= 0.0f)
            {
                return 0.0f;
            }
            float dx = t.Xs[1] - t.Xs[0];
            float dy = t.Ys[1] - t.Ys[0];
            return (float)Math.Sqrt((dx * dx) + (dy * dy)) * 1000.0f / stepMs;
        }

        // ===================================================================================
        // The search
        // ===================================================================================

        /// <summary>
        /// A* from <paramref name="start"/> to <paramref name="target"/>, 8-connected with the
        /// diagonal rule, cost = distance + spacetime danger.
        ///
        /// THE DIAGONAL RULE MATTERS HERE AND IT IS NOT A DETAIL. A diagonal step is allowed only when
        /// both of its orthogonal neighbours are walkable, because the collision grid's solid cells
        /// are the walls rule 2 already refuses -- and a diagonal that passed between two solid cells
        /// would be a path through a corner the game itself would refuse to walk. That is a path the
        /// solver could follow into a wall.
        /// </summary>
        private bool Search(int start, int target)
        {
            for (int i = 0; i < _cells; i++)
            {
                _closed[i] = false;
                _inOpen[i] = false;
                _gScore[i] = float.MaxValue;
                _costScore[i] = float.MaxValue;
                _cameFrom[i] = -1;
            }
            _heapCount = 0;
            _pathCount = 0;
            _nodes = 0;
            _bodyZoneNodes = 0;

            _gScore[start] = 0.0f;
            _costScore[start] = 0.0f;
            HeapPush(start, Heuristic(start, target));

            int cap = _config.PathNodeCap < 16 ? 16 : _config.PathNodeCap;
            bool found = false;

            while (_heapCount > 0)
            {
                int current = HeapPop();
                if (_closed[current])
                {
                    continue;
                }
                _closed[current] = true;
                _nodes++;

                if (current == target)
                {
                    found = true;
                    break;
                }

                if (_nodes >= cap)
                {
                    _reason = PathReason.NodeCap;
                    return false;
                }

                float g = _gScore[current];
                int cx = current % _gridW;
                int cy = current / _gridW;
                float arrivalSeconds = g / _speedPerSecond;

                for (int d = 0; d < 8; d++)
                {
                    int nx = cx + DirX[d];
                    int ny = cy + DirY[d];
                    if (nx < 0 || ny < 0 || nx >= _gridW || ny >= _gridH)
                    {
                        continue;
                    }
                    bool diagonal = d >= 4;
                    int nIndex = (ny * _gridW) + nx;
                    if (_closed[nIndex] || !WalkableIndex(nIndex))
                    {
                        continue;
                    }
                    if (diagonal
                        && (!WalkableIndex((cy * _gridW) + nx) || !WalkableIndex((ny * _gridW) + cx)))
                    {
                        continue;
                    }

                    float stepLength = diagonal ? DiagonalStep : 1.0f;
                    float cellX = _grid.OriginX + nx + 0.5f;
                    float cellY = _grid.OriginY + ny + 0.5f;
                    float arrival = arrivalSeconds + (stepLength / _speedPerSecond);
                    float danger = DangerAt(cellX, cellY, arrival);
                    float cost = g + stepLength + (_config.PathStepCostWeight * danger);

                    if (cost < _costScore[nIndex])
                    {
                        _costScore[nIndex] = cost;
                        _gScore[nIndex] = g + stepLength;
                        _cameFrom[nIndex] = current;
                        HeapPush(nIndex, cost + Heuristic(nIndex, target));
                    }
                }
            }

            if (!found)
            {
                _reason = PathReason.Unreachable;
                return false;
            }

            // --- The path, from the target back to the player. ------------------------------
            //
            // THE CHAIN IS WALKED BACKWARDS AND THE LENGTHS ARE ACCUMULATED AS EUCLIDEAN STEPS, not
            // read off `_costScore`: the cost includes danger and the length is a distance, and quoting
            // a danger-weighted number as "how far the path goes" would be exactly the kind of
            // quantity confusion this project has already paid for once.
            int node = target;
            float length = 0.0f;
            while (node >= 0 && _pathCount < _cells)
            {
                _pathIndex[_pathCount++] = node;
                int parent = _cameFrom[node];
                if (parent >= 0)
                {
                    int px = parent % _gridW;
                    int py = parent / _gridW;
                    int qx = node % _gridW;
                    int qy = node / _gridW;
                    float dx = qx - px;
                    float dy = qy - py;
                    length += (float)Math.Sqrt((dx * dx) + (dy * dy));
                }
                node = parent;
            }

            // `_pathIndex` is target-first; the caller wants it player-first, which is also the order
            // the waypoint search walks it in.
            for (int i = 0, j = _pathCount - 1; i < j; i++, j--)
            {
                int tmp = _pathIndex[i];
                _pathIndex[i] = _pathIndex[j];
                _pathIndex[j] = tmp;
            }

            // THE CORNER-CUT CHECK, ON THE PATH THAT WAS ACTUALLY RETURNED. See `WallCrossings`: the
            // diagonal rule is the only thing in this file that can put a route through a wall, so it
            // is checked on every search rather than trusted. A diagonal step whose two orthogonal
            // neighbours are both solid is the exact shape the rule exists to forbid.
            for (int i = 1; i < _pathCount; i++)
            {
                int a = _pathIndex[i - 1];
                int b = _pathIndex[i];
                int ax = a % _gridW;
                int ay = a / _gridW;
                int bx = b % _gridW;
                int by = b / _gridW;
                if (ax != bx && ay != by
                    && !WalkableIndex((ay * _gridW) + bx) && !WalkableIndex((by * _gridW) + ax))
                {
                    _stats.WallCrossings++;
                }
            }

            // THE ENEMY-SIDE TWIN OF THE CORNER-CUT CHECK, ON THE SAME RETURNED PATH. See
            // `PathStats.BodyZoneNodes`: the emitter pad's claim is "the route goes around a body
            // rather than through it", and this reads that claim off the path instead of inferring it
            // from `pathcost` and `pathlen`, which a pad that costs nothing moves in the same
            // direction. A node whose centre is inside the emitter disc the search itself costed is
            // the exact quantity E3 asserts at zero.
            //
            // IT READS THE SAME CELL FIELD THE EDGE COST READ, so the counter and the search cannot
            // disagree about what "inside a disc" means -- which is the failure a re-derived distance
            // test would have introduced the moment one of the two changed.
            // AND THE FARMER'S OWN TARGET IS EXEMPT, BECAUSE A ROUTE THAT ENDS THERE MUST END INSIDE
            // ITS EMITTER DISC. This is not a weakening of E3; it is E3 being asked the right
            // question on a fixture it was not written for. The claim is "the route goes AROUND a
            // body rather than THROUGH it", and a body the route is trying to reach is not something
            // it can go around. With the farmer's point goal the target's own disc covers the last
            // node of every successful search -- `farm` measured a non-zero count on all 162 frames
            // it had a route -- and without this exemption the check would be permanently red on
            // exactly the fixtures that exercise the farmer, which is how an invariant gets ignored.
            //
            // EVERY OTHER BODY IS STILL COUNTED, INCLUDING ONE STANDING NEXT TO THE TARGET, so the
            // property the counter exists for is intact: put a mob between the player and the target
            // and the route still may not pass through it.
            bool exemptTarget = _pointTarget;
            for (int i = 0; i < _pathCount; i++)
            {
                if (BodyCostAt(WorldX(_pathIndex[i]), WorldY(_pathIndex[i])) <= 0.0f)
                {
                    continue;
                }
                if (exemptTarget && BodyIsTheTarget(WorldX(_pathIndex[i]), WorldY(_pathIndex[i])))
                {
                    continue;
                }
                _bodyZoneNodes++;
                _stats.BodyZoneNodes++;
            }

            _length = length;
            _cost = _costScore[target];
            _reason = PathReason.Found;
            return true;
        }

        /// <summary>
        /// OCTILE DISTANCE TO THE TARGET -- the exact cost of an unobstructed 8-connected route, so
        /// a lower bound on every real one, so A* still returns an optimal path.
        ///
        /// IT REPLACED THE STRAIGHT-LINE DISTANCE, AND THE REASON IS A MEASURED FAILURE RATHER THAN
        /// TIDINESS. The Euclidean distance was admissible and therefore correct, and it was also
        /// LOOSE: on an 8-connected grid the cheapest route to a diagonal offset is not the straight
        /// line, it is the staircase, whose cost is `max(dx,dy) + (sqrt(2)-1) * min(dx,dy)` -- up to
        /// about 8 % above the straight line. A loose heuristic expands the whole band of cells whose
        /// f-value ties, and this file's `PathNodeCap` (1 200) then refuses the search: no path, so
        /// the path term contributes nothing and the goal term presses the wall. That is the operator's
        /// "it does not path around walls", and it is `PLAN-AUTOFARM.md` section 14.12(b)'s
        /// `nodecap 1050 of 2355 frames` on the River Maze run.
        ///
        /// THE MEASUREMENT (`docs/hook/general/RESEARCH-PATHFINDING.md` section 3, reproduced by
        /// `hook/work/path-research/experiment.py`): the shipped search, on 120 synthetic 128x128
        /// organic maps at the shipped cap of 1 200 nodes -- which is `GridRadius 64` doubled, the
        /// adapter's real window -- found a path on 90 with this file's old Euclidean heuristic and
        /// on 111 with octile, and the latter expanded 409 nodes on average against 656. Both
        /// returned the same optimal cost in every case (cost/opt 1.0000); with the cap lifted the
        /// Euclidean search found all 120, which is the proof that the cap was never the disease.
        ///
        /// IT STAYS ADMISSIBLE AND CONSISTENT. The search charges exactly 1 for a cardinal step and
        /// `DiagonalStep` for a diagonal one, and the danger term only ever ADDS to an edge -- so the
        /// octile distance is still a lower bound on the remaining true cost, and it still satisfies
        /// the triangle inequality with those same step costs. `D` in the textbook form is therefore
        /// 1.0, the minimum possible tile cost, which is the condition an admissible heuristic has to
        /// meet; nothing in the cost model has to change for this.
        ///
        /// WHAT IT REPLACES AND WHAT IT DOES NOT. This is a tighter lower bound built from the search's
        /// own step costs -- it equals the straight line only for a pure cardinal or pure diagonal
        /// offset, and is above it everywhere else -- not a second opinion about the shape of the
        /// answer: no tie-break, no weight, no change to the cost model or the waypoint rule. A
        /// WEIGHTED heuristic (`epsilon > 1`) would cut the expansion count further -- about 212 nodes
        /// at 1.2 on the same maps, for 0.7 % longer paths -- and it is deliberately NOT used, because
        /// this heuristic knows nothing about the danger term that the cost does include: a weight
        /// would let the search prefer a shorter route that passes nearer a hazard. That trade is a
        /// safety question, and it is not this change's.
        ///
        /// THERE IS NO TIE-BREAK TOWARD THE GOAL RAY, AND ITS ABSENCE IS A DECISION RATHER THAN AN
        /// OMISSION. `HANDOFF-DIRECTED-DODGE.md` section 4.2 suggests one, to make the path "go around
        /// rather than go wide". A tie-break changes WHICH of several equal-cost paths is returned,
        /// which is a second opinion about the shape of the answer riding on top of the search -- and
        /// the search already has a shape opinion, in `StepCostWeight`. Adding a second before the
        /// first has been measured would leave no way to attribute a change to either. It is the first
        /// thing to try if the measured paths go wider than the operator wants.
        /// </summary>
        private float Heuristic(int index, int target)
        {
            int ax = index % _gridW;
            int ay = index / _gridW;
            int bx = target % _gridW;
            int by = target / _gridW;
            int dx = ax > bx ? ax - bx : bx - ax;
            int dy = ay > by ? ay - by : by - ay;
            int lo = dx < dy ? dx : dy;
            int hi = dx < dy ? dy : dx;
            return hi + ((DiagonalStep - 1.0f) * lo);
        }

        /// <summary>
        /// The danger of being at a world position at a given time, in world units of cost.
        ///
        /// IT INTERPOLATES BETWEEN SAMPLES RATHER THAN SNAPPING TO ONE. A bullet sampled at 30 ms
        /// covers up to 0.72 units between knots at 24 units/s, which is larger than the collision
        /// disc -- so a cell tested against the nearest knot alone can read "clear" for a bullet that
        /// is crossing it. The two knots either side are interpolated by time, which is the same
        /// one-clock model `PlanWalk` walks on.
        /// </summary>
        private float DangerAt(float x, float y, float seconds)
        {
            float worst = BodyCostAt(x, y);
            for (int i = 0; i < _threatCount; i++)
            {
                Trajectory t = _threats[i];
                float near = _threatNear[i];
                if (near <= 0.0f)
                {
                    continue;
                }
                float dx0 = t.Xs[0] - x;
                float dy0 = t.Ys[0] - y;
                if ((dx0 * dx0) + (dy0 * dy0) > near * near)
                {
                    // Cheap early-out against the FIRST sample only. It is not the bound test -- the
                    // bound is per-sample and is done inside the loop below -- it is the common case:
                    // most cells are far from most bullets, and one subtraction pair per threat is all
                    // those cells cost.
                    continue;
                }

                float radius = _threatRadius[i];
                float stepMs = _threatStepMs[i];
                int samples = _threatSamples[i];
                if (samples < 1 || t == null)
                {
                    // UNREACHABLE BY CONSTRUCTION -- `BuildDangerEnvelope` only admits a trajectory with
                    // `Count > 0` -- and written anyway because the alternative to a guard here is an
                    // index of -1 on the game's frame path. The cost is one compare per threat per node.
                    continue;
                }
                int idx = (int)((seconds * 1000.0f) / stepMs);
                if (idx < 0)
                {
                    idx = 0;
                }
                if (idx >= samples - 1)
                {
                    // PAST THE END OF THE SAMPLES IS NOT EXTRAPOLATED. The sampler freezes a bullet at
                    // its last sample when its family declares the shot finished, and inventing motion
                    // beyond that is inventing danger -- the same rule `Trajectory.Alive` and the
                    // trust prefix already apply.
                    idx = samples - 1;
                }
                float fx = t.Xs[idx];
                float fy = t.Ys[idx];
                if (idx < samples - 1)
                {
                    float frac = ((seconds * 1000.0f) - (idx * stepMs)) / stepMs;
                    if (frac < 0.0f) { frac = 0.0f; }
                    if (frac > 1.0f) { frac = 1.0f; }
                    fx += (t.Xs[idx + 1] - fx) * frac;
                    fy += (t.Ys[idx + 1] - fy) * frac;
                }

                float dx = fx - x;
                float dy = fy - y;
                float cellDist = (float)Math.Sqrt((dx * dx) + (dy * dy));
                if (cellDist >= near)
                {
                    continue;
                }
                // Linear in the excess, saturating at 1 for a cell the bullet's own body covers.
                float penalty = cellDist <= radius ? 1.0f : (near - cellDist) / (near - radius);
                if (penalty > worst)
                {
                    worst = penalty;
                }
            }
            return worst;
        }

        // ===================================================================================
        // Grid addressing, in the game's own convention
        // ===================================================================================

        /// <summary>Cell index of a world position, or -1 outside the window. The truncation is the game's.</summary>
        private int IndexOf(float worldX, float worldY)
        {
            int cx = (int)worldX - _grid.OriginX;
            int cy = (int)worldY - _grid.OriginY;
            if (cx < 0 || cy < 0 || cx >= _gridW || cy >= _gridH)
            {
                return -1;
            }
            return (cy * _gridW) + cx;
        }

        /// <summary>
        /// How many cells a POINT goal may be pulled aside to find walkable ground. Three is a tile
        /// and a bit: enough for an object's footprint (a portal, a mob over a corner) and small
        /// enough that "beside the goal" cannot become "on the other side of the wall it was
        /// adjacent to".
        /// </summary>
        private const int PathPointSnapCells = 3;

        /// <summary>
        /// The nearest walkable cell to <paramref name="index"/>, searched in rings so the first
        /// ring with a hit is the nearest. See the call site: a point goal on a solid cell is
        /// "end beside it", not `NoTarget`.
        ///
        /// THE RING LIMIT IS A PARAMETER BECAUSE THE GOAL ITSELF DECIDES HOW FAR IS NEAR ENOUGH. A
        /// portal or a mob is an object standing on a tile, so `PathPointSnapCells` is the whole
        /// story; a TRAVEL WAYPOINT is a blind point 25 units out and is routinely inside the map's
        /// void, and three cells of tolerance turned that into `NoTarget` on 327 of one live
        /// session's 868 searches -- invisible in the report, because `NoTarget` had no counter --
        /// with the character walking into the wall for the rest of the freeze. The wider search
        /// below finds the nearest walkable cell on the way to it, which is a route the character can
        /// actually take.
        ///
        /// THE RING IS WALKED AS A PERIMETER AND NOT AS A SQUARE, which is a frame-budget fact and
        /// not a style choice: testing the whole `(2r+1)^2` box per ring is O(r^3) to reach ring r,
        /// and the wide search can reach ring 64 -- two and a half million cell reads, several
        /// milliseconds, on every frame whose goal is in a wall. The perimeter version is O(r^2)
        /// summed, about four thousand reads at ring 32 and sixteen thousand at ring 64, and it
        /// visits each cell exactly once.
        /// </summary>
        private bool TrySnapToWalkable(int index, int maxRings, out int snapped)
        {
            snapped = -1;
            if (index < 0 || _grid.Cells == null)
            {
                return false;
            }
            int cx = index % _gridW;
            int cy = index / _gridW;
            if (maxRings < 1)
            {
                maxRings = 1;
            }
            for (int ring = 1; ring <= maxRings; ring++)
            {
                int best = -1;
                int bestD2 = int.MaxValue;
                int x0 = cx - ring;
                int x1 = cx + ring;
                int y0 = cy - ring;
                int y1 = cy + ring;
                // The two horizontal runs of the ring, then the two vertical ones without their
                // corners (already tested by the runs above).
                for (int x = x0; x <= x1; x++)
                {
                    Consider(x, y0, cx, cy, ref best, ref bestD2);
                    Consider(x, y1, cx, cy, ref best, ref bestD2);
                }
                for (int y = y0 + 1; y < y1; y++)
                {
                    Consider(x0, y, cx, cy, ref best, ref bestD2);
                    Consider(x1, y, cx, cy, ref best, ref bestD2);
                }
                if (best >= 0)
                {
                    snapped = best;
                    return true;
                }
            }
            return false;
        }

        /// <summary>One cell of a snap ring, if it is inside the window and walkable.</summary>
        private void Consider(int x, int y, int cx, int cy, ref int best, ref int bestD2)
        {
            if (x < 0 || y < 0 || x >= _gridW || y >= _gridH)
            {
                return;
            }
            int cell = (y * _gridW) + x;
            if (_grid.Cells[cell] != 0)
            {
                return;
            }
            int dx = x - cx;
            int dy = y - cy;
            int d2 = (dx * dx) + (dy * dy);
            if (d2 < bestD2)
            {
                bestD2 = d2;
                best = cell;
            }
        }

        private bool WalkableIndex(int index)
        {
            return _grid.Cells[index] == 0;
        }

        private float WorldX(int index)
        {
            return _grid.OriginX + (index % _gridW) + 0.5f;
        }

        private float WorldY(int index)
        {
            return _grid.OriginY + (index / _gridW) + 0.5f;
        }

        // ===================================================================================
        // The open set: a binary heap over (cell, key)
        // ===================================================================================

        private void HeapPush(int cell, float key)
        {
            if (_heapCount >= _heap.Length)
            {
                return;   // the buffer is sized for every cell; this cannot happen, and refusing beats growing
            }
            int i = _heapCount++;
            _heap[i] = cell;
            _heapKey[i] = key;
            while (i > 0)
            {
                int parent = (i - 1) / 2;
                if (_heapKey[parent] <= _heapKey[i])
                {
                    break;
                }
                Swap(i, parent);
                i = parent;
            }
        }

        private int HeapPop()
        {
            int top = _heap[0];
            _heapCount--;
            if (_heapCount > 0)
            {
                _heap[0] = _heap[_heapCount];
                _heapKey[0] = _heapKey[_heapCount];
                int i = 0;
                for (;;)
                {
                    int left = (2 * i) + 1;
                    int right = left + 1;
                    int smallest = i;
                    if (left < _heapCount && _heapKey[left] < _heapKey[smallest])
                    {
                        smallest = left;
                    }
                    if (right < _heapCount && _heapKey[right] < _heapKey[smallest])
                    {
                        smallest = right;
                    }
                    if (smallest == i)
                    {
                        break;
                    }
                    Swap(i, smallest);
                    i = smallest;
                }
            }
            return top;
        }

        private void Swap(int a, int b)
        {
            int c = _heap[a];
            _heap[a] = _heap[b];
            _heap[b] = c;
            float k = _heapKey[a];
            _heapKey[a] = _heapKey[b];
            _heapKey[b] = k;
        }

        private static double Elapsed(long startTicks)
        {
            return (System.Diagnostics.Stopwatch.GetTimestamp() - startTicks)
                 * (1000000.0 / System.Diagnostics.Stopwatch.Frequency);
        }
    }
}

