// DodgeLoop.cs -- the live seam: read the probe, decide, write two cells.
//
// THE SHAPE OF THIS FILE, AND WHY IT IS THIS SMALL.
//
// The decision is `DodgeSolver.Decide`, compiled from `hook/managed/Drelay.Bootstrap` -- the
// same source file the legacy hook used and the offline harness tests.  This file is the
// adapter the AOT build did not have: it turns the probe's two shared blocks into the
// solver's plain-data snapshot, and it honours the solver's answer at the only two cells the
// probe exposes (`cmdAngle`, `cmdSteer`).
//
// THE FOUR THINGS THE HOST MUST GET RIGHT, because each one is a way a dodge can be worse
// than no dodge:
//
//   1. IT RELEASES THE COMMAND ON EVERY EXIT PATH.  `cmdSteer` is a held request, not an
//      edge: a host that dies with it set leaves the character walking in the last heading
//      forever.  The `finally` releases, Ctrl+C is handled, and an abort path releases too.
//
//   2. IT DOES NOT COMMAND WITHOUT AN ACTUATOR.  `hookState` 1 is the movement-integrator
//      detour; writing a heading with no hook is a lie the log would record as a decision.
//      The live loop refuses to start, and `--dry-run` is the way to decide without acting.
//
//   3. A STALE SNAPSHOT IS `Degraded`, NOT "no threat".  A probe that stopped publishing
//      must not read as a clear frame -- the solver already has `DodgeAction.Degraded` for
//      exactly this, and the host maps it to "hold no heading".
//
//   4. IT REPORTS WHAT IT DID.  One line per decision in a durable log, with the solver's
//      own reason, candidate counts and durability, so a run can be read afterwards instead
//      of remembered.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Threading;
using Drelay.Bootstrap;

namespace Drelay.DodgeHost
{
    public sealed class DodgeLoop
    {
        private readonly HostOptions _options;
        private readonly DodgeSolver _solver;
        private readonly DodgeSnapshot _snapshot = new DodgeSnapshot();
        private readonly ThreatBook _book = new ThreatBook();
        private readonly double _epoch;

        private IStateChannel _state;
        private ISpawnChannel _ring;
        private IHitChannel _hits;
        private ProjMemBlock _projMem;
        private readonly LiveThreatBook _live = new LiveThreatBook();
        private ProjMemSnapshot _pmSnapshot;
        private string _sensorName = "ring";
        private long _pmReadFails;
        private byte[] _gridCells;
        private float _lastPlayerX;
        private float _lastPlayerY;
        private double _lastPlayerSeconds;
        private bool _havePlayerSample;
        private StreamWriter _log;
        private volatile bool _stop;
        private bool _ownsState;
        private bool _ownsRing;
        private bool _ownsHits;
        private bool _ownsProjMem;

        private long _frames;
        private long _moves;
        private long _stands;
        private long _escapes;
        private long _degraded;
        private long _noThreat;
        private long _logLines;
        private long _threatFrames;
        private long _hitsSeen;
        private long _hitsMatched;
        private long _hitsOwn;
        private double _lastSummarySeconds;
        private readonly Liveness _liveness = new Liveness();

        public DodgeLoop(HostOptions options)
        {
            _options = options;
            _solver = new DodgeSolver(ConfigFor(options));
            _epoch = Stopwatch.GetTimestamp() / (double)Stopwatch.Frequency;
        }

        /// <summary>
        /// The solver's configuration for this host.  It starts from a named preset -- the same
        /// tuned values the legacy hook ships -- and changes only the four numbers that are
        /// properties of this sensor rather than preferences: the sample grid, the horizon, and
        /// the radius the game would otherwise have supplied.
        /// </summary>
        public static DodgeConfig ConfigFor(HostOptions options)
        {
            DodgeConfig config = DodgeConfig.Preset(options.Preset);
            config.PathEnable = true;          // the real preset; with no grid it degrades to NoGrid
            config.FarmMode = false;
            config.SampleCount = options.Samples;
            config.SampleStepMs = (float)options.StepMs;
            config.HorizonMs = (float)(options.Samples * options.StepMs);
            if (config.TrustSeconds > config.HorizonMs / 1000.0f)
            {
                config.TrustSeconds = config.HorizonMs / 1000.0f;
            }
            config.DefaultPlayerRadius = (float)options.PlayerRadius;
            return config;
        }

        /// <summary>
        /// The host's half of `DodgeAction`: only `Move` is a command.  `stand`/`StandSafe`/
        /// `StandWalkOn` mean "hold no heading" so the client's own input is untouched, and
        /// `Escape`/`Degraded` must not be turned into a heading either.  This is a static
        /// because the offline checks assert it without a memory map.
        /// </summary>
        public static bool ShouldSteer(DodgeDecision decision)
        {
            return decision.Action == DodgeAction.Move;
        }

        private double NowSeconds => Stopwatch.GetTimestamp() / (double)Stopwatch.Frequency;

