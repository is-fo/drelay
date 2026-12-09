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
        private readonly double _epoch;
        private float _lastScale = 1.0f;

        private IStateChannel _state;
        private ISpawnChannel _ring;
        private ProjMemBlock _projmem;
        private ProjMemSnapshot _projSnap;
        private string _projError;
        private StreamWriter _log;
        private volatile bool _stop;
        private bool _ownsState;
        private bool _ownsRing;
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
        private double _lastSummarySeconds;
        private readonly Liveness _liveness = new Liveness();

        public DodgeLoop(HostOptions options)
        {
            _options = options;
            _config = ConfigFor(options);
            _solver = new DodgeSolver(_config);
            _motion.Speed = (float)options.PlayerSpeed;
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
                Console.WriteLine("  health       {0}/{1}", st.Health, st.MaxHealth);
                Console.WriteLine("  hookState    {0}   (1 = the movement integrator is hooked)", st.HookState);
                Console.WriteLine("  hookHits     {0}", st.HookHits);
                Console.WriteLine("  driveWrites  {0}", st.DriveWrites);
                Console.WriteLine("  cmdAngle     {0:N4}  cmdSteer {1}", st.CmdAngle, st.CmdSteer);
                Console.WriteLine("  steerCopies  {0}  playerPosOk {1}", st.SteerCopies, st.PlayerPosOk);
                Console.WriteLine(
                    "  input        angle {0:N4} moving {1} speed {2:N3} valid {3}  (--rotation {4:N4})",
                    st.InputAngle, st.InputMoving, st.InputSpeed, st.InputValid, _options.Rotation);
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
                    _book.Expire(now, _options);
                }

                RefreshProjMem();
                PrintProjMem();
                BuildSnapshot(st, now, 1.0 / _options.Hz, stale: false);
                DodgeDecision d = _solver.Decide(_snapshot);
                PrintThreats();
                PrintDecisionHeader();
                PrintDecision(0, d, RelSeconds);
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
                // The measurement comes FIRST, because it describes the frame that has just
                // ended: the displacement between this tick and the last was produced by the
                // input written one tick ago, at the magnitude published one tick ago
                // (`DodgeAdapter.OnFrame`'s order, and for the same reason).
                _motion.Update(st.PlayerX, st.PlayerY, (float)dt, _lastScale);
                if (_ring != null)
                {
                    _book.Ingest(_ring, Stopwatch.Frequency, _options);
                    _book.Expire(now, _options);
                }
                RefreshProjMem();
                BuildSnapshot(st, now, dt, stale);
                if (_snapshot.Threats.Count > 0) _threatFrames++;
                DodgeDecision decision = _solver.Decide(_snapshot);
                lastDecision = decision;
                Publish(decision);

                _frames++;
                Count(decision);
                WriteDecision(decision, st, stale);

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
            Console.WriteLine(
                "dodge source mem={0} ring={1} threatFrames={2} frozenTotal={3} zones={4}",
                _memFrames, _ringFrames, _threatFrames, _live.Frozen, _live.ZoneChanges);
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
            // (`World.cs:12692`), so the actuator must be handed `world + rotation`. With the
            // measured rotation of 0.0 it is the identity, which is why it is one expression
            // and not a branch.
            float command = CommandHeading(decision.HeadingRadians, _options.Rotation);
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

        private void BuildSnapshot(SharedState st, double nowSeconds, double dt, bool stale)
        {
            _snapshot.Clear();
            _snapshot.Frame = _frames;
            _snapshot.ClockMs = (float)((nowSeconds - _epoch) * 1000.0);
            _snapshot.FrameSeconds = (float)dt;
            _snapshot.Stale = stale;
            _snapshot.Grid = default(CollisionWindow);   // no map on this seam: rules 1/2/3 degrade away

            PlayerView p = default(PlayerView);
            p.X = st.PlayerX;
            p.Y = st.PlayerY;
            p.Radius = (float)_options.PlayerRadius;
            p.Health = st.Health;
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
            p.IntentRadians = Normalize(st.InputAngle - (float)_options.Rotation);
            p.CourseRadians = _motion.CourseRadians;
            p.CourseValid = _motion.CourseValid;
            p.Dead = st.Health == 0;  // the wire's health is the honest death gate; a dead player cannot steer
            p.SafeWorld = false;
            _snapshot.Player = p;

            // Which sensor decides.  The memory walk is authoritative the moment it is armed,
            // including `count == 0`: "the probe sees no bullets" must not be overridden by a
            // ring still holding the last two seconds of spawns.  Before it is armed (the
            // MethodTable is still being learned, or the walk failed) the wire model is used.
            if (UseMem())
            {
                _live.Fill(_snapshot, _projSnap, _options);
                _memFrames++;
            }
            else if (_ring != null)
            {
                _book.Fill(_snapshot, nowSeconds, _options);
                _ringFrames++;
            }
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

        private void PrintProjMem()
        {
            if (_projmem == null)
            {
                Console.WriteLine("projmem       NOT FOUND ({0})", _projError ?? "not openable");
                return;
            }
            if (_projSnap == null)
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
            Console.WriteLine("  cost        {0} us (max {1} us)  spawns {2} votes {3}",
                _projSnap.CostUs, _projSnap.MaxCostUs, _projSnap.SpawnsSeen, _projSnap.Votes);
            Console.WriteLine("  source      {0}  (--source {1})", UseMem() ? "memory" : "wire", _options.ProjectileSource);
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
            _log.Write(UseMem() ? "M" : (_ring != null ? "R" : "N"));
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
            _log.Write(st.PlayerX.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" py=");
            _log.Write(st.PlayerY.ToString("0.000", CultureInfo.InvariantCulture));
            _log.Write(" hp=");
            _log.Write(st.Health.ToString(CultureInfo.InvariantCulture));
            _log.Write(" spd=");
            _log.Write(_motion.Speed.ToString("0.00", CultureInfo.InvariantCulture));
            _log.Write(" course=");
            _log.Write(_snapshot.Player.CourseValid
                ? _snapshot.Player.CourseRadians.ToString("0.000", CultureInfo.InvariantCulture)
                : "-");
            _log.Write(" steer=");
            _log.Write((! _options.DryRun && (ShouldSteer(d) || ShouldStop(d, _config.StandStops))) ? "1" : "0");
            _log.Write('\n');
            _logLines++;
            if ((_logLines % 50) == 0) _log.Flush();
        }

        private void PrintSummary(DodgeDecision d, SharedState st)
        {
            string line = string.Format(
                CultureInfo.InvariantCulture,
                "dodge {0,7:0.0}s threats={1,2} {2,-8} {3,-18} heading={4,7:0.0}deg hp={5,4} frames={6} moves={7} stand={8} escape={9} degraded={10} src={11} zone={12} frozen={13} spd={16:0.0} intent={17} course={18} pos=({14:0.00},{15:0.00})",
                RelSeconds, _snapshot.Threats.Count, d.Action, d.Reason,
                d.HeadingRadians * (180.0 / Math.PI), st.Health, _frames, _moves, _stands,
                _escapes, _degraded,
                UseMem() ? "mem" : (_ring != null ? "ring" : "none"),
                _projSnap != null ? _projSnap.Zone : 0,
                _live.FrozenLast,
                st.PlayerX, st.PlayerY,
                _motion.Speed,
                _snapshot.Player.IntentValid ? (_snapshot.Player.IntentRadians * (180.0 / Math.PI)).ToString("0.0", CultureInfo.InvariantCulture) : "-",
                _snapshot.Player.CourseValid ? (_snapshot.Player.CourseRadians * (180.0 / Math.PI)).ToString("0.0", CultureInfo.InvariantCulture) : "-");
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
            if (_projmem != null && _ownsProjmem) { _projmem.Dispose(); }
            _projmem = null;
            _projSnap = null;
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
