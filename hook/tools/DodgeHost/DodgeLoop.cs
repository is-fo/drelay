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
        private readonly DodgeConfig _config;
        private readonly DodgeSnapshot _snapshot = new DodgeSnapshot();
        private readonly ThreatBook _book = new ThreatBook();
        private readonly ProjMemThreats _live = new ProjMemThreats();
        private readonly PlayerMotion _motion = new PlayerMotion();
        private readonly SteerFrame _steer = new SteerFrame();
        private readonly double _epoch;
        private float _lastScale = 1.0f;
        /// <summary>The input-frame rotation in force this frame: `--rotation`, or the measured
        /// `SteerFrame.Offset` in auto mode.</summary>
        private double _rotation;
        /// <summary>Whether the previous decision published a movement command, and its world
        /// heading; the calibration's "what did I ask for" half.</summary>
        private bool _lastSteered;
        private float _lastCommandHeading;
        private long _rotChanges;

        private IStateChannel _state;
        private ISpawnChannel _ring;
        private IHitChannel _hits;
        private ProjMemBlock _projmem;
        private ProjMemSnapshot _projSnap;
        private string _projError;
        private MapGridBlock _mapgrid;
        private MapGridSnapshot _gridSnap;
        private string _gridError;
        // The host's own copy of the window.  Reused every frame: the solver reads it during
        // the decision only, and a fresh 16 KB allocation per frame at 50 Hz is garbage the
        // GC would collect between bullets.
        private readonly byte[] _gridCells = new byte[192 * 192];
        private long _gridSeq = long.MinValue;
        private bool _ownsMapgrid;
        private long _gridFrames;
        private long _gridAbsentFrames;
        private long _gridOutsideFrames;
        private bool _livePos;
        private double _memEmptySince;
        private string _source = "N";
        private long _blindFrames;
        private StreamWriter _log;
        private volatile bool _stop;
        private bool _ownsState;
        private bool _ownsRing;
        private bool _ownsHits;
        private bool _ownsProjmem;

        private long _frames;
        private long _moves;
        private long _stands;
        private long _escapes;
        private long _degraded;
        private long _noThreat;
        private long _logLines;
        private long _threatFrames;
        private long _memFrames;
        private long _ringFrames;
        private long _hitsSeen;
        private long _hitsMatched;
        private long _hitsOwn;
        // The held-direction metric, over the moves the host actually emitted: the operator's
        // own sentence ("it fights me") as a number. See `HeldDirectionDegrees`.
        private double _heldDegreesSum;
        private long _heldMoveCount;
        private long _heldWithin30;
        private double _lastSummarySeconds;
        private readonly Liveness _liveness = new Liveness();

        public DodgeLoop(HostOptions options)
        {
            _options = options;
            _config = ConfigFor(options);
            _solver = new DodgeSolver(_config);
            _motion.Speed = (float)options.PlayerSpeed;
            _rotation = options.AutoRotation ? 0.0 : options.Rotation;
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

            // THE ONE PREFERENCE THAT IS NOT A PRESET. `--direction-lean` scales the two terms
            // that point at the direction the player is holding; it is applied here, after the
            // preset and before the frame, so `selftest`, `sim` and `live` all see one config.
            // Admission reads none of these weights -- see `HostOptions.DirectionLean`.
            if (options.DirectionLean != 1.0)
            {
                config.WeightIntent = (float)(config.WeightIntent * options.DirectionLean);
                config.WeightGoal = (float)(config.WeightGoal * options.DirectionLean);
            }
            return config;
        }

        /// <summary>
        /// The collision radius the solver is handed: the client's own player radius plus the
        /// operator's tracking margin (`--disc-margin`).
        ///
        /// IT IS ONE NUMBER ON PURPOSE.  Every radius test in the solver is
        /// `playerRadius + threat.Radius`, so adding the margin here -- once, at the boundary
        /// where the snapshot is built -- makes the margin apply to rules 4, 5 and 6, the stand
        /// and intent early-outs, the decision window, `CountUnavoidable` and the escape gate
        /// with no chance of one of them being forgotten.  A per-site margin would be eight
        /// places to get wrong and one more way for the safety model to disagree with itself.
        /// The cost is visible in the log, not hidden: the reported `clear=` already includes
        /// the margin, so a plan that clears by exactly the margin reads `clear=0.150`.
        /// </summary>
        public static double PlayerRadiusFor(HostOptions options)
        {
            return options.PlayerRadius + options.DiscMargin;
        }

        /// <summary>
        /// The host's half of `DodgeAction`, ported from `DodgeAdapter.Publish` (lines
        /// 1688-1720), including the `StandStops` policy that the presets carry:
        ///
        ///   Move                          -> a heading and a speed multiplier
        ///   None + StandSafe + StandStops -> Stop: the probe clears `Moving`, because leaving
        ///                                    the player's own heading in place is walking on
        ///   anything else                 -> no command; the player's own input is untouched
        ///
        /// `balanced` and `evasive` set `StandStops`; `assist` does not, which is the
        /// "never take the wheel for a stand" policy.  It is a preset, not a code path --
        /// exactly as in the managed build.
        /// </summary>
        public static bool ShouldSteer(DodgeDecision decision)
        {
            return decision.Action == DodgeAction.Move;
        }

        /// <summary>True when the solver's `stand` must clear the input (`StandStops` on).</summary>
        public static bool ShouldStop(DodgeDecision decision, bool standStops)
        {
            return standStops
                && decision.Action == DodgeAction.None
                && decision.Reason == DodgeReason.StandSafe;
        }

        private double NowSeconds => Stopwatch.GetTimestamp() / (double)Stopwatch.Frequency;

        /// <summary>Seconds since this host started.  The clock the solver and the logs use;
        /// the absolute clock is only for `ProjRec.qpc`, which is time since boot.</summary>
        private double RelSeconds => NowSeconds - _epoch;

        public int RunLive()
        {
            if (!Open(requireRing: false))
            {
                Close();
                return 2;
            }

            // At least one sensor must exist, and the one that was asked for must be the one
            // that does.  A run that silently falls back from `--source mem` to the wire would
            // look like a working memory reader in the log.
            if (_ring == null && _projmem == null)
            {
                Console.Error.WriteLine(
                    "no projectile sensor: the probe has neither drelayProjectiles (capture=1) " +
                    "nor drelayProjMem (projmem=1)");
                Close();
                return 2;
            }
            if (_options.ProjectileSource == "mem" && _projmem == null)
            {
                Console.Error.WriteLine(
                    "--source mem was asked for, but drelayProjMem is not openable: {0}", _projError);
                Close();
                return 2;
            }
            if (_options.ProjectileSource == "ring" && _ring == null)
            {
                Console.Error.WriteLine("--source ring was asked for, but drelayProjectiles is not openable");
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
                    "dodge host: {0} Hz, preset={1}, lean={2}, speed={3}, playerR={4} (+margin {5} = {6}), bulletR={7}, rotation={8}, dry-run={9}",
                    _options.Hz.ToString("0", CultureInfo.InvariantCulture),
                    _options.Preset,
                    _options.DirectionLean.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.Speed.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.PlayerRadius.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.DiscMargin.ToString("0.0##", CultureInfo.InvariantCulture),
                    PlayerRadiusFor(_options).ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.BulletRadius.ToString("0.0##", CultureInfo.InvariantCulture),
                    _options.AutoRotation ? "auto" : _options.Rotation.ToString("0.0##", CultureInfo.InvariantCulture),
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
            if (!Open(requireRing: false, writable: false))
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
                Console.WriteLine(
                    "  input        angle {0:N4} moving {1} speed {2:N3} valid {3}  (rotation {4})",
                    st.InputAngle, st.InputMoving, st.InputSpeed, st.InputValid,
                    _options.AutoRotation ? "auto" : _options.Rotation.ToString("N4", CultureInfo.InvariantCulture));
                Console.WriteLine(
                    "  measured     speed {0:N2} u/s course {1}",
                    _motion.Speed,
                    _motion.CourseValid ? _motion.CourseRadians.ToString("N3", CultureInfo.InvariantCulture) : "none");

                if (_ring == null)
                {
                    Console.WriteLine("ring          NOT FOUND (the wire model needs capture=1)");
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
                if (_ring != null) _book.Expire(now, _options);

                RefreshProjMem();
                RefreshGrid();
                PrintProjMem();
                float rpx, rpy;
                ResolvePosition(st, out rpx, out rpy);
                BuildSnapshot(st, now, 1.0 / _options.Hz, stale: false, rpx, rpy);
                DodgeDecision d = _solver.Decide(_snapshot);
                PrintGrid();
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
            RefreshProjMem();
            RefreshGrid();
            _liveness.Prime(start, first.MoveSeq, first.SendFrames, first.RecvFrames,
                _projSnap != null ? _projSnap.Frames : 0);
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

                // ONE READ PER FRAME, BEFORE EVERYTHING THAT USES IT. Its `frames` counter is a
                // liveness witness the wire cannot fake (the walk runs on the client's logic
                // tick, so a quiet second -- standing still, nothing received -- advances it),
                // and its player position is the live one (see `ResolvePosition`).
                RefreshProjMem();
                RefreshGrid();
                LivenessState live = _liveness.Update(now, st.MoveSeq, st.SendFrames, st.RecvFrames,
                    _projSnap != null ? _projSnap.Frames : 0);
                bool stale = live == LivenessState.Stale;
                if (live == LivenessState.Abort)
                {
                    Console.Error.WriteLine("the probe has published nothing for 6 s; stopping and releasing");
                    Release();
                    return 5;
                }

                double rawDt = now - last;
                last = now;
                double dt = rawDt;
                if (dt < 1.0 / 240.0) dt = 1.0 / 240.0;
                if (dt > 1.0 / 30.0) dt = 1.0 / 30.0;
                // The measurement comes FIRST, because it describes the frame that has just
                // ended: the displacement between this tick and the last was produced by the
                // input written one tick ago, at the magnitude published one tick ago
                // (`DodgeAdapter.OnFrame`'s order, and for the same reason).
                //
                // IT DIVIDES BY THE UNCLAMPED dt. The solver's `FrameSeconds` is clamped to
                // 1/30 so one stalled frame cannot buy a huge candidate budget; the same clamp
                // on the measurement turns a 100 ms stall into a 3x speed estimate, and a
                // clamped speed of 40 u/s is a dodge that believes it can outrun everything.
                float px, py;
                ResolvePosition(st, out px, out py);
                if (_livePos) _motion.Update(px, py, (float)rawDt, _lastScale);
                // THE INPUT-FRAME ROTATION, MEASURED RATHER THAN ASSUMED. This must run before
                // `BuildSnapshot` (the intent read) and `Publish` (the command write), because
                // both are expressed in the input frame. See `SteerFrame` for the run that made
                // this necessary: a dungeon in which the client walked the opposite way.
                if (_options.AutoRotation)
                {
                    if (_steer.Frame(_lastSteered, _lastCommandHeading,
                                     st.InputValid != 0, st.InputMoving != 0, st.InputAngle,
                                     _motion.CourseValid, _motion.CourseRadians, _motion.Speed))
                    {
                        _rotChanges++;
                    }
                    _rotation = _steer.Offset;
                }
                else
                {
                    _rotation = _options.Rotation;
                }
                if (_ring != null)
                {
                    _book.Ingest(_ring, Stopwatch.Frequency, _options);
                }
                if (_hits != null)
                {
                    ResolveHits(st, echo: false);
                }
                if (_ring != null) _book.Expire(now, _options);
                BuildSnapshot(st, now, dt, stale, px, py);
                if (_snapshot.Threats.Count > 0) _threatFrames++;
                DodgeDecision decision = _solver.Decide(_snapshot);
                lastDecision = decision;
                Publish(decision);

                _frames++;
                Count(decision);
                MeasureHeldDirection(decision);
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
            // Which sensor actually decided, over the whole run.  A run that says `mem=0` while
            // the walk was armed is a host defect, and it must be visible without reading 900 s
            // of decision lines.
            PathStats pathStats = _solver.Path.Stats;
            Console.WriteLine(
                "dodge source mem={0} ring={1} threatFrames={2} frozenTotal={3} zones={4} rot={5:F3}deg rotn={6} roti={7} rotchg={8} hid={9:F1}deg hid30={10:F1}% hidn={11} grid={12}/{13} path={14}/{15} nogrid={16} nopath={17} wallx={18} bodyzones={19}",
                _memFrames, _ringFrames, _threatFrames, _live.Frozen, _live.ZoneChanges,
                _rotation * (180.0 / Math.PI), _steer.Samples, _steer.IdleSamples, _rotChanges,
                _heldMoveCount > 0 ? _heldDegreesSum / _heldMoveCount : 0.0,
                _heldMoveCount > 0 ? (100.0 * _heldWithin30 / _heldMoveCount) : 0.0,
                _heldMoveCount,
                _gridFrames, _gridAbsentFrames,
                pathStats.PathsFound, pathStats.Searches,
                pathStats.NoGridFrames, pathStats.NoPath, pathStats.WallCrossings,
                pathStats.BodyZoneNodes);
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

        /// <summary>
        /// The world→input-frame conversion the managed pilot applies on the way to
        /// `GameInput.MoveAngle` (`SteeringPilot.cs:76-95`): the client reads
        /// `world = MoveAngle - WorldRotation`, so the actuator is handed
        /// `world + WorldRotation`. Static so the offline checks can assert the mirror of
        /// the intent conversion without a memory map.
        /// </summary>
        public static float CommandHeading(float worldRadians, double rotation)
        {
            return Normalize(worldRadians + (float)rotation);
        }

        private void Publish(DodgeDecision decision)
        {
            if (_options.DryRun) return;
            // THE MIRROR OF THE INTENT CONVERSION. The solver decides in world headings; the
            // client's movement law reads `MoveAngle` as `world = MoveAngle - WorldRotation`
            // (`World.cs:12692`), so the actuator must be handed `world + rotation`. That
            // rotation is now MEASURED from the course the character walks (`SteerFrame`)
            // unless `--rotation N` pins it -- the 2026-12-10 13:14 run walked half a turn off
            // with the old assumed 0.
            float command = CommandHeading(decision.HeadingRadians, _rotation);
            _lastSteered = ShouldSteer(decision);
            _lastCommandHeading = decision.HeadingRadians;
            if (ShouldSteer(decision))
            {
                // The solver's `SpeedScale` is `GameInput.MoveSpeed`'s multiplier; the probe
                // writes it and `PlayerMotion` divides it back out of the next displacement.
                _lastScale = (float)decision.SpeedScale;
                _state.SetCommand(command, true, _lastScale);
            }
            else if (ShouldStop(decision, _config.StandStops))
            {
                // A scale at or below the probe's floor is its `Stop`: it clears `Moving`.
                _lastScale = 1.0f;
                _state.SetCommand(command, true, 0.0f);
            }
            else
            {
                // Not steering means the actuator applies no multiplier at all, so the next
                // displacement is measured at full speed. Holding the last written scale here
                // would divide the player's own walk by 0.35 and inflate the estimate.
                _lastScale = 1.0f;
                _state.StopSteering();
            }
        }

        /// <summary>Folds an angle into [-pi, pi] (ported from `DodgeAdapter.Normalize`).</summary>
        public static float Normalize(float radians)
        {
            while (radians > Math.PI) radians -= (float)(2.0 * Math.PI);
            while (radians < -Math.PI) radians += (float)(2.0 * Math.PI);
            return radians;
        }

        private void BuildSnapshot(SharedState st, double nowSeconds, double dt, bool stale,
                                   float px, float py)
        {
            _snapshot.Clear();
            _snapshot.Frame = _frames;
            _snapshot.ClockMs = (float)((nowSeconds - _epoch) * 1000.0);
            _snapshot.FrameSeconds = (float)dt;
            _snapshot.Stale = stale;
            // THE CLIENT'S OWN COLLISION WINDOW, when the probe published one. Absent or
            // stale -> default -> PathPlanner's NoGrid, which is the honest degradation; it is
            // NOT "a map with no walls". See `RefreshGrid` / `ResolveGrid`.
            _snapshot.Grid = ResolveGrid(px, py);

            PlayerView p = default(PlayerView);
            p.X = px;
            p.Y = py;
            // THE DISC THE SOLVER TESTS: the client's player radius plus `--disc-margin`.
            p.Radius = (float)PlayerRadiusFor(_options);
            p.Health = HealthOf(st);
            // THE MEASURED SPEED, NOT THE CONFIGURED ONE. `--speed` is only the estimate the
            // solver uses until the first measured step (`PlayerMotion.NominalSpeed`); the
            // budget it spends is the speed the character was seen to have.
            p.SpeedPerSecond = _motion.Speed;
            // THE PLAYER'S OWN INPUT, THE OLD ADAPTER'S `Moving`/`IntentValid`/course. `Moving`
            // is the client's own flag; the intent is a world heading, so the camera frame is
            // removed -- with `--rotation`, because the AOT build cannot reach the
            // `World.WorldRotation` class static the managed build reflected (`0.0` on every
            // logged JIT-run frame, `INPUT-ACTUATION-SPEC.md` §6.3).
            p.Moving = st.InputMoving != 0;
            p.IntentValid = st.InputValid != 0 && st.InputMoving != 0;
            p.IntentRadians = Normalize(st.InputAngle - (float)_rotation);
            p.CourseRadians = _motion.CourseRadians;
            p.CourseValid = _motion.CourseValid;
            p.Dead = HealthOf(st) == 0;  // the wire's health is the honest death gate; a dead player cannot steer
            p.SafeWorld = false;
            _snapshot.Player = p;

            // Which sensor decides.  The memory walk is authoritative the moment it is armed,
            // including `count == 0`: "the probe sees no bullets" must not be overridden by a
            // ring still holding the last two seconds of spawns.  The ONE exception is the
            // blind walk below, where the wire proves the walk's class is wrong.
            bool ringFresh = _ring != null && _book.HasSpawnYoungerThan(nowSeconds, BlindSeconds);
            if (UseMem() && _projSnap.Count > 0)
            {
                _memEmptySince = 0.0;
            }
            else if (UseMem() && _memEmptySince == 0.0)
            {
                _memEmptySince = nowSeconds;
            }
            // `--source mem` MEANS MEMORY, blindness included: an operator who forced the walk
            // wants to see its defects, not a silent wire model underneath them. The guard is
            // for `auto`, where the host is choosing for the operator.
            bool blind = _options.ProjectileSource == "auto"
                && WalkIsBlind(UseMem(), _projSnap != null ? _projSnap.Count : 0,
                               _memEmptySince == 0.0 ? 0.0 : nowSeconds - _memEmptySince,
                               ringFresh, BlindSeconds);
            if (blind) _blindFrames++;

            if (UseMem() && !blind)
            {
                _live.Fill(_snapshot, _projSnap, _options);
                _memFrames++;
                _source = "M";
            }
            else if (_ring != null)
            {
                _book.Fill(_snapshot, nowSeconds, _options);
                _ringFrames++;
                _source = "R";
            }
            else
            {
                _source = "N";
            }
        }

        /// <summary>Seconds a walk must publish nothing, while the wire is announcing spawns,
        /// before the host takes it for blind and uses the wire model.</summary>
        public const double BlindSeconds = 1.5;

        /// <summary>
        /// Whether the armed walk has gone blind: it is publishing no bullets while the wire
        /// still sees spawns.
        ///
        /// THIS IS A GUARD, NOT A SECOND MODEL. The walk's learning pass can pick a class that
        /// is not the projectiles — `projmem11-20261209-164357` learned a static class from the
        /// vote fallback (`moved=0`, 7/7 votes) and then published `count=0` for the rest of the
        /// session, which a `--source auto` host would have obeyed as "no bullets". The wire's
        /// spawn ring is the JIT build's own model, so falling back to it is never worse than the
        /// old implementation; and requiring a fresh spawn is what keeps a quiet zone quiet.
        /// </summary>
        public static bool WalkIsBlind(bool armed, int memCount, double emptySeconds,
                                       bool ringFresh, double blindAfterSeconds)
        {
            return armed && memCount == 0 && ringFresh && emptySeconds >= blindAfterSeconds;
        }

        /// <summary>True when this frame's threats come from `drelayProjMem`.</summary>
        private bool UseMem()
        {
            if (_projSnap == null) return false;
            if (_options.ProjectileSource == "ring") return false;
            if (_options.ProjectileSource == "mem") return _projSnap.State == 2;
            return _projSnap.State == 2;   // auto: the armed walk wins outright
        }

        /// <summary>
        /// Which player position the decision uses.
        ///
        /// THE LIVE ONE, WHENEVER THE WALK CAN GIVE IT. `drelayState.playerX/Y` is the wire
        /// `Move` packet's position (~5 Hz); the memory walk reads `World+0x3E8 -> Player+0x148`
        /// on every logic tick (~52 Hz). Steering on the wire position is steering on a stale
        /// character: run projmem11 (2026-12-09) measured **zero displacement on 7 430 of
        /// 7 570** host frames with 2-8 unit jumps on the rest, which inflated the measured
        /// speed to its 40 u/s clamp and made every threat's distance wrong for most of a
        /// frame. The managed adapter read the object every frame, so this is the port's
        /// missing input, not an enhancement.
        /// </summary>
        private void ResolvePosition(SharedState st, out float px, out float py)
        {
            _livePos = PreferLivePosition(_projSnap, st, out px, out py);
        }

        /// <summary>
        /// The rule itself, static so the offline checks can assert it: the walk's live player
        /// position when its read succeeded, the wire position otherwise.
        /// </summary>
        public static bool PreferLivePosition(ProjMemSnapshot snap, SharedState st,
                                              out float px, out float py)
        {
            bool live = snap != null && snap.PlayerOk != 0;
            px = live ? snap.PlayerX : st.PlayerX;
            py = live ? snap.PlayerY : st.PlayerY;
            return live;
        }

        /// <summary>
        /// One consistent read of `drelayProjMem` per frame.  A read failure is remembered (and
        /// printed) rather than treated as "no bullets": the two are different facts, and the
        /// host must not steer on the wrong one.
        /// </summary>
        private void RefreshProjMem()
        {
            _projSnap = null;
            if (_projmem == null) return;
            ProjMemSnapshot s;
            string error;
            if (_projmem.TryRead(out s, out error))
            {
                _projSnap = s;
                _projError = null;
            }
            else
            {
                _projError = error;
            }
        }

        /// <summary>
        /// Reads `drelayMapGrid` once per decision, before the snapshot is built.
        ///
        /// A MISSING BLOCK IS NOT AN ERROR. An older probe has no grid block, and the honest
        /// answer is `default(CollisionWindow)` -> `PathPlanner` says `NoGrid` -> the dodge
        /// behaves exactly as the pre-grid build. The one thing that must never happen is an
        /// absent block reading as "a map with no walls": `Present` is the only bit that turns
        /// the wall rules on, and it comes from the block, not from a default.
        /// </summary>
        private void RefreshGrid()
        {
            _gridSnap = null;
            if (_mapgrid == null) return;
            MapGridSnapshot s;
            string error;
            if (_mapgrid.TryRead(out s, out error))
            {
                _gridSnap = s;
                _gridError = null;
            }
            else
            {
                _gridError = error;
            }
        }

        /// <summary>
        /// The solver's grid for this frame: the probe's window when it is present and belongs
        /// to the world the threats are keyed on, `default` otherwise.
        ///
        /// THE GENERATION CHECK IS THE MAP-CHANGE GUARD. Tiles stream as chunks and the client
        /// allocates a new `byte[W,H]` per `MapInfo`; a window copied before the change is a
        /// different world's walls at the same coordinates. The producer publishes both the
        /// current generation and the generation the cells came from, and this refuses a
        /// window whose two do not agree rather than trusting the timing.
        /// </summary>
        public static bool GridIsLive(MapGridSnapshot s)
        {
            return s != null && s.Valid && s.Present != 0
                && s.Generation != 0 && s.WindowGeneration == s.Generation
                && s.Width > 0 && s.Height > 0
                && s.Cells != null && s.Cells.Length >= s.Width * s.Height;
        }

        private CollisionWindow ResolveGrid(float px, float py)
        {
            CollisionWindow window = default(CollisionWindow);
            if (_options.NoGrid)
            {
                _gridAbsentFrames++;
                return window;
            }
            MapGridSnapshot s = _gridSnap;
            if (!GridIsLive(s))
            {
                _gridAbsentFrames++;
                return window;
            }
            int cells = s.Width * s.Height;
            if (_gridSeq != s.Seq)
            {
                Array.Copy(s.Cells, _gridCells, cells);
                _gridSeq = s.Seq;
            }
            window.Present = true;
            window.OriginX = s.OriginX;
            window.OriginY = s.OriginY;
            window.Width = s.Width;
            window.Height = s.Height;
            window.Cells = _gridCells;
            _gridFrames++;
            // The window is centred on the probe's own live player read; the host's position
            // is the same source, so this should not happen. If it does, rule 1 refuses every
            // candidate for that frame (safe, and visible here) rather than treating the gap
            // as walkable.
            if (!window.InWindow(px, py)) _gridOutsideFrames++;
            return window;
        }

        private void PrintProjMem()
        {
            if (_projmem == null)
            {
                Console.WriteLine("projmem       NOT FOUND ({0})", _projError ?? "not openable");
                return;
            }            if (_projSnap == null)
            {
                Console.WriteLine("projmem       NOT READABLE ({0})", _projError);
                return;
            }
            Console.WriteLine("projmem");
            Console.WriteLine("  state        {0}   (2 = armed: the walk learned the Projectile table)", _projSnap.State);
            Console.WriteLine("  bullets      {0}   (the live snapshot; zone {1})", _projSnap.Count, _projSnap.Zone);
            Console.WriteLine("  mt          0x{0:X8}  nodes {1}  frames {2}", _projSnap.Mt, _projSnap.Nodes, _projSnap.Frames);
            Console.WriteLine("  layout      layeroff 0x{0:X} listoff {1} listmode {2}",
                _projSnap.LayerOff, _projSnap.ListOff, _projSnap.ListMode);
            // The field half (block version 2).  A zero here is the honest "the walk has
            // not adopted the layout yet", and the probe's `projfield` lines say why.
            Console.WriteLine("  fields      version {0}  hits 0x{1:X} owned 0x{2:X} damage 0x{3:X} radius 0x{4:X}",
                _projSnap.Version, _projSnap.HitsOff, _projSnap.OwnOff, _projSnap.DamageOff,
                _projSnap.RadiusOff);
            Console.WriteLine("  coverage    {0} bullets  radius {1}  damage {2}  own-shots {3}",
                _projSnap.Count, _live.WithRadius, _live.WithDamage, _live.OwnShot);
            Console.WriteLine("  cost        {0} us (max {1} us)  spawns {2} votes {3}",
                _projSnap.CostUs, _projSnap.MaxCostUs, _projSnap.SpawnsSeen, _projSnap.Votes);
            Console.WriteLine("  player      ({0}, {1}) {2}  (the LIVE object read, every walk)",
                _projSnap.PlayerX.ToString("0.000", CultureInfo.InvariantCulture),
                _projSnap.PlayerY.ToString("0.000", CultureInfo.InvariantCulture),
                _projSnap.PlayerOk != 0 ? "ok" : "FAILED -> the wire position is used");
            Console.WriteLine("  source      {0}  (--source {1})", UseMem() ? "memory" : "wire", _options.ProjectileSource);
            Console.WriteLine("  blind       {0}  (the walk published nothing while the wire spawned)",
                _blindFrames > 0 ? "YES, for " + _blindFrames + " frames" : "no");
        }

        /// <summary>
        /// `DodgeHost read`'s grid section: the block, and what the solver actually got.
        ///
        /// IT PRINTS A `Walkable` ANSWER, NOT ONLY THE HEADER. The host's whole claim is that
        /// the probe's bytes become the `CollisionWindow` the rules call; printing the player's
        /// cell and the first few wall cells turns that claim into a line a test can assert and
        /// an operator can read.
        /// </summary>
        private void PrintGrid()
        {
            if (_options.NoGrid)
            {
                Console.WriteLine("mapgrid       DISABLED (--no-grid): PathPlanner says NoGrid");
                return;
            }
            if (_mapgrid == null)
            {
                Console.WriteLine("mapgrid       NOT FOUND ({0})", _gridError ?? "not openable");
                return;
            }
            if (_gridSnap == null)
            {
                Console.WriteLine("mapgrid       NOT READABLE ({0})", _gridError);
                return;
            }
            MapGridSnapshot s = _gridSnap;
            Console.WriteLine("mapgrid");
            Console.WriteLine("  present      {0}  generation {1}  windowGeneration {2}",
                s.Present, s.Generation, s.WindowGeneration);
            Console.WriteLine("  map          {0}x{1}  window {2}x{3}  origin ({4},{5})",
                s.MapWidth, s.MapHeight, s.Width, s.Height, s.OriginX, s.OriginY);
            Console.WriteLine("  tiles        {0} applied  {1} rejected  {2} before MapInfo  collisionCells {3}",
                s.TileFrames, s.TileRejected, s.TilesBeforeMap, s.CollisionCells);
            Console.WriteLine("  publishes    {0}  windowChanges {1}", s.Frames, s.WindowChanges);
            CollisionWindow g = _snapshot.Grid;
            if (!g.Present)
            {
                Console.WriteLine("  solver       Grid = default (PathPlanner says NoGrid)");
                return;
            }
            Console.WriteLine("  solver       Grid present  origin ({0},{1})  {2}x{3}",
                g.OriginX, g.OriginY, g.Width, g.Height);
            Console.WriteLine("  walkable     player ({0:0.000},{1:0.000}) = {2}",
                _snapshot.Player.X, _snapshot.Player.Y,
                g.Walkable(_snapshot.Player.X, _snapshot.Player.Y) ? 1 : 0);
            int shown = 0;
            for (int cy = 0; cy < g.Height && shown < 4; cy++)
            {
                int row = cy * g.Width;
                for (int cx = 0; cx < g.Width && shown < 4; cx++)
                {
                    if (g.Cells[row + cx] == 0) continue;
                    float wx = g.OriginX + cx;
                    float wy = g.OriginY + cy;
                    Console.WriteLine("  wall         cell ({0},{1}) value {2} walkable(centre) = {3}",
                        (int)wx, (int)wy, g.Cells[row + cx], g.Walkable(wx, wy) ? 1 : 0);
                    shown++;
                }
            }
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
            _log.Write(" src=");
            _log.Write(_source);
            _log.Write(" zone=");
            _log.Write(_projSnap != null ? _projSnap.Zone.ToString(CultureInfo.InvariantCulture) : "0");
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
            _log.Write(" stale=");
            _log.Write(stale ? "1" : "0");
            _log.Write(" px=");
            _log.Write(_snapshot.Player.X.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" py=");
            _log.Write(_snapshot.Player.Y.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" pos=");
            _log.Write(_livePos ? "L" : "W");
            // Whether the wall rules were live on this frame, and what the planner said. A
            // `grid=0` run is the pre-grid dodge; `grid=1 path=NoTarget` is the planner running
            // and refusing the ray, which is not the same thing.
            _log.Write(" grid=");
            _log.Write(_snapshot.Grid.Present ? "1" : "0");
            _log.Write(" gen=");
            _log.Write((_gridSnap != null ? _gridSnap.Generation : 0).ToString(CultureInfo.InvariantCulture));
            _log.Write(" path=");
            _log.Write(_solver.Path.Reason.ToString());
            _log.Write(" hp=");
            _log.Write(HealthOf(st).ToString(CultureInfo.InvariantCulture));
            _log.Write(" spd=");
            _log.Write(_motion.Speed.ToString("0.00", CultureInfo.InvariantCulture));
            _log.Write(" course=");
            _log.Write(_snapshot.Player.CourseValid
                ? _snapshot.Player.CourseRadians.ToString("0.000", CultureInfo.InvariantCulture)
                : "-");
            _log.Write(" steer=");
            _log.Write((! _options.DryRun && (ShouldSteer(d) || ShouldStop(d, _config.StandStops))) ? "1" : "0");
            // THE DISC THE DECISION USED, so an evidence directory answers "was the margin in
            // force" without the console line: `clear=` already includes it, but only `pr=` says
            // what it was added to.
            _log.Write(" pr=");
            _log.Write(_snapshot.Player.Radius.ToString("0.000", CultureInfo.InvariantCulture));
            // THE INPUT-FRAME ROTATION IN FORCE, and how much evidence it has. A run whose
            // character walks the wrong way is then one number away from its cause: `rot` is
            // what the command was converted by, `rotn` the accepted measurements behind it.
            _log.Write(" rot=");
            _log.Write(_rotation.ToString("0.0000", CultureInfo.InvariantCulture));
            _log.Write(" rotn=");
            _log.Write(_steer.Samples.ToString(CultureInfo.InvariantCulture));
            // THE DIRECTION THE PLAYER WAS HOLDING, so the lean can be measured after the run
            // and not only felt. `intent` is the world-frame `GameInput.MoveAngle` (`-` when the
            // hand was off the key), `goal` the heading the solver's goal term actually scored
            // against. `|heading - intent|` over the `Move` frames is the operator's sentence.
            _log.Write(" intent=");
            _log.Write(_snapshot.Player.IntentValid
                ? _snapshot.Player.IntentRadians.ToString("0.0000", CultureInfo.InvariantCulture)
                : "-");
            _log.Write(" goal=");
            _log.Write(_solver.GoalSource != GoalSource.None
                ? _solver.GoalRadians.ToString("0.0000", CultureInfo.InvariantCulture)
                : "-");
            _log.Write('\n');
            _logLines++;
            if ((_logLines % 50) == 0) _log.Flush();
        }

        /// <summary>
        /// The operator's own sentence as a number: how far an emitted heading is from the
        /// direction the player was holding, in degrees, wrapped at +-180.
        ///
        /// WHY THIS IS AN OUTCOME AND NOT A SCORE TERM. `--direction-lean` is a preference, and a
        /// preference is judged by what the character did with it: the mean of this over the
        /// `Move` frames is "does it fight the held direction", and the share within 30 deg is the
        /// fraction of the time it went where the hands asked. A run's final line carries both, so
        /// two lean values can be compared without a second implementation of the score: `hid` is
        /// the mean degrees, `hid30` the share inside 30 deg, `hidn` the moves it was measured on.
        /// </summary>
        public static double HeldDirectionDegrees(float heading, float intent)
        {
            return Math.Abs(Normalize(heading - intent)) * (180.0 / Math.PI);
        }

        /// <summary>
        /// Accumulates the held-direction metric over the moves the host actually emitted. A
        /// `Move` with zero scale is a `stand` wearing a `Move`'s label (§15.14.2) and has no
        /// direction to measure, so it is skipped -- as is a frame with no held direction.
        /// </summary>
        private void MeasureHeldDirection(DodgeDecision d)
        {
            if (d.Action != DodgeAction.Move || d.SpeedScale <= 0.0f)
            {
                return;
            }
            if (!_snapshot.Player.IntentValid)
            {
                return;
            }
            double deg = HeldDirectionDegrees(d.HeadingRadians, _snapshot.Player.IntentRadians);
            _heldDegreesSum += deg;
            _heldMoveCount++;
            if (deg <= 30.0)
            {
                _heldWithin30++;
            }
        }

        private void PrintSummary(DodgeDecision d, SharedState st)
        {
            string line = string.Format(
                CultureInfo.InvariantCulture,
                "dodge {0,7:0.0}s threats={1,2} {2,-8} {3,-18} heading={4,7:0.0}deg hp={5,4} frames={6} moves={7} stand={8} escape={9} degraded={10} src={11} zone={12} frozen={13} spd={16:0.0} intent={17} course={18} pos={19} hits={20}/{21}/{22} ({14:0.00},{15:0.00})",
                RelSeconds, _snapshot.Threats.Count, d.Action, d.Reason,
                d.HeadingRadians * (180.0 / Math.PI), HealthOf(st), _frames, _moves, _stands,
                _escapes, _degraded,
                _source == "M" ? "mem" : (_source == "R" ? "ring" : "none"),
                _projSnap != null ? _projSnap.Zone : 0,
                _live.FrozenLast,
                _snapshot.Player.X, _snapshot.Player.Y,
                _motion.Speed,
                _snapshot.Player.IntentValid ? (_snapshot.Player.IntentRadians * (180.0 / Math.PI)).ToString("0.0", CultureInfo.InvariantCulture) : "-",
                _snapshot.Player.CourseValid ? (_snapshot.Player.CourseRadians * (180.0 / Math.PI)).ToString("0.0", CultureInfo.InvariantCulture) : "-",
                _livePos ? "live" : "wire",
                _hitsMatched, _hitsSeen, _hitsOwn);
            // THE GRID AND THE PATH, ON THE SAME LINE AS THE DECISION. They are the two things
            // that look identical when they are absent: `NoGrid` and "the path ran and did
            // nothing" both print as no visible change in behaviour, so the reason is carried
            // here rather than inferred from the absence of an effect.
            PathStats ps = _solver.Path.Stats;
            line += string.Format(CultureInfo.InvariantCulture,
                " grid={0} gen={1} path={2} paths={3}/{4} nogrid={5} nopath={6} wallx={7}",
                _snapshot.Grid.Present ? "on" : "off",
                _gridSnap != null ? _gridSnap.Generation : 0,
                _solver.Path.Reason,
                ps.PathsFound, ps.Searches, ps.NoGridFrames, ps.NoPath, ps.WallCrossings);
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
                }
            }
            if (hits.Count > 0 && _log != null) _log.Flush();
        }

        /// <summary>
        /// One `hit` line.  It is a shape the report reads, so it stays flat: `matched=0` names a
        /// hit whose spawn had already aged out (a real measurement of how long the book should
        /// keep spawns), `own=1` is the local player's own shot, and `far=1` marks gap > 1 u.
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
        /// comes to the player, `heading` is the decision this frame actually took.  The wire
        /// sensor's per-threat facts (`owner`, `type`, `start`, `bullet`, `age`) are filled from
        /// `ThreatBook.Info`; the memory sensor's (`ser`, `vel`) from `ProjMemThreats.Info`.
        /// </summary>
        private void DumpThreats(DodgeDecision decision)
        {
            if (!_options.DumpThreats) return;
            TextWriter w = _log != null ? (TextWriter)_log : Console.Out;
            bool memory = _source == "M";
            IReadOnlyList<ThreatBook.ThreatInfo> wire = memory ? null : _book.Info;
            IReadOnlyList<ProjMemThreats.Candidate> live = memory ? _live.Info : null;
            int n = _snapshot.Threats.Count;
            for (int i = 0; i < n; i++)
            {
                Trajectory t = _snapshot.Threats[i];
                float px = _snapshot.Player.X;
                float py = _snapshot.Player.Y;
                float min2 = float.MaxValue;
                for (int s = 0; s < t.Count; s++)
                {
                    float dx = t.Xs[s] - px;
                    float dy = t.Ys[s] - py;
                    float d2 = (dx * dx) + (dy * dy);
                    if (d2 < min2) min2 = d2;
                }
                float lx = t.LiveX - px;
                float ly = t.LiveY - py;
                float toPlayer = (float)Math.Sqrt((lx * lx) + (ly * ly));
                float min = min2 == float.MaxValue ? toPlayer : (float)Math.Sqrt(min2);

                w.Write("threat frame=");
                w.Write(_frames.ToString(CultureInfo.InvariantCulture));
                w.Write(" t=");
                w.Write(RelSeconds.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" key=0x");
                w.Write(t.Key.ToString("X", CultureInfo.InvariantCulture));
                if (memory)
                {
                    ProjMemThreats.Candidate c = (live != null && i < live.Count) ? live[i] : default(ProjMemThreats.Candidate);
                    w.Write(" ser=0x");
                    w.Write(((uint)c.Serial).ToString("X8", CultureInfo.InvariantCulture));
                    w.Write(" vel=(");
                    w.Write(c.Vx.ToString("0.000", CultureInfo.InvariantCulture));
                    w.Write(',');
                    w.Write(c.Vy.ToString("0.000", CultureInfo.InvariantCulture));
                    w.Write(')');
                }
                else
                {
                    ThreatBook.ThreatInfo info = (wire != null && i < wire.Count) ? wire[i] : default(ThreatBook.ThreatInfo);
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
                }
                w.Write(" live=(");
                w.Write(t.LiveX.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(',');
                w.Write(t.LiveY.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(") toPlayer=");
                w.Write(toPlayer.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" min=");
                w.Write(min.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" hitsPlayer=");
                w.Write(t.HitsPlayer ? "1" : "0");
                w.Write(" radius=");
                w.Write(t.Radius.ToString("0.000", CultureInfo.InvariantCulture));
                w.Write(" dmg=");
                w.Write(t.Damage.ToString("0.0", CultureInfo.InvariantCulture));
                w.Write(" projable=");
                w.Write(t.Projectable ? "1" : "0");
                w.Write(" heading=");
                w.Write(decision.HeadingRadians.ToString("0.0000", CultureInfo.InvariantCulture));
                w.Write(" src=");
                w.Write(memory ? "mem" : "wire");
                w.Write('\n');
                _logLines++;
            }
            if (_log != null) _log.Flush();
        }

        private bool Open(bool requireRing = true, bool writable = true)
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

            try
            {
                _projmem = ProjMemBlock.Open();
                _ownsProjmem = true;
            }
            catch (Exception ex)
            {
                _projmem = null;
                _projError = ex.Message;
                if (_options.ProjectileSource == "mem")
                {
                    Console.Error.WriteLine(
                        "--source mem was asked for, but drelayProjMem is not openable: {0}", ex.Message);
                    return false;
                }
            }

            try
            {
                _hits = HitRing.Open();
                _ownsHits = true;
                if (_hits.Magic != HitRing.MagicValue)
                {
                    Console.Error.WriteLine(
                        "drelayHits magic is 0x{0:X8}, not DRHT; the ring is not the probe's",
                        _hits.Magic);
                    ((HitRing)_hits).Dispose();
                    _hits = null;
                    _ownsHits = false;
                }
            }
            catch (Exception ex)
            {
                // A probe built before `ProjHit` existed has no hit ring.  That is not fatal:
                // the removal path degrades to expiry and the run says so once.
                _hits = null;
                if (!_options.Quiet)
                {
                    Console.Error.WriteLine(
                        "no drelayHits block ({0}); hits will not prune the wire model " +
                        "(rebuild the probe for ProjHit 0x66)", ex.Message);
                }
            }

            try
            {
                _mapgrid = MapGridBlock.Open();
                _ownsMapgrid = true;
                if (_mapgrid.Magic != MapGridBlock.MagicValue)
                {
                    Console.Error.WriteLine(
                        "drelayMapGrid magic is 0x{0:X8}, not DRMG; the block is not the probe's",
                        _mapgrid.Magic);
                    _mapgrid.Dispose();
                    _mapgrid = null;
                    _ownsMapgrid = false;
                }
            }
            catch (Exception ex)
            {
                // A probe built before the grid existed has no block. The planner then says
                // NoGrid and the dodge is the pre-grid build -- not a dodge with no walls.
                _mapgrid = null;
                _gridError = ex.Message;
                if (!_options.Quiet)
                {
                    Console.Error.WriteLine(
                        "no drelayMapGrid block ({0}); walls and PathPlanner are off " +
                        "(rebuild the probe for MapInfo 0x05 / Tiles 0x0A)", ex.Message);
                }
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
            if (_projmem != null && _ownsProjmem) { _projmem.Dispose(); }
            _projmem = null;
            _projSnap = null;
            if (_mapgrid != null && _ownsMapgrid) { _mapgrid.Dispose(); }
            _mapgrid = null;
            _gridSnap = null;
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