        /// <summary>Seconds since this host started.  The clock the solver and the logs use;
        /// the absolute clock is only for `ProjRec.qpc`, which is time since boot.</summary>
        private double RelSeconds => NowSeconds - _epoch;

        /// <summary>
        /// The wire's health is a signed varint, and the probe publishes it unchanged.  A
        /// client that has not received a health update yet reports a negative value (measured:
        /// -11 at the start of the first dungeon run, logged as 4294967285), so a negative is
        /// "unknown" and must not read as a living player with four billion HP.
        /// </summary>
        internal static int HealthOf(SharedState st)
        {
            return st.Health < 0 ? 0 : st.Health;
        }

        public int RunLive()
        {
            if (!Open())
            {
                Close();
                return 2;
            }

            try
            {
                SharedState st = _state.Read();
                if (!st.Valid)
                {
                    Console.Error.WriteLine(
                        "drelayState is not the probe's block (magic 0x{0:X8}); is DrelayState.dll injected?",
                        st.Magic);
                    return 4;
                }
                if (st.HookState != 1)
                {
                    if (!_options.DryRun)
                    {
                        Console.Error.WriteLine(
                            "the movement integrator is not hooked (hookState={0}); " +
                            "start the probe with hook=1 or run --dry-run", st.HookState);
                        return 3;
                    }
                    Console.Error.WriteLine(
                        "warning: hookState={0}; --dry-run set, so nothing will be written", st.HookState);
                }

                Console.Error.WriteLine(
                    "dodge host: {0} Hz, preset={1}, speed={2}, playerR={3}, bulletR={4}, dry-run={5}",
                    _options.Hz.ToString("0", CultureInfo.InvariantCulture),
                    _options.Preset,
                    _options.Speed.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.PlayerRadius.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.BulletRadius.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.DryRun);

                return Loop();
            }
            finally
            {
                Release();
                Close();
            }
        }

        /// <summary>
        /// `DodgeHost sim`: the same loop against a synthetic probe, in this process.
        ///
        /// WHY THIS EXISTS.  The live loop is the part a unit test cannot reach through the
        /// solver alone: the polling, the staleness guard, the publish/release transitions and
        /// the shutdown path.  The memory-mapped blocks are the one thing this does not exercise
        /// -- `read` does that, and a live run does both.
        /// </summary>
        public int RunSim()
        {
            if (_options.Seconds <= 0.0) _options.Seconds = 3.0;
            SyntheticProbe probe = new SyntheticProbe(_options);
            _state = probe;
            _ring = probe;
            _ownsState = false;
            _ownsRing = false;
            try
            {
                int rc = Loop();
                bool ok = rc == 0
                          && _moves > 0
                          && probe.SteerEver
                          && !probe.SteerAtEnd
                          && _frames > 50
                          && _threatFrames > 0;
                Console.WriteLine(
                    "sim: exit={0} frames={1} moves={2} stand={3} escape={4} degraded={5} threatFrames={6} steerSaw={7} steerAtEnd={8} angle={9:0.000}",
                    rc, _frames, _moves, _stands, _escapes, _degraded, _threatFrames,
                    probe.SteerEver, probe.SteerAtEnd, probe.LastAngle);
                Console.WriteLine(ok ? "sim PASS" : "sim FAIL");
                return ok ? 0 : 1;
            }
            finally
            {
                Release();
                Close();
            }
        }

        /// <summary>`DodgeHost read`: the seam, the ring and one decision, no writes.</summary>
        public int RunRead()
        {
            if (!Open(requireRing: false, requireHits: false, writable: false))
            {
                Close();
                return 2;
            }
            try
            {
                SharedState st = _state.Read();
                Console.WriteLine("state");
                Console.WriteLine("  magic        0x{0:X8} {1}", st.Magic, st.Valid ? "(DRST)" : "(NOT THE PROBE)");
                Console.WriteLine("  pid          {0}", st.Pid);
                Console.WriteLine("  frames       {0}", st.Frames);
                Console.WriteLine("  wire frames  send {0}  recv {1}   (monotonic; the liveness counters)", st.SendFrames, st.RecvFrames);
                Console.WriteLine("  player       ({0:N3}, {1:N3})", st.PlayerX, st.PlayerY);
                Console.WriteLine("  moveSeq      {0}", st.MoveSeq);
                Console.WriteLine("  health       {0}/{1}", HealthOf(st), st.MaxHealth < 0 ? 0 : st.MaxHealth);
                Console.WriteLine("  hookState    {0}   (1 = the movement integrator is hooked)", st.HookState);
                Console.WriteLine("  hookHits     {0}", st.HookHits);
                Console.WriteLine("  driveWrites  {0}", st.DriveWrites);
                Console.WriteLine("  cmdAngle     {0:N4}  cmdSteer {1}", st.CmdAngle, st.CmdSteer);
                Console.WriteLine("  steerCopies  {0}  playerPosOk {1}", st.SteerCopies, st.PlayerPosOk);
                Console.WriteLine("  input        angle {0:N4}  moving {1}  valid {2}",
                    st.InputAngle, st.InputMoving, st.InputValid);

                if (_ring == null)
                {
                    Console.WriteLine("ring          NOT FOUND (the dodge needs capture=1)");
                }
                else
                {
                    Console.WriteLine("ring");
                    Console.WriteLine("  pid {0}  head {1}  spawns {2}  frames {3}  rejected {4}",
                        _ring.Pid, _ring.Head, _ring.Spawns, _ring.Frames, _ring.Rejected);
                }
                if (_hits == null)
                {
                    Console.WriteLine("hits          NOT FOUND (rebuild the probe: ProjHit 0x66)");
                }
                else
                {
                    Console.WriteLine("hits");
                    Console.WriteLine("  pid {0}  head {1}  hits {2}  frames {3}  rejected {4}",
                        _hits.Pid, _hits.Head, _hits.Hits, _hits.Frames, _hits.Rejected);
                }
                if (_projMem == null)
                {
                    Console.WriteLine("projmem       NOT FOUND (the probe needs projmem=1)");
                }
                else
                {
                    ProjMemSnapshot pm;
                    string pmError;
                    if (_projMem.TryRead(out pm, out pmError))
                    {
                        Console.WriteLine("projmem");
                        Console.WriteLine(
                            "  state {0}  mt 0x{1:X8}  count {2}  nodes {3}  frames {4}",
                            pm.State, pm.Mt, pm.Count, pm.Nodes, pm.Frames);
                    }
                    else
                    {
                        Console.WriteLine("projmem       unreadable: {0}", pmError);
                    }
                }

                if (!st.Valid)
                {
                    return 4;
                }

                // Prime at the start of the retained window and ingest it, so the decision
                // describes the live two seconds rather than an empty book.
                double now = NowSeconds;
                if (_ring != null)
                {
                    _book.Prime(Math.Max(0, _ring.Head - ProjectileRing.Capacity));
                    _book.Ingest(_ring, Stopwatch.Frequency, _options);
                }
                if (_hits != null)
                {
                    _book.PrimeHits(Math.Max(0, _hits.Head - HitRing.Capacity));
                    ResolveHits(st, echo: true);
                }
                if (_ring != null)
                {
                    _book.Expire(now, _options);
                }
                UpdateSensor(st, now, echo: true);

                BuildSnapshot(st, now, 1.0 / _options.Hz, stale: false);
                DodgeDecision d = _solver.Decide(_snapshot);
                PrintThreats();
                PrintDecisionHeader();
                PrintDecision(0, d, RelSeconds);
                DumpThreats(d);
                return 0;
            }
            finally
            {
                Close();
            }
        }

        private int Loop()
        {
            double start = NowSeconds;
            double interval = 1.0 / _options.Hz;
            double next = start;
            double last = start;
            DodgeDecision lastDecision = default(DodgeDecision);

            SharedState first = _state.Read();
            // Start at the beginning of the ring's retained window, not at `head`: a host that
            // starts while a volley is already in the air must see it.  Age is what makes that
            // safe -- the book expires everything past `--max-age` on the first ingest, so this
            // replays at most the two seconds the ring still holds, not the run before it.
            long head = _ring == null ? 0 : _ring.Head;
            _book.Prime(Math.Max(0, head - ProjectileRing.Capacity));
            if (_hits != null)
            {
                _book.PrimeHits(Math.Max(0, _hits.Head - HitRing.Capacity));
            }
            _liveness.Prime(start, first.MoveSeq, first.SendFrames, first.RecvFrames);
            _lastSummarySeconds = start;
            Console.CancelKeyPress += OnCancel;

            while (!_stop)
            {
                double now = NowSeconds;
                SharedState st = _state.Read();
                if (!st.Valid)
                {
                    Console.Error.WriteLine("drelayState lost its magic mid-run; stopping and releasing");
                    Release();
                    return 4;
                }

                LivenessState live = _liveness.Update(now, st.MoveSeq, st.SendFrames, st.RecvFrames);
                bool stale = live == LivenessState.Stale;
                if (live == LivenessState.Abort)
                {
                    Console.Error.WriteLine("the probe has published nothing for 6 s; stopping and releasing");
                    Release();
                    return 5;
                }

                double dt = now - last;
                last = now;
                if (dt < 1.0 / 240.0) dt = 1.0 / 240.0;
                if (dt > 1.0 / 30.0) dt = 1.0 / 30.0;
                if (_ring != null)
                {
                    _book.Ingest(_ring, Stopwatch.Frequency, _options);
                }
                if (_hits != null)
                {
                    ResolveHits(st, echo: false);
                }
                if (_ring != null)
                {
                    _book.Expire(now, _options);
                }
                UpdateSensor(st, now, echo: false);
                BuildSnapshot(st, now, dt, stale);
                if (_snapshot.Threats.Count > 0) _threatFrames++;
                DodgeDecision decision = _solver.Decide(_snapshot);
                lastDecision = decision;
                Publish(decision);

                _frames++;
                Count(decision);
                WriteDecision(decision, st, stale);
                DumpThreats(decision);

                if (!_options.Quiet && now - _lastSummarySeconds >= 1.0)
                {
                    _lastSummarySeconds = now;
                    PrintSummary(decision, st);
                }

                if (_options.Seconds > 0.0 && (now - start) >= _options.Seconds)
                {
                    break;
                }

                next += interval;
                if (next < now) next = now + interval;
                SleepUntil(next);
            }

            if (!_options.Quiet) PrintSummary(lastDecision, _state.Read());
            return 0;
        }

        /// <summary>
        /// Sleeps to an absolute time on the host's own clock.  `Thread.Sleep` alone rounds up
        /// to the Windows timer quantum (~15.6 ms), which would turn a 50 Hz host into a 32 Hz
        /// one; the last two milliseconds are spun so the decision cadence is the requested one.
        /// The loop budgets 50 us of CPU per frame, so this is not a busy wait of consequence.
        /// </summary>
        private void SleepUntil(double targetSeconds)
        {
            while (true)
            {
                double remaining = targetSeconds - NowSeconds;
                if (remaining <= 0.0) return;
                if (remaining > 0.0025) Thread.Sleep((int)((remaining - 0.0015) * 1000.0));
                else Thread.SpinWait(200);
            }
        }

        private void Publish(DodgeDecision decision)
        {
            if (_options.DryRun) return;
            bool steer = ShouldSteer(decision);
            if (steer)
            {
                _state.SetCommand(decision.HeadingRadians, true);
            }
            else
            {
                _state.StopSteering();
            }
        }

        private void BuildSnapshot(SharedState st, double nowSeconds, double dt, bool stale)
        {
            _snapshot.Clear();
            _snapshot.Frame = _frames;
            _snapshot.ClockMs = (float)((nowSeconds - _epoch) * 1000.0);
            _snapshot.FrameSeconds = (float)dt;
            _snapshot.Stale = stale;

            // THE PLAYER POSITION IS THE LIVE ONE WHEN THE MEMORY WALK HAS IT.  `drelayState`
            // carries the 5 Hz `Move` sample, which can be 200 ms stale; `drelayProjMem`
            // publishes the position read from the player object on the client's own tick.
            // The solver's whole geometry starts here, so using the stale one shifts every
            // candidate and every threat by up to two units.
            float px = st.PlayerX;
            float py = st.PlayerY;
            if (_pmSnapshot != null && _pmSnapshot.State == 2 &&
                (_pmSnapshot.PlayerX != 0.0f || _pmSnapshot.PlayerY != 0.0f))
            {
                px = _pmSnapshot.PlayerX;
                py = _pmSnapshot.PlayerY;
            }

            PlayerView p = default(PlayerView);
            p.X = px;
            p.Y = py;
            p.Radius = (float)_options.PlayerRadius;
            p.Health = HealthOf(st);
            p.SpeedPerSecond = (float)_options.Speed;
            p.Moving = false;
            p.IntentValid = false;    // no player intent on this seam, and zero is a legal heading
            p.IntentRadians = 0.0f;
            p.CourseValid = false;
            p.Dead = HealthOf(st) == 0;  // the wire's health is the honest death gate; a dead player cannot steer
            p.SafeWorld = false;

            // THE FORWARD GOAL, WHICH IS WHAT TURNS THE PATHFINDER ON.  The old adapter
            // resolved it from two measurements: the player's held direction when
            // `GameInput.Moving` was set, and the world course (the body's own displacement)
            // otherwise.  The probe now publishes the pre-command input (`inputAngle` read at
            // the top of the integrator detour), so the host gets the same first choice; the
            // course is measured from the live player position, which is world-space and
            // needs no camera-rotation conversion.
            bool walking = st.InputValid != 0 && st.InputMoving != 0;
            if (walking)
            {
                p.IntentRadians = Normalize(st.InputAngle);
                p.IntentValid = true;
                p.Moving = true;
            }

            double sampleDt = nowSeconds - _lastPlayerSeconds;
            if (_havePlayerSample && sampleDt > 1e-4 && sampleDt < 0.5)
            {
                float dx = px - _lastPlayerX;
                float dy = py - _lastPlayerY;
                double speed = Math.Sqrt((dx * dx) + (dy * dy)) / sampleDt;
                // A teleport is not a course, and a 0.02-unit jitter is not motion.  The
                // bounds are the old adapter's `MinStepForSpeed`/`MaxStepForSpeed`/
                // `MinSpeed`/`MaxSpeed`, restated here because this is a different clock.
                if (speed >= 0.5 && speed <= 40.0 && ((dx * dx) + (dy * dy)) >= 0.0004f)
                {
                    p.CourseRadians = (float)Math.Atan2(dy, dx);
                    p.CourseValid = true;
                    p.Moving = true;
                }
            }
            _lastPlayerX = px;
            _lastPlayerY = py;
            _lastPlayerSeconds = nowSeconds;
            _havePlayerSample = true;

            _snapshot.Player = p;
            _snapshot.Grid = GridFor(px, py);

            if (_sensorName == "live")
            {
                _live.Fill(_snapshot, nowSeconds, _options);
            }
            else if (_options.Sensor != "live" && _ring != null)
            {
                // `--sensor live` never falls back: while it waits for the walk, an empty
                // threat set is the honest answer, not the wire's modelled ghosts.
                _book.Fill(_snapshot, nowSeconds, _options);
            }
        }

        /// <summary>
        /// The collision window the solver's pathfinder searches.  It is all-walkable on
        /// purpose: this seam has no terrain reader yet, so `Present` with zero cells is
        /// exactly the "no evidence of a blocker" answer the solver used to get from a missing
        /// grid -- but now the planner runs and its spacetime danger field can route the
        /// forward goal around projectiles.  It is a local window centred on the player, the
        /// same shape the old adapter copied from the client; a real terrain window can
        /// replace the array without changing the decision path.
        /// </summary>
        private CollisionWindow GridFor(float px, float py)
        {
            if (!string.Equals(_options.GridMode, "open", StringComparison.Ordinal))
            {
                return default(CollisionWindow);
            }
            int radius = _options.GridRadius;
            int size = 2 * radius;
            if (_gridCells == null || _gridCells.Length != size * size)
            {
                _gridCells = new byte[size * size];
            }
            CollisionWindow grid = default(CollisionWindow);
            grid.Present = true;
            grid.OriginX = (int)px - radius;
            grid.OriginY = (int)py - radius;
            grid.Width = size;
            grid.Height = size;
            grid.Cells = _gridCells;
            return grid;
        }

        /// <summary>A world heading in `(-pi, pi]`; the solver treats every angle as legal, so
        /// this is only to keep a logged intent readable.</summary>
        private static float Normalize(float radians)
        {
            return (float)Math.Atan2(Math.Sin(radians), Math.Cos(radians));
        }

        /// <summary>
        /// Chooses the threat source for this tick.  `drelayProjMem` is usable once the walk
        /// is armed (`state 2`) and has learned a MethodTable: before that it publishes an
        /// empty set, and switching to it would blind the host while the class is still being
        /// learned.  So `auto` keeps the wire model until the live reader is ready, then uses
        /// live exclusively (including an empty live set -- "no bullets" is a fact, while the
        /// ring may still hold ghosts).  A probe that drops back to discovering hands control
        /// back to the ring rather than freezing the host's threat set.
        /// </summary>
        private void UpdateSensor(SharedState st, double nowSeconds, bool echo)
        {
            if (_options.Sensor == "ring")
            {
                SetSensor("ring", echo);
                return;
            }
            if (_projMem == null)
            {
                // `--sensor live` without the block is refused in Open(); this is the auto
                // path with a probe that has projmem=0.
                SetSensor(_options.Sensor == "live" ? "live-wait" : "ring", echo);
                return;
            }

            ProjMemSnapshot pm;
            string error;
            if (!_projMem.TryRead(out pm, out error))
            {
                _pmReadFails++;
                // A torn read is retried by TryRead itself; this is the fallback when the
                // probe is not writing at all.  Keep the previous live set for one frame
                // rather than treating an unreadable block as "no bullets".
                if (echo) Console.WriteLine("projmem       unreadable: {0}", error);
                return;
            }
            _pmSnapshot = pm;

            bool usable = pm.State == 2 && pm.Mt != 0;
            if (usable)
            {
                if (_sensorName != "live")
                {
                    Console.Error.WriteLine(
                        "sensor: live projectiles (state=2 mt=0x{0:X8} nodes={1} count={2})",
                        pm.Mt, pm.Nodes, pm.Count);
                    _live.Clear();
                }
                _live.Update(pm, nowSeconds);
                SetSensor("live", echo);
            }
            else
            {
                if (_sensorName == "live")
                {
                    Console.Error.WriteLine(
                        "sensor: the live set went away (state={0} mt=0x{1:X8}); " +
                        "falling back to the wire ring", pm.State, pm.Mt);
                    _live.Clear();
                }
                SetSensor(_options.Sensor == "live" ? "live-wait" : "ring", echo);
            }
        }

        private void SetSensor(string name, bool echo)
        {
            if (_sensorName != name && echo)
            {
                Console.WriteLine("sensor        {0}", name);
            }
            _sensorName = name;
        }

        private void Count(DodgeDecision d)
        {
            switch (d.Action)
            {
                case DodgeAction.Move: _moves++; break;
                case DodgeAction.Escape: _escapes++; break;
                case DodgeAction.Degraded: _degraded++; break;
                default:
                    if (d.Reason == DodgeReason.NoThreat) _noThreat++;
                    else _stands++;
                    break;
            }
        }

        private void WriteDecision(DodgeDecision d, SharedState st, bool stale)
        {
            if (_log == null) return;
            _log.Write("dodge frame=");
            _log.Write(_frames.ToString(CultureInfo.InvariantCulture));
            _log.Write(" t=");
            _log.Write(RelSeconds.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" threats=");
            _log.Write(_snapshot.Threats.Count.ToString(CultureInfo.InvariantCulture));
            _log.Write(" action=");
            _log.Write(d.Action.ToString());
            _log.Write(" reason=");
            _log.Write(d.Reason.ToString());
            _log.Write(" heading=");
            _log.Write(d.HeadingRadians.ToString("0.0000", CultureInfo.InvariantCulture));
            _log.Write(" scale=");
            _log.Write(d.SpeedScale.ToString("0.00", CultureInfo.InvariantCulture));
            _log.Write(" admiss=");
            _log.Write(d.AdmissibleCount.ToString(CultureInfo.InvariantCulture));
            _log.Write(" eval=");
            _log.Write(d.EvaluatedCount.ToString(CultureInfo.InvariantCulture));
            _log.Write(" dur=");
            _log.Write(d.DurabilitySeconds.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" clear=");
            _log.Write(d.Clearance.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" held=");
            _log.Write(d.Held ? "1" : "0");
            _log.Write(" goal=");
            _log.Write(_solver.GoalRadians.ToString("0.0000", CultureInfo.InvariantCulture));
            _log.Write(" gsrc=");
            _log.Write(_solver.GoalSource.ToString());
            _log.Write(" path=");
            _log.Write(_solver.Path.Stats.PathsFound > 0 ? "1" : "0");
            _log.Write(" stale=");
            _log.Write(stale ? "1" : "0");
            _log.Write(" sensor=");
            _log.Write(_sensorName);
            _log.Write(" px=");
            _log.Write(_snapshot.Player.X.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" py=");
            _log.Write(_snapshot.Player.Y.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" hp=");
            _log.Write(HealthOf(st).ToString(CultureInfo.InvariantCulture));
            _log.Write(" steer=");
            _log.Write((! _options.DryRun && ShouldSteer(d)) ? "1" : "0");
            _log.Write('\n');
            _logLines++;
            if ((_logLines % 50) == 0) _log.Flush();
        }

        /// <summary>
        /// Resolves the hit ring's new records: prunes the bullets the wire says hit, and logs
        /// the host's predicted position against the player's at that instant.  Runs before
        /// expiry so a hit can still be placed against the spawn that produced it.
        /// </summary>
        private void ResolveHits(SharedState st, bool echo)
        {
            if (_hits == null) return;
            _book.IngestHits(_hits, Stopwatch.Frequency);
            IReadOnlyList<HitRec> hits = _book.NewHits;
            for (int i = 0; i < hits.Count; i++)
            {
                HitRec hit = hits[i];
                ThreatBook.HitReport report;
                bool matched = _book.TryDescribeHit(hit, st.PlayerX, st.PlayerY, _options, out report);
                // `playerproj=1` is the local player's own projectile hitting something.  It has
                // no enemy spawn to join (the client-local ids start at 0), so counting it as an
                // unmatched model measurement would hide the real ones: measured 27 of 55 hits
                // in the first dungeon run.
                bool own = hit.PlayerProj != 0;
                if (own) _hitsOwn++;
                else
                {
                    _hitsSeen++;
                    if (matched) _hitsMatched++;
                }
                string line = FormatHit(hit, report, matched);
                if (echo) Console.WriteLine(line);
                if (_log != null)
                {
                    _log.Write(line);
                    _log.Write('\n');
                    _logLines++;
                    if ((_logLines % 200) == 0) _log.Flush();
                }
            }
        }

        /// <summary>
        /// The one durable line per hit.  `pred` is the model's position for the bullet at the
        /// hit's age; `player` is where the client's own Move put the character at that
        /// instant; `gap` is therefore the model error the operator's verdict was about.  The
        /// family (`type`) and age are always printed, not only when the gap is large: the
        /// whole point is to see the distribution afterwards, and a line that changes shape at
        /// a threshold is worse to parse than one that does not.
        /// </summary>
        private string FormatHit(HitRec hit, ThreatBook.HitReport r, bool matched)
        {
            if (hit.PlayerProj != 0)
            {
                return string.Format(
                    CultureInfo.InvariantCulture,
                    "hit t={0:0.000} pid={1} oid={2} playerproj=1 own=1 player=({3:0.000},{4:0.000})",
                    RelSeconds, hit.ProjectileId, hit.ObjectId, r.PlayerX, r.PlayerY);
            }
            if (!matched)
            {
                return string.Format(
                    CultureInfo.InvariantCulture,
                    "hit t={0:0.000} pid={1} oid={2} playerproj=0 matched=0 player=({3:0.000},{4:0.000})",
                    RelSeconds, hit.ProjectileId, hit.ObjectId, r.PlayerX, r.PlayerY);
            }
            return string.Format(
                CultureInfo.InvariantCulture,
                "hit t={0:0.000} pid={1} oid={2} playerproj=0 matched=1 owner={3} type={4} " +
                "start={5} idx={6} bullet={7}/{8} age={9:0.000} speed={10:0.0#} " +
                "pred=({11:0.000},{12:0.000}) player=({13:0.000},{14:0.000}) gap={15:0.000}{16}",
                RelSeconds, hit.ProjectileId, hit.ObjectId,
                r.OwnerId, r.OwnerType, r.StartId, r.Index, r.Bullet, r.Amount,
                r.Age, r.Speed, r.PredX, r.PredY, r.PlayerX, r.PlayerY, r.Gap,
                r.Gap > 1.0f ? " far=1" : "");
        }

        /// <summary>
        /// `--dump-threats`: one line per threat per decision, so a run can be replayed
        /// afterwards against what the operator saw.  `min` is the closest the sampled path
        /// comes to the player, `heading` is the decision this frame actually took.
        /// </summary>
        private void DumpThreats(DodgeDecision decision)
        {
            if (!_options.DumpThreats) return;
            TextWriter w = _log != null ? (TextWriter)_log : Console.Out;
            IReadOnlyList<ThreatBook.ThreatInfo> infos =
                _sensorName == "live" ? _live.Info : _book.Info;
            int n = Math.Min(infos.Count, _snapshot.Threats.Count);
            for (int i = 0; i < n; i++)
            {
                ThreatBook.ThreatInfo info = infos[i];
                w.Write("threat frame=");
                w.Write(_frames.ToString(CultureInfo.InvariantCulture));
                w.Write(" t=");
                w.Write(RelSeconds.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" key=0x");
                w.Write(info.Key.ToString("X", CultureInfo.InvariantCulture));
                w.Write(" owner=");
                w.Write(info.OwnerId.ToString(CultureInfo.InvariantCulture));
                w.Write(" type=");
                w.Write(info.OwnerType.ToString(CultureInfo.InvariantCulture));
                w.Write(" start=");
                w.Write(info.StartId.ToString(CultureInfo.InvariantCulture));
                w.Write(" idx=");
                w.Write(info.Index.ToString(CultureInfo.InvariantCulture));
                w.Write(" bullet=");
                w.Write(info.Bullet.ToString(CultureInfo.InvariantCulture));
                w.Write('/');
                w.Write(info.Amount.ToString(CultureInfo.InvariantCulture));
                w.Write(" age=");
                w.Write(info.Age.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" live=(");
                w.Write(info.LiveX.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(',');
                w.Write(info.LiveY.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(") toPlayer=");
                w.Write(info.ToPlayer.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" min=");
                w.Write(info.MinDistance.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" heading=");
                w.Write(decision.HeadingRadians.ToString("0.0000", CultureInfo.InvariantCulture));
                w.Write(" src=");
                w.Write(info.Source == ThreatBook.SourceLive ? "live" : "wire");
                if (info.Source == ThreatBook.SourceLive)
                {
                    w.Write(" ser=0x");
                    w.Write(((uint)info.Serial).ToString("X8", CultureInfo.InvariantCulture));
                    w.Write(" vel=(");
                    w.Write(info.Vx.ToString("0.000", CultureInfo.InvariantCulture));
                    w.Write(',');
                    w.Write(info.Vy.ToString("0.000", CultureInfo.InvariantCulture));
                    w.Write(')');
                }
                w.Write('\n');
                _logLines++;
            }
            if (_log != null) _log.Flush();
        }

        private void PrintSummary(DodgeDecision d, SharedState st)
        {
            string line = string.Format(
                CultureInfo.InvariantCulture,
                "dodge {0,7:0.0}s sensor={1} threats={2,2} {3,-8} {4,-18} heading={5,7:0.0}deg hp={6,4} frames={7} moves={8} stand={9} escape={10} degraded={11} hits={12}({13}m)+{14}own pos=({15:0.00},{16:0.00})",
                RelSeconds, _sensorName, _snapshot.Threats.Count, d.Action, d.Reason,
                d.HeadingRadians * (180.0 / Math.PI), HealthOf(st), _frames, _moves, _stands,
                _escapes, _degraded, _hitsSeen, _hitsMatched, _hitsOwn,
                _snapshot.Player.X, _snapshot.Player.Y);
            Console.WriteLine(line);
        }

        private void PrintThreats()
        {
            Console.WriteLine("threats ({0})", _snapshot.Threats.Count);
            int shown = Math.Min(_snapshot.Threats.Count, 12);
            for (int i = 0; i < shown; i++)
            {
                Trajectory t = _snapshot.Threats[i];
                Console.WriteLine(
                    "  #{0,-2} key=0x{1:X} live=({2:N2},{3:N2}) r={4:N2} live-to-player={5:N2}",
                    i, t.Key, t.LiveX, t.LiveY, t.Radius,
                    Math.Sqrt(((t.LiveX - _snapshot.Player.X) * (t.LiveX - _snapshot.Player.X)) +
                              ((t.LiveY - _snapshot.Player.Y) * (t.LiveY - _snapshot.Player.Y))));
            }
            if (_snapshot.Threats.Count > shown)
            {
                Console.WriteLine("  ... {0} more", _snapshot.Threats.Count - shown);
            }
        }

        private static void PrintDecisionHeader()
        {
            Console.WriteLine("decision");
        }

        private static void PrintDecision(long frame, DodgeDecision d, double now)
        {
            Console.WriteLine(
                "  frame={0} t={1:0.000} {2} {3} heading={4:0.0000} scale={5:0.00} admiss={6} eval={7} dur={8:0.000} clear={9:0.000} held={10}",
                frame, now, d.Action, d.Reason, d.HeadingRadians, d.SpeedScale,
                d.AdmissibleCount, d.EvaluatedCount, d.DurabilitySeconds, d.Clearance, d.Held);
        }

        private bool Open(bool requireRing = true, bool requireHits = true, bool writable = true)
        {
            try
            {
                _state = StateBlock.Open(writable && !_options.DryRun);
                _ownsState = true;
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine("no drelayState shared block: is DrelayState.dll injected? ({0}: {1})",
                    ex.GetType().Name, ex.Message);
                return false;
            }
            try
            {
                _ring = ProjectileRing.Open();
                _ownsRing = true;
                if (_ring.Magic != ProjectileRing.MagicValue)
                {
                    Console.Error.WriteLine(
                        "drelayProjectiles magic is 0x{0:X8}, not DRPR; the ring is not the probe's",
                        _ring.Magic);
                    ((ProjectileRing)_ring).Dispose();
                    _ring = null;
                    _ownsRing = false;
                    if (requireRing) return false;
                }
            }
            catch (Exception ex)
            {
                _ring = null;
                if (requireRing)
                {
                    Console.Error.WriteLine(
                        "no drelayProjectiles block: is the probe loaded with capture=1? ({0})", ex.Message);
                    return false;
                }
            }

            // The hit ring is what removes a projectile the wire says is gone.  A live run
            // without it would dodge ghosts -- the defect this build exists to fix -- so it is
            // required there and merely reported by `read`.
            try
            {
                _hits = HitRing.Open();
                _ownsHits = true;
                if (_hits.Magic != HitRing.MagicValue)
                {
                    Console.Error.WriteLine(
                        "drelayHits magic is 0x{0:X8}, not DRHT; the ring is not the probe's", _hits.Magic);
                    ((HitRing)_hits).Dispose();
                    _hits = null;
                    _ownsHits = false;
                    if (requireHits) return false;
                }
            }
            catch (Exception ex)
            {
                _hits = null;
                if (requireHits)
                {
                    Console.Error.WriteLine(
                        "no drelayHits block: rebuild and reinject DrelayState.dll (ProjHit 0x66); " +
                        "without it a hit never removes a threat ({0})", ex.Message);
                    return false;
                }
            }

            // The live projectile snapshot.  It is optional in `auto` (the wire model is the
            // fallback while the walk learns) and required by `--sensor live`: a run that was
            // asked to read memory must not silently simulate the wire instead.
            try
            {
                _projMem = ProjMemBlock.Open();
                _ownsProjMem = true;
            }
            catch (Exception ex)
            {
                _projMem = null;
                _ownsProjMem = false;
                if (_options.Sensor == "live")
                {
                    Console.Error.WriteLine(
                        "no drelayProjMem block, but --sensor live was requested; " +
                        "start the probe with projmem=1 ({0})", ex.Message);
                    return false;
                }
                Console.Error.WriteLine(
                    "note: drelayProjMem is not published ({0}); sensor=ring", ex.Message);
            }

            if (!string.IsNullOrEmpty(_options.LogPath))
            {
                try
                {
                    string dir = Path.GetDirectoryName(Path.GetFullPath(_options.LogPath));
                    if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);
                    _log = new StreamWriter(new FileStream(_options.LogPath, FileMode.Create, FileAccess.Write, FileShare.Read));
                    _log.AutoFlush = false;
                }
                catch (Exception ex)
                {
                    Console.Error.WriteLine("cannot open the decision log {0}: {1}", _options.LogPath, ex.Message);
                    return false;
                }
            }
            return true;
        }

        private void Release()
        {
            try
            {
                if (_state != null && !_options.DryRun)
                {
                    _state.StopSteering();
                }
            }
            catch
            {
                // A release that throws must not mask the original exit.
            }
        }

        private void Close()
        {
            Console.CancelKeyPress -= OnCancel;
            if (_log != null)
            {
                try { _log.Flush(); _log.Dispose(); } catch { }
                _log = null;
            }
            if (_ring != null && _ownsRing) { ((ProjectileRing)_ring).Dispose(); }
            _ring = null;
            if (_hits != null && _ownsHits) { ((HitRing)_hits).Dispose(); }
            _hits = null;
            if (_projMem != null && _ownsProjMem) { _projMem.Dispose(); }
            _projMem = null;
            _pmSnapshot = null;
            _live.Clear();
            if (_state != null && _ownsState) { ((StateBlock)_state).Dispose(); }
            _state = null;
        }

        private void OnCancel(object sender, ConsoleCancelEventArgs e)
        {
            e.Cancel = true;
            _stop = true;
        }
    }
}
