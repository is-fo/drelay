// SteeringPilot.cs -- Phase 3 Spike 3.1: can the hook move the player?
//
// =====================================================================================
// WHAT THIS IS, AND WHAT IT DELIBERATELY IS NOT
// =====================================================================================
//
// This is the movement question's experiment, and it contains **no dodge logic at all**.
// It answers one thing: can the hook make the client move the local player, through the
// client's own input path, in a way the client and the server both accept?
//
// The plan (IMPLEMENTATION-PLAN.md, Spike 3.1) names three candidate mechanisms and
// ranks them. This implements the first one:
//
//     GameScene.GameInput.MoveAngle / .Moving / .MoveSpeed
//
// and it implements it for a reason that is not convenience. `World.cs:12690-12692`
// reads exactly those three fields one line before it computes the frame's position
// delta (`:12710`), applies the client's own speed law (`PlayerFunctions.TilesPerSecond`,
// `:12697`), its own collision integrator (`:12714`) and its own timestamped move
// records (`:12769-12783`). Writing them means **the client itself** produces the
// movement, the `GmMove` packet and the history the server validates against -- so the
// outbound stream is legitimate by construction rather than by imitation. That is the
// property the whole phase rests on, and `RISKS.md` section 2a is the argument for it.
//
// It is NOT:
//
//   * a position write (`Player.Position = ...`), which `World.cs:12779-12780` shows the
//     integrator overwriting next frame and which desynchronises the history the
//     outbound `GmMove` is built from -- the same failure the reference engine warns
//     about as server snap-back;
//   * a `GmMove` injection, which would be the relay's business and would have to
//     invent the history array;
//   * the solver. Nothing here decides anything about bullets.
//
// =====================================================================================
// WHERE IT RUNS, AND WHY THAT PLACE
// =====================================================================================
//
// `World.hehe_EB2C_E5A5_EE82_E9C5_EF68(float logicDt, float frameDt)` is the movement
// integrator -- the input->position step (`World.cs:12666`). A **managed replacement**
// is installed on its entry, exactly as `FrameTickReplacement` and
// `CollisionObservation` are on theirs, so the replacement runs on the game's own
// thread with the game's own `call` beneath it (MANAGED-ENTRY-HANDOFF.md section 3).
//
// Why that method rather than the frame tick, which is already patched:
//
//   1. the write and the observation are the *same call*. The replacement writes the
//      input, calls through, and then reads `Player.Position` -- so the displacement it
//      measures is the displacement the client computed from the input it just wrote,
//      with no other writer in between and no frame boundary to blur it;
//   2. nothing else can rewrite the input between the write and the read. The frame
//      tick runs before `World.Update`, which is where this method is called from; a
//      write there would be a frame early and would be overwritten by the real input
//      poll in `PreUpdate`;
//   3. it is the entry point the Phase 3 solver needs anyway, so the plumbing built for
//      the spike is the plumbing the dodge uses.
//
// =====================================================================================
// WHAT IT MEASURES, AND WHY AN IN-PROCESS TEST IS NOT ENOUGH
// =====================================================================================
//
// "The player moved" is not the measurement. Two questions matter and they are
// different:
//
//   * **Did the client act on our input?** Measured as the angle between the commanded
//     direction and the realised per-frame displacement, in the *world* frame. A
//     healthy actuator gives a cosine near 1; a client that ignored us gives noise
//     around 0. The mean cosine per phase is the number, and it is computed offline
//     from the logged pairs as well as live.
//   * **Did the server accept it?** That is not answerable in-process: the client's
//     position is authoritative to itself. It is answered by the relay -- a `GmKicked`
//     (id 185) with a movement reason, or a snap-back in the position trace -- which is
//     why the spike's success criterion names the kick and why
//     `tools/steering_report.py` reads the session log for it.
//
// The commanded angle is recorded **along with the world rotation it was mixed with**,
// because `World.cs:12692` computes
//
//     angle = MoveAngle + (-WorldRotation + aimOffset)
//
// and a reader who has only the commanded number cannot tell a pilot that aimed wrong
// from a camera that was rotated. The aim offset is `0` normally and a resolved constant
// when the player has the effect at `Player.HasEffect(160)`.
//
// BOTH MODES NOW EXPRESS THE SAME KIND OF COMMAND -- A WORLD HEADING -- AND THE CAMERA IS
// COMPENSATED IN BOTH. `sweep` used to write its target straight into `MoveAngle` with no
// correction, so that the transform could be read off a table of written input against
// observed heading. That table is only meaningful with a still camera, and the run of
// `20261014-192048-p15744` proved it by rotating one: the per-phase cosines came out 0.829,
// -0.493, -0.619, 0.672, 0.694, which is a measurement of the operator's mouse. With the
// correction applied everywhere, the commanded world heading is the phase target in every
// mode, the observed heading must match it, and the residual is the transform's error
// rather than the camera's motion. The phase summary prints `mean WorldRotation` beside the
// cosine so that the correction's input is evidence instead of an assumption, and a
// `hold` run with the camera turned is now the cleanest way to read the transform's error.

using System;
using System.Globalization;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Drelay.Bootstrap
{
    /// <summary>
    /// A per-frame actuator for the local player's movement, plus the measurement of
    /// whether the client obeyed it.
    ///
    /// The mode is chosen by `DRELAY_MOVE_STEER`, which the launcher sets from
    /// `--move-steer`; with it unset (the default, and every run that is not Spike 3.1)
    /// <see cref="Resolve"/> still runs and still validates the field lookups, and
    /// <see cref="BeforeOriginal"/> does nothing but return.
    /// </summary>
    public static class SteeringPilot
    {
        // ---------------------------------------------------------------------------
        // Resolved game state. All of it is looked up once, at the resolve callback.
        // ---------------------------------------------------------------------------

        private static bool _resolved;
        private static bool _enabled;
        private static string _unresolvedReason = "not attempted";
        private static string _statusLine = "not attempted";

        private static FieldInfo _worldSharedField;
        private static FieldInfo _worldGameSceneField;
        private static FieldInfo _gameSceneInputField;
        private static FieldInfo _inputMovingField;
        private static FieldInfo _inputMoveSpeedField;
        private static FieldInfo _inputMoveAngleField;
        private static FieldInfo _angleRadiansField;
        private static FieldInfo _worldPlayerField;
        private static FieldInfo _worldPlayerDeadField;
        private static FieldInfo _worldSafeWorldField;
        private static FieldInfo _worldRotationField;
        private static FieldInfo _playerPositionField;
        private static FieldInfo _positionXField;
        private static FieldInfo _positionYField;
        private static FieldInfo _playerHealthField;
        private static FieldInfo _playerSpiritModeField;

        private static Func<object> _getWorld;
        private static Func<object, object> _getGameScene;
        private static Func<object, object> _getInput;
        private static Action<object, bool> _setMoving;
        private static Action<object, float> _setMoveSpeed;

        /// <summary>
        /// Writes `GameInput.MoveAngle.Radians` on a live input object -- the actuator's own
        /// instruction, and the whole of Phase 3's write path.
        /// </summary>
        private static Action<object, float> _setMoveAngleRadians;

        /// <summary>
        /// Writes `Angle.Radians` on the pilot's own boxed `Angle`. Used by <see cref="Warm"/>'s
        /// round trip and by nothing else: its receiver is an `Angle`, not a `GameInput`, so it
        /// cannot write the input the client reads.
        /// </summary>
        private static Action<object, float> _setBoxedAngleRadians;

        private static Func<object, float> _getMoveAngleRadians;

        /// <summary>
        /// `float Get(object)` for the boxed `Angle` itself -- the receiver the write-read round
        /// trip in <see cref="Warm"/> needs.
        ///
        /// THIS IS NOT `_getMoveAngleRadians`, AND CONFUSING THE TWO KILLED THE GAME AT STARTUP ON
        /// EVERY RUN. `_getMoveAngleRadians` is
        /// `FieldAccessor.NestedFloat(GameInput.MoveAngle, Angle.Radians)`: its IL casts the
        /// receiver to `GameInput` and then takes the address of the inline `Angle` to read
        /// `Radians` out of it. That is the right accessor for a live input object and the wrong
        /// one for the pilot's own boxed `Angle`. Handing the box to it makes the runtime run
        /// `castclass GameInput` on a boxed *value type*, and that is not an
        /// `InvalidCastException` a `catch` can hold: `CastHelpers.ChkCastClassSpecial` walks the
        /// cast source's method-table chain, the boxed struct has no such chain, and the walk
        /// faults -- an `AccessViolationException` at `System.Private.CoreLib+0x420D03` that
        /// terminates the process before any managed handler sees it. The captured managed stack
        /// is the receipt:
        ///
        ///     Fatal error. System.AccessViolationException: Attempted to read or write protected memory.
        ///        at System.Runtime.CompilerServices.CastHelpers.ChkCastClassSpecial(Void*, System.Object)
        ///        at DynamicClass.DrelayField_MoveAngle.Radians(System.Object)
        ///        at Drelay.Bootstrap.SteeringPilot.Warm()
        ///        at Drelay.Bootstrap.HookEntry.ResolveOffsetsAfterStartup()
        ///        at Drelay.Bootstrap.ManagedArmingProbe.OnResolve()
        ///
        /// It was first mis-attributed to the `RuntimeHelpers.PrepareMethod` pass that used to sit
        /// in `Warm` (PHASE3-SCOPE.md section 5 recorded it that way, and the pass was removed on
        /// that theory). Removing the pass did not stop the crash, because the crash was here. A
        /// `castclass` whose source type is a boxed struct is not a check that fails safely, which
        /// is why the accessor a round trip uses has to be typed to the receiver it is given.
        /// </summary>
        private static Func<object, float> _getBoxedAngleRadians;
        private static Func<object, object> _getPlayer;
        private static Func<object, bool> _getPlayerDead;
        private static Func<object, bool> _getSafeWorld;
        private static Func<object, float> _getPositionX;
        private static Func<object, float> _getPositionY;
        private static Func<object, double> _getHealth;
        private static Func<object, bool> _getSpiritMode;

        /// <summary>
        /// `World.WorldRotation` is `public static` (`World.cs:4212`), so its accessor
        /// takes no object. A separate field rather than one more entry in the object-shaped
        /// list above, because a `Func<object, float>` here would let a caller pass any
        /// object at all and still compile.
        /// </summary>
        private static Func<float> _getWorldRotationStatic;

        /// <summary>
        /// One boxed `Angle`, written in place once per frame.
        ///
        /// WHY A BOX, WHICH IS NORMALLY THE THING TO AVOID. `MoveAngle` is an inline
        /// struct field on the input object, so setting it means either calling the
        /// game's `Angle(GamePoint)` constructor through reflection -- which allocates a
        /// `GamePoint`, an `Angle` and an `object[]` per write -- or writing the struct's
        /// only field in place. The box is created once (its type comes from the field,
        /// so it cannot be the wrong struct) and `FieldInfo.SetValue` copies its payload
        /// into the live field, so the steady-state write allocates nothing.
        /// </summary>
        private static object _boxedAngle;
        private static Type _angleType;

        /// <summary>
        /// The input-frame radians the pilot last wrote -- `worldHeading + WorldRotation` since the
        /// correction became unconditional in every mode.
        /// </summary>
        private static float _commandedRadians = float.NaN;

        /// <summary>
        /// The input-frame radians written on the PREVIOUS call -- the one the displacement
        /// measured at the start of this call was produced by. See `Accumulate`/`EndCall`.
        /// </summary>
        private static float _prevCommandedRadians = float.NaN;

        /// <summary>`World.WorldRotation` as read on the previous call.</summary>
        private static float _prevRotation;

        /// <summary>`World.WorldRotation` as read on this call, aged into `_prevRotation` by `EndCall`.</summary>
        private static float _lastRotation;

        // ---------------------------------------------------------------------------
        // Mode and state.
        // ---------------------------------------------------------------------------

        private static string _mode = "off";
        private static float[] _phaseTargets;          // degrees, in the frame the mode says
        private static string[] _phaseNames;
        private static int _phaseFrames = 240;         // frames per phase; 0 means "no limit"

        /// <summary>
        /// `DRELAY_MOVE_STEER=dodge`: the heading comes from `DodgeAdapter` instead of from a plan.
        ///
        /// THIS IS DELIVERABLE 3.3'S ACTING END -- the one path in this project that moves the player
        /// on the solver's word. It runs no phases, so `_phaseTargets` is empty and every phase
        /// helper returns immediately; what replaces them is one slot read per integrator call.
        /// </summary>
        private static bool _dodgeMode;
        private static long _dodgeYielded;
        private static long _dodgeWritten;
        private static long _dodgeStopped;
        private static bool _dodgeWarnedNotActing;

        private static long _frame;
        private static int _phase;
        private static bool _finished;
        private static long _phaseStartFrame;
        private static int _startupGrace;
        private static float _lastX = float.NaN;
        private static float _lastY = float.NaN;
        private static int _skippedNoPlayer;
        private static int _skippedNotAlive;

        // The phase's circular accumulators for the correction's own evidence: the camera rotation
        // the phase mixed in, so the transform's input is a printed number.
        private static double _phaseSumRotSin;
        private static double _phaseSumRotCos;

        // Per-phase accumulators for the live summary.
        private static long _phaseMoved;
        private static double _phaseSumCosine;
        private static double _phaseSumAbs;
        private static double _phaseSumSin;
        private static double _phaseSumCos;

        private static long _loggedFrames;
        private static int _failureLogged;
        private static int _fireFailureLogged;
        private static long _totalMoved;

        /// <summary>Whether the field lookups resolved, for the startup log and the summary.</summary>
        public static bool Resolved => _resolved;

        /// <summary>Why not, when they did not.</summary>
        public static string UnresolvedReason => _unresolvedReason;

        /// <summary>Whether a steering experiment is actually being run.</summary>
        public static bool Enabled => _enabled;

        /// <summary>
        /// One line per frame is a lot of log; every 15 is a quarter-second at 60 Hz.
        ///
        /// IT WAS 60, AND THE FIRST TWO LIVE RUNS ARE WHY IT IS NOT. Both were closed by hand
        /// about two seconds after the patch went live, and at 60 frames between lines -- with
        /// the first line at frame 60 -- they produced **zero** `steer frame` lines between
        /// them. The report could then only say "the replacement was not entered", which is
        /// the wrong reading of a run that had armed and begun its first phase. A spike whose
        /// evidence arrives one second after it starts has to log faster than that; the cost
        /// is one line a quarter-second for the seconds it runs.
        /// </summary>
        private const int LogEveryFrames = 15;

        /// <summary>
        /// Frames of live world before a phase may start, so the first phase is not
        /// measured against a player that has not finished entering the zone.
        /// </summary>
        private const int StartupGraceFrames = 30;

        /// <summary>
        /// Displacement below this is not movement and is excluded from the heading
        /// statistics. It is deliberately tiny: "did he move at all" is answered by the
        /// moved-count, and a floor large enough to matter would quietly delete the slow
        /// frames a `Slowed` tier produces.
        /// </summary>
        private const float MovementFloor = 0.0005f;

        // ===================================================================================
        // Resolution
        // ===================================================================================

        /// <summary>
        /// Find every field the pilot touches, and parse the mode.
        ///
        /// Returns false with a reason rather than throwing: the pilot is Phase 3's
        /// experiment, and the frame read, the patch and Phase 2's evidence must all
        /// survive its failure.
        /// </summary>
        public static bool Resolve(Assembly game)
        {
            try
            {
                _mode = (Environment.GetEnvironmentVariable("DRELAY_MOVE_STEER") ?? "").Trim();
                _enabled = _mode.Length > 0 && !string.Equals(_mode, "off", StringComparison.OrdinalIgnoreCase);

                Type worldType = game.GetType(ManagedArmingProbe.WorldTypeName);
                if (worldType == null)
                {
                    _unresolvedReason = "type " + ManagedArmingProbe.WorldTypeName + " not found";
                    _statusLine = "the steering pilot is NOT available: " + _unresolvedReason;
                    return false;
                }

                const BindingFlags Any =
                    BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;

                _worldSharedField = worldType.GetField("Shared", Any);
                _worldGameSceneField = worldType.GetField("GameScene", Any);
                _worldPlayerField = worldType.GetField("Player", Any);
                _worldPlayerDeadField = worldType.GetField("PlayerDead", Any);
                _worldSafeWorldField = worldType.GetField("SafeWorld", Any);
                // NOT IN THE REQUIRED LIST. `WorldRotation` is resolved here and checked by
                // `ResolveRotation`, which `StartupHook` calls first; a build that renamed
                // it costs the `hold` mode's aim correction and nothing else, and a required
                // field that fails the whole pilot would turn "one optional accessor moved"
                // into "the experiment cannot run".
                _worldRotationField = worldType.GetField("WorldRotation", Any);

                // THE `GameScene` *FIELD*, NOT `World.Scene` CAST TO A `GameScene`. The
                // client reaches its input through `GameScene.GameInput` (`World.cs:12690`)
                // and `World` holds a `public readonly GameScene GameScene`
                // (`World.cs:4306`) -- a typed field, so one type is found rather than an
                // inheritance walk from the base `Scene` plus a cast.
                Type gameSceneType = _worldGameSceneField?.FieldType;
                _gameSceneInputField = gameSceneType?.GetField("GameInput", Any);
                Type inputType = _gameSceneInputField?.FieldType;

                _inputMovingField = inputType?.GetField("Moving", Any);
                _inputMoveSpeedField = inputType?.GetField("MoveSpeed", Any);
                _inputMoveAngleField = inputType?.GetField("MoveAngle", Any);
                _angleType = _inputMoveAngleField?.FieldType;
                _angleRadiansField = _angleType?.GetField("Radians", Any);

                Type playerType = game.GetType(ManagedArmingProbe.PlayerTypeName);
                _playerPositionField = playerType?.GetField("Position", Any);
                _playerHealthField = playerType?.GetField("Health", Any);
                _playerSpiritModeField = playerType?.GetField("SpiritMode", Any);
                Type positionType = _playerPositionField?.FieldType;
                _positionXField = positionType?.GetField("X");
                _positionYField = positionType?.GetField("Y");

                string missing = Missing();
                if (missing != null)
                {
                    _unresolvedReason = "field(s) not found: " + missing;
                    _statusLine = "the steering pilot is NOT available: " + _unresolvedReason
                                  + " -- the frame read and the patch are unaffected";
                    return false;
                }

                // THE DELEGATES, NOT `FieldInfo.GetValue`. A patrol through the reflection
                // API on the frame path boxes every value it reads, and `FieldAccessor`
                // exists because that cost was measured (PHASE2-SCOPE.md section 4.11).
                // The reads borrow it outright; the writes need setters it does not have
                // yet, emitted here for the same reason.
                _getWorld = FieldAccessor.Static(_worldSharedField);
                _getGameScene = FieldAccessor.Reference(_worldGameSceneField);
                _getInput = FieldAccessor.Reference(_gameSceneInputField);
                _getPlayer = FieldAccessor.Reference(_worldPlayerField);
                _getPlayerDead = FieldAccessor.Bool(_worldPlayerDeadField);
                _getSafeWorld = FieldAccessor.Bool(_worldSafeWorldField);
                _getPositionX = FieldAccessor.NestedFloat(_playerPositionField, _positionXField);
                _getPositionY = FieldAccessor.NestedFloat(_playerPositionField, _positionYField);
                _getHealth = FieldAccessor.Double(_playerHealthField);
                _getSpiritMode = FieldAccessor.Bool(_playerSpiritModeField);
                _getWorldRotationStatic = FieldAccessor.StaticFloat(_worldRotationField);

                _setMoving = FieldAccessor.BoolSetter(_inputMovingField);
                _setMoveSpeed = FieldAccessor.FloatSetter(_inputMoveSpeedField);
                // THE ACTUATOR'S REAL WRITE, AND IT IS THE NESTED ONE. `MoveAngle` is an inline
                // `Angle` struct inside `GameInput`, so the setter has to address the field
                // *through* the input object -- `ldflda MoveAngle; stfld Radians`. The box-shaped
                // setter below is a different instruction with a different receiver, and using it
                // here is what made the first live sweep walk due south whatever it commanded.
                _setMoveAngleRadians = FieldAccessor.NestedFloatSetter(_inputMoveAngleField, _angleRadiansField);
                _getMoveAngleRadians = FieldAccessor.NestedFloat(_inputMoveAngleField, _angleRadiansField);
                // The box-shaped pair, for the warm-up round trip only. See their own notes: the
                // live-input accessors above are not interchangeable with these, in either
                // direction, and confusing them is not a rejected call but a frame that writes
                // nowhere or an access violation.
                _setBoxedAngleRadians = FieldAccessor.FloatSetter(_angleRadiansField);
                _getBoxedAngleRadians = FieldAccessor.Float(_angleRadiansField);

                // The box has to be the game's own struct type -- `Angle` has exactly one
                // field (`Radians`, `Angle.cs:18`) but the runtime checks the type on the
                // way into `SetValue`, so a stand-in would fail at the write rather than
                // at the resolve, which is the wrong place to find out.
                _boxedAngle = Activator.CreateInstance(_angleType);

                ParsePlan();
                _resolved = true;
                _statusLine = BuildStatus();
                return true;
            }
            catch (Exception ex)
            {
                _unresolvedReason = ex.GetType().Name + ": " + ex.Message;
                _statusLine = "the steering pilot is NOT available: " + _unresolvedReason
                              + " -- the frame read and the patch are unaffected";
                return false;
            }
        }

        private static string Missing()
        {
            string[] names =
            {
                "World.Shared", "World.GameScene", "World.Player", "World.PlayerDead", "World.SafeWorld",
                "GameScene.GameInput", "GameInput.Moving", "GameInput.MoveSpeed",
                "GameInput.MoveAngle", "Angle.Radians", "Player.Position", "Player.Health",
                "Player.SpiritMode", "position.X", "position.Y",
            };
            FieldInfo[] fields =
            {
                _worldSharedField, _worldGameSceneField, _worldPlayerField, _worldPlayerDeadField,
                _worldSafeWorldField, _gameSceneInputField, _inputMovingField,
                _inputMoveSpeedField, _inputMoveAngleField, _angleRadiansField, _playerPositionField,
                _playerHealthField, _playerSpiritModeField, _positionXField, _positionYField,
            };
            var missing = new System.Collections.Generic.List<string>();
            for (int i = 0; i < fields.Length; i++)
            {
                if (fields[i] == null)
                {
                    missing.Add(names[i]);
                }
            }
            return missing.Count == 0 ? null : string.Join(", ", missing);
        }

        private static string BuildStatus()
        {
            if (!_enabled)
            {
                return "the steering pilot resolved all 15 field(s) and is IDLE "
                       + "(DRELAY_MOVE_STEER unset); the movement replacement, if patched, only calls through";
            }
            // DODGE MODE HAS NO PHASES, AND THE CHECK BELOW USED TO CALL THAT A REJECTION. It read
            // `_phaseTargets.Length == 0` as "the mode parser refused", which is true of every mode
            // except the one whose whole definition is that it has no plan -- so the first live
            // dodge would have reported itself disarmed on the line the operator reads first.
            if (_dodgeMode)
            {
                return "the steering pilot is ARMED: mode 'dodge' -- the heading written each frame "
                       + "is DodgeAdapter's decision, and a frame it publishes no command is left to "
                       + "the player's own input";
            }
            if (_phaseTargets.Length == 0)
            {
                return "the steering pilot is ARMED but its mode was rejected: " + _unresolvedReason;
            }
            return "the steering pilot is ARMED: mode '" + _mode + "', " + _phaseTargets.Length
                   + " phase(s) of " + _phaseFrames + " frame(s)";
        }

        /// <summary>A sentence for the startup log: what was resolved, and what will happen.</summary>
        public static string Status()
        {
            return _statusLine;
        }

        /// <summary>
        /// Resolve `World.WorldRotation` separately, and FIRST, because it is the one field
        /// the pilot can live without.
        ///
        /// `hold` mode aims at a world heading and is wrong without it; `sweep` mode does
        /// not use it at all, because what it measures is the mapping the rotation takes
        /// part in. So a missing rotation degrades the hold and must not disable the sweep
        /// -- which is why it is not in <see cref="Resolve"/>'s mandatory list and why a
        /// failure here is silent rather than fatal. It is a `public static float`
        /// (`World.cs:4212`), so a rename in a future build is a plausible way to lose it.
        /// </summary>
        internal static void ResolveRotation(Assembly game)
        {
            try
            {
                Type worldType = game.GetType(ManagedArmingProbe.WorldTypeName);
                _worldRotationField = worldType?.GetField("WorldRotation",
                    BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static);
            }
            catch
            {
                _worldRotationField = null;
            }
        }

        /// <summary>
        /// Prints the plan to the log, once, at resolve time. A run whose mode was
        /// rejected says so here rather than looking like a pilot that chose to do
        /// nothing.
        /// </summary>
        public static void LogPlan()
        {
            HookEntry.AppendLog("INFO", Status());
            if (_enabled && _phaseTargets.Length > 0)
            {
                HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                    "steering plan: {0} phase(s), {1} frame(s) each, target frame world heading"
                    + " (MoveAngle = world heading + WorldRotation, applied in every mode)",
                    _phaseTargets.Length, _phaseFrames));
            }
            HookEntry.FlushLog();
        }

        // ===================================================================================
        // The plan: what `DRELAY_MOVE_STEER` means
        // ===================================================================================

        /// <summary>
        /// Parse the mode string. Grammar, in full:
        ///
        ///     off                     do nothing (the default)
        ///     sweep[:frames]          walk 8 world headings 45 degrees apart
        ///     sweepfast[:frames]      the same, 120 frames each unless overridden
        ///     hold:degrees[:frames]   hold one world heading
        ///     hold:degrees            hold until the run ends
        ///     dodge                   the heading is `DodgeAdapter`'s decision, frame by frame
        ///
        /// A malformed mode is not fatal: it is logged and the pilot stays idle, because a
        /// typo in an experiment's name must not be a run that silently does something
        /// else. That is the rule the AutoNexus settings follow (docs/AUTONEXUS.md
        /// section 7), and the alternative -- a default direction -- would be a run that
        /// moves the player when the operator asked for something the parser did not
        /// understand.
        /// </summary>
        private static void ParsePlan()
        {
            string[] parts = _mode.Split(':');
            string verb = parts[0].ToLowerInvariant();

            switch (verb)
            {
                case "dodge":
                {
                    // NO PHASES, AND THAT IS THE WHOLE MODE. The ring is not walked here: the
                    // decision arrives from the frame tick and this pilot is only the writer.
                    _dodgeMode = true;
                    _phaseFrames = 0;
                    _phaseTargets = new float[0];
                    _phaseNames = new string[0];
                    HookEntry.AppendLog("INFO", "steering mode `dodge`: the heading written each "
                        + "frame is DodgeAdapter's decision, converted from a world heading to an "
                        + "input angle; every frame the adapter publishes no command, the input is "
                        + "left exactly as the player's own hands left it");
                    HookEntry.FlushLog();
                    break;
                }

                case "sweep":
                case "sweepfast":
                {
                    // EIGHT EVENLY SPACED WORLD HEADINGS, AND THE CORRECTION IS APPLIED TO ALL OF
                    // THEM. The first version wrote the target straight into `GameInput.MoveAngle`
                    // with no correction, reasoning that a sweep should measure the mapping by
                    // writing a known input and reading the world heading back. That reasoning holds
                    // only while the camera is still, and the session of `20261014-192048-p15744`
                    // rotated the camera through every phase: the phase cosines came out 0.829,
                    // -0.493, -0.619, 0.672, 0.694, which measures the mouse as much as the
                    // transform. The correction now runs in every mode, so the commanded WORLD
                    // heading is `target` whether or not the camera moves, and the observed heading
                    // must match it -- a null test, and a stronger one. The camera's own contribution
                    // is reported per phase (`mean WorldRotation`) rather than left to be guessed.
                    _phaseFrames = verb == "sweepfast" ? 120 : 240;
                    if (parts.Length > 1 && int.TryParse(parts[1], NumberStyles.Integer,
                                                         CultureInfo.InvariantCulture, out int frames)
                        && frames > 0)
                    {
                        _phaseFrames = frames;
                    }
                    _phaseTargets = new float[8];
                    _phaseNames = new string[8];
                    for (int i = 0; i < 8; i++)
                    {
                        _phaseTargets[i] = i * 45f;
                        _phaseNames[i] = "world heading " + (i * 45) + "deg";
                    }
                    break;
                }

                case "hold":
                {
                    if (parts.Length < 2 || !float.TryParse(parts[1], NumberStyles.Float,
                                                            CultureInfo.InvariantCulture, out float degrees))
                    {
                        _unresolvedReason = "hold needs a heading in degrees, e.g. hold:90";
                        _enabled = false;
                        _phaseTargets = new float[0];
                        _phaseNames = new string[0];
                        return;
                    }
                    _phaseFrames = 0;
                    if (parts.Length > 2 && int.TryParse(parts[2], NumberStyles.Integer,
                                                         CultureInfo.InvariantCulture, out int frames)
                        && frames > 0)
                    {
                        _phaseFrames = frames;
                    }
                    _phaseTargets = new[] { degrees };
                    _phaseNames = new[] { "hold " + degrees.ToString("0.#", CultureInfo.InvariantCulture) + "deg" };
                    break;
                }

                default:
                    _unresolvedReason = "unrecognised DRELAY_MOVE_STEER mode '" + _mode + "'";
                    _enabled = false;
                    _phaseTargets = new float[0];
                    _phaseNames = new string[0];
                    break;
            }
        }

        // ===================================================================================
        // The per-frame entry, called from the movement replacement
        // ===================================================================================

        /// <summary>
        /// Called at the TOP of the movement integrator's replacement, before the original
        /// runs, so the write is the input the original reads.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static void BeforeOriginal()
        {
            if (!_resolved || !_enabled || _finished)
            {
                return;
            }

            _frame++;

            try
            {
                object world = _getWorld();
                if (world == null)
                {
                    _skippedNoPlayer++;
                    return;
                }

                // THE GAME'S OWN GATES, READ RATHER THAN GUESSED. `World.cs:12673` stops
                // all input when the player is dead or transferring to spirit, and
                // `:12683` bypasses the whole movement branch while knocked up. Writing
                // the input through any of those is at best ignored and at worst a write
                // into a frame the client is about to override; either way it is not
                // evidence, so the pilot waits rather than producing a table of zeroes.
                if (_getPlayerDead(world) || _getSafeWorld(world))
                {
                    _skippedNotAlive++;
                    return;
                }

                object player = _getPlayer(world);
                if (player == null)
                {
                    _skippedNoPlayer++;
                    return;
                }
                if (_getSpiritMode(player) || _getHealth(player) <= 0.0)
                {
                    _skippedNotAlive++;
                    return;
                }

                if (_startupGrace < StartupGraceFrames)
                {
                    _startupGrace++;
                    return;
                }

                object input = _getInput(_getGameScene(world));
                if (input == null)
                {
                    _skippedNoPlayer++;
                    return;
                }

                float x = _getPositionX(player);
                float y = _getPositionY(player);
                float rotation = _getWorldRotationStatic();

                // THE PREVIOUS FRAME'S DISPLACEMENT IS MEASURED AGAINST THE PREVIOUS
                // FRAME'S COMMAND, and that ordering is why the measurement is taken here
                // rather than after the original runs: the call through the trampoline is
                // about to rewrite `Player.Position`, and the delta between that new
                // position and the one read last frame is the client's own response to
                // the input it read last frame -- the number this spike exists to produce.
                float dx = float.NaN;
                float dy = float.NaN;
                if (!float.IsNaN(_lastX) && !float.IsNaN(_lastY)
                    && !float.IsNaN(_prevCommandedRadians))
                {
                    dx = x - _lastX;
                    dy = y - _lastY;
                    Accumulate(dx, dy);
                }
                _lastX = x;
                _lastY = y;

                // ONCE, BEFORE THE FIRST REAL WRITE, AND ON THE SAME OBJECT: the nested setter and
                // the nested getter, so "the write landed" is measured rather than assumed.
                ProveInputWrite(input);

                // WHERE THE COMMAND COMES FROM IS THE WHOLE OF DELIVERABLE 3.3.
                //
                // In every spike mode the heading is this pilot's own plan: eight phases, or one
                // held heading. In `dodge` mode it comes from the solver, through the slot the
                // adapter publishes from the frame tick -- and the pilot writes exactly what it is
                // given and nothing else.
                //
                // `DodgeCommand.None` MEANS "WRITE NOTHING", NOT "WRITE ZERO". The client re-polls
                // the real input in `PreUpdate`, every frame, so a frame this pilot does not write is
                // a frame the player's own hands still own. That is section 5.7's intent
                // preservation, and it is the difference between a dodge the operator can fight
                // through and a dodge that takes the wheel.
                float commanded = float.NaN;
                bool wrote = true;
                if (_dodgeMode)
                {
                    // THE LIKELIEST OPERATOR MISTAKE, NAMED ONCE. `--move-steer dodge` without
                    // `--dodge-act` is a pilot that is armed, entered, and correct -- and writes
                    // nothing, for ever, because no command is ever published. From the outside that
                    // is indistinguishable from a solver that never got a threat, and both are
                    // silent. `DodgeAdapter.Acts` is the difference, so it is said out loud.
                    if (!_dodgeWarnedNotActing && !DodgeAdapter.Acts)
                    {
                        _dodgeWarnedNotActing = true;
                        HookEntry.AppendLog("WARN", "steering mode `dodge` is on but DodgeAdapter is "
                            + "NOT acting (DRELAY_DODGE_ACT unset, or DRELAY_DODGE unset, or the "
                            + "adapter did not resolve), so no command will ever arrive and this "
                            + "pilot will yield to the player's own input on every frame");
                        HookEntry.FlushLog();
                    }

                    DodgeCommand command = DodgeAdapter.TakeCommand(out float heading, out float scale);
                    switch (command)
                    {
                        case DodgeCommand.Move:
                            // THE WORLD-TO-INPUT CONVERSION IS THE SAME ONE `PhaseAngle` MAKES, and
                            // it matters more here than anywhere: the solver's headings come from
                            // world geometry, and `World.cs:12692` turns the input angle back into a
                            // world heading by subtracting the camera's rotation. Writing the world
                            // heading raw is a dodge that is correct only while the camera happens
                            // to sit at zero -- which is exactly what the sweep of
                            // `20261014-192048-p15744` measured, at 0.829, -0.493 and -0.619.
                            commanded = heading + rotation;
                            WriteInput(input, commanded, scale);
                            _dodgeWritten++;
                            break;

                        case DodgeCommand.Stop:
                            // Section 5.4's preferred answer, made real. `stand` is not "keep the
                            // heading you had" -- it is not moving, and leaving the player's own
                            // input in place would walk them on into the threat the solver had just
                            // decided they were safe from.
                            commanded = heading + rotation;
                            StopInput(input);
                            _dodgeStopped++;
                            break;

                        default:
                            _dodgeYielded++;
                            wrote = false;
                            break;
                    }
                }
                else
                {
                    AdvancePhase();
                    commanded = PhaseAngle(rotation);
                    WriteInput(input, commanded);
                }

                if (wrote)
                {
                    // The two-frame pipeline the accumulator above depends on: this call's input is
                    // next call's displacement, so the values are aged only after the write.
                    EndCall(rotation, commanded);
                    LogFrame(input, rotation, x, y, dx, dy, commanded);
                }
                else if ((_dodgeYielded % LogEveryFrames) == 0)
                {
                    // A YIELDED FRAME IS EVIDENCE, AND ITS ABSENCE WOULD NOT BE. The adapter's own
                    // report counts commands; this line is what says the pilot was running and
                    // chose to leave the input alone, which is otherwise indistinguishable from a
                    // pilot that was never patched.
                    HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                        "steer dodge: frame {0} yielded to the player's own input (no command from "
                        + "the adapter); written {1}, stopped {2}, yielded {3}",
                        _frame, _dodgeWritten, _dodgeStopped, _dodgeYielded));
                    HookEntry.FlushLog();
                }
            }
            catch (Exception ex)
            {
                // SWALLOWED, COUNTED, AND NAMED ONCE, for the reason the frame
                // replacement's own catch states: an exception escaping into the game's
                // movement tick would be far worse than a missed experiment. The one
                // thing that must not happen is a silent swallow, because that reads as
                // "the pilot ran and chose to do nothing".
                if (System.Threading.Interlocked.Exchange(ref _failureLogged, 1) == 0)
                {
                    HookEntry.AppendLog("ERROR", "the steering pilot threw; the game is unaffected "
                                                 + "and the movement tick continues untouched: "
                                                 + ex.GetType().Name + ": " + ex.Message);
                    HookEntry.FlushLog();
                }
            }
        }

        /// <summary>
        /// Whether the nested input write has been proved once, on a live input, this run.
        /// </summary>
        private static bool _inputWriteProved;

        /// <summary>
        /// Prove the actuator's *real* instruction once, on the first live input object, and say
        /// so in the log -- then write the commanded angle over it in the same frame.
        ///
        /// WHY HERE AND NOT IN <see cref="Warm"/>. The instruction is
        /// `ldflda GameInput.MoveAngle; stfld Angle.Radians`, and its receiver is a `GameInput`.
        /// `GameInput` is abstract, and the runtime refuses to build one by either route a
        /// warm-up could use (`Activator.CreateInstance` and `RuntimeHelpers.GetUninitializedObject`
        /// both throw `MemberAccessException: Cannot create an abstract class`, measured). The one
        /// object that is a real `GameInput` is the game's own input, and it exists only once the
        /// world does -- which is the frame this runs on.
        ///
        /// The write is invisible to the client: it is overwritten by the commanded angle before
        /// the original integrator runs, inside the same call. What it buys is the difference
        /// between the previous run's evidence and a proof -- that run wrote `0.0 rad`, read back
        /// `4.7124 rad`, and the only reason the frame log could say so at all is that the read
        /// used the *nested* accessor while the write did not. A first-frame round trip makes the
        /// two impossible to confuse: it writes and reads through the same pair the actuator uses.
        ///
        /// It is a CHECK, not a gate: a mismatch is logged once and the run continues, because the
        /// per-frame `wrote`/`read-back` lines and check A of the report are the real measurement
        /// and a spike that refuses to steer on a failed self-check produces no evidence at all.
        /// </summary>
        private static void ProveInputWrite(object input)
        {
            if (_inputWriteProved)
            {
                return;
            }
            _inputWriteProved = true;
            try
            {
                _setMoveAngleRadians(input, 0.25f);
                float readBack = _getMoveAngleRadians(input);
                HookEntry.AppendLog(readBack == 0.25f ? "INFO" : "ERROR", string.Format(
                    CultureInfo.InvariantCulture,
                    "steering input write proved on the first live input: the nested setter wrote "
                    + "0.25 rad into MoveAngle and the nested getter read back {0:0.####}",
                    readBack));
                HookEntry.FlushLog();
            }
            catch (Exception ex)
            {
                HookEntry.AppendLog("ERROR", "the nested input write threw on its first live input; "
                                             + "the frame continues and the sweep will show what "
                                             + "reached the client: " + ex.GetType().Name + ": "
                                             + ex.Message);
                HookEntry.FlushLog();
            }
        }

        /// <summary>
        /// Write the steering input. This is the whole actuator: three field writes into
        /// the object the client's own integrator reads one line later.
        ///
        /// THE `MoveAngle` WRITE IS NESTED, AND IT WAS NOT, WHICH IS WHY THE FIRST SWEEP WALKED
        /// DUE SOUTH. `MoveAngle` is an `Angle` **struct** inlined in `GameInput`, so setting it
        /// means `ldflda MoveAngle; stfld Radians` on the input object --
        /// `FieldAccessor.NestedFloatSetter`. The first version called
        /// `FieldAccessor.FloatSetter(Angle.Radians)` instead, whose IL casts its receiver to
        /// `Angle` and writes there: the angle went into the pilot's own box and the input kept
        /// the client's value, on every frame, while `Moving` and `MoveSpeed` -- the two writes
        /// whose receiver *is* the input -- landed correctly. The player therefore moved, at the
        /// client's own speed, in whatever direction the client's own input poll last produced,
        /// which is exactly what the run's log shows:
        ///
        ///     steer frame 31 phase 1 cmd 0.0deg wrote 0.0000rad read-back 4.7124rad ...
        ///     steering phase 1 (input 0deg): ... observed heading -90.0deg, moved on 240 frame(s)
        ///
        /// **NO MANAGED CALL HERE, AND THE HONEST REASON IS NOT THAT ONE WAS PROVEN
        /// GUILTY.** The first version wrote `MoveAngle` with `FieldInfo.SetValue(input,
        /// boxedAngle)`, which is the obvious way and the wrong one: for an inline value-type
        /// field the runtime copies the boxed payload through its own type-token-driven
        /// helper, and that helper is a managed-to-managed call reached from inside this
        /// replacement's frame -- the frame MinHook's `jmp` created. That was *suspected* when
        /// the first two live runs died inside `coreclr.dll` a second after the pilot began,
        /// and the suspicion was **wrong**: the third run, with steering switched off and this
        /// target never patched, produced the same fatal error, and the operator identified
        /// the trigger -- closing the game by hand. See PHASE3-SCOPE.md section 5.1.
        ///
        /// What replaces it is the same emitted `stfld` the sensor and the collision hook have
        /// used for thousands of frames: the accessor compiles its IL once, at resolve, and every
        /// later call is one `stfld` on an object already in hand. So the change is kept, on its
        /// merits rather than on a diagnosis -- it removes a boxed argument, a type-token copy and
        /// the reflection dispatcher from a frame path, and it makes this pilot's access pattern
        /// the one that already has a hundred thousand frames of evidence behind it. The
        /// reasoning is left visible because a "fix" whose premise was wrong is exactly the
        /// kind of thing that gets re-litigated later.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void WriteInput(object input, float angle)
        {
            _commandedRadians = angle;
            _setMoveAngleRadians(input, angle);
            _setMoving(input, true);
            _setMoveSpeed(input, 1f);
            DodgeAdapter.NoteWrittenScale(1.0f);
        }

        /// <summary>
        /// The same write at a fraction of the client's own speed, which is what the solver's
        /// `SpeedScale` asks for.
        ///
        /// WHY A MAGNITUDE AND NOT A HEADING ALONE. `World.cs:12710` computes
        /// `delta = unit(angle) * tilesPerSecond * dt * moveSpeed`, so `GameInput.MoveSpeed` is the
        /// per-frame step multiplier -- and the solver's candidates are placed at `0.35 b`, `0.7 b`
        /// and `1.0 b`, where `b` is one full frame's budget. Writing the heading at full speed
        /// would carry the player three times past a near candidate and land them wherever that
        /// direction happens to lead, which is a different decision from the one that was made.
        ///
        /// THE SCALE IS ALSO REPORTED TO THE ADAPTER, because the adapter measures the player's speed
        /// from the displacement the client produces and a half-speed write produces a half-speed
        /// displacement. Without this the dodge would halve its own budget every frame it moved at
        /// half speed, and collapse to a standstill in a handful of frames.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void WriteInput(object input, float angle, float speedScale)
        {
            _commandedRadians = angle;
            _setMoveAngleRadians(input, angle);
            _setMoving(input, speedScale > 0.0f);
            _setMoveSpeed(input, speedScale > 0.0f ? speedScale : 0.0f);
            DodgeAdapter.NoteWrittenScale(speedScale);
        }

        /// <summary>
        /// Section 5.4's `stand`, as a write: the input is cleared and the heading is left alone.
        ///
        /// THE HEADING IS DELIBERATELY NOT TOUCHED. The client's `MoveAngle` is re-polled from the
        /// player's own input every frame, so writing anything into it here would be a value that
        /// outlives this frame on a frame where the client is not reading movement at all.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void StopInput(object input)
        {
            _setMoving(input, false);
            _setMoveSpeed(input, 0f);
            DodgeAdapter.NoteWrittenScale(1.0f);
        }

        /// <summary>
        /// The one thing that has to happen before the patch: the `Angle` type initializer, and
        /// a write-read round trip through the emitted accessors with the box as the receiver.
        ///
        /// **WHAT THIS DOES NOT PROVE, AND THE FIRST LIVE SWEEP IS THE RECEIPT.** This round trip
        /// exercises the *box-shaped* accessor pair -- `FieldAccessor.FloatSetter` on
        /// `Angle.Radians` and `FieldAccessor.Float` on the same field, both casting to `Angle`.
        /// The instruction the actuator actually issues is the **nested** one,
        /// `ldflda GameInput.MoveAngle; stfld Angle.Radians`, whose receiver is a `GameInput` and
        /// not a box. For a while this method's log line said the round trip *was* the actuator's
        /// own instruction, and that sentence is what made a run that wrote 0.0 rad and logged
        /// `read-back 4.7124` look like a client that ignored the hook. It was not; the hook was
        /// writing into its own box. **The nested write cannot be proved here** -- its receiver is
        /// `GameInput`, which is abstract, and the runtime refuses to build one:
        ///
        ///     Activator.CreateInstance(GameInput)            -> MemberAccessException
        ///     RuntimeHelpers.GetUninitializedObject(...)     -> MemberAccessException  (measured)
        ///
        /// -- so it is proved where it can be, on a real input object, by
        /// <see cref="ProveInputWrite"/> at the top of the first frame that has one.
        ///
        /// IT USED TO BUILD A THROWAWAY `GameInput` TO EXERCISE THOSE ACCESSORS, AND THAT IS WHAT
        /// SILENCED EVERY EARLY STEERING RUN. `GameInput` is `public abstract class GameInput :
        /// Node` (`GameInput.cs:8`), so the receiver could not be constructed, and the warm-up
        /// threw `MemberAccessException: Cannot create an abstract class` -- which disarmed the
        /// pilot before it ever steered. The character did not move in the 02:59:48 sweep or the
        /// 03:04:04 hold for that reason and no other.
        ///
        /// The lesson is not "find a concrete subclass". It is that **a first-use check must not
        /// need an object the hook cannot legitimately build**, and this version needs exactly one
        /// object: the `Angle` box the pilot already owns.
        ///
        /// WHAT WAS TRIED AND REMOVED, AND WHAT WAS ACTUALLY WRONG. An explicit
        /// `RuntimeHelpers.PrepareMethod` pass over every emitted accessor's `Method` was removed
        /// because it was blamed for the startup access violation the 03:17-03:19 runs left
        /// (`0xC0000005 at System.Private.CoreLib.dll, read of 00007FFF3E800010`). **The removal
        /// did not stop the crash, and the blame was misplaced.** The round trip below read the
        /// box back through `_getMoveAngleRadians`, whose IL casts its receiver to `GameInput`, and
        /// `castclass` on a boxed struct is an access violation rather than a catchable
        /// `InvalidCastException` -- the process died on that line on *every* run, steering asked
        /// for or not, which is why the game "never opened". The receipt and the corrected
        /// accessor are on `_getBoxedAngleRadians`. The `PrepareMethod` pass stays removed: it was
        /// a pre-compile step nothing needed, but it was not the fault.
        ///
        /// The static-method preparation in `PreparePilotPath` is a different thing and stays:
        /// those are ordinary methods with real handles, and they have been prepared on every run
        /// since the first build.
        /// </summary>
        internal static void Warm()
        {
            try
            {
                _boxedAngle = _boxedAngle ?? Activator.CreateInstance(_angleType);

                // The round trip, through the emitted accessors, with the box as the receiver.
                // The getter is the BOX-SHAPED one -- `_getBoxedAngleRadians`, whose IL casts to
                // `Angle` -- and not `_getMoveAngleRadians`, which casts to `GameInput` and faults
                // the process when it is handed a boxed struct. See `_getBoxedAngleRadians`.
                _setBoxedAngleRadians(_boxedAngle, 0.25f);
                float readBack = _getBoxedAngleRadians(_boxedAngle);

                HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                    "steering pilot warmed before the patch: the Angle type is initialised and the "
                    + "emitted box accessors round trip {0:0.####}; the NESTED input write is proved "
                    + "separately, on the first frame with a live input", readBack));

                if (readBack != 0.25f)
                {
                    _enabled = false;
                    _unresolvedReason = "the write-read round trip gave " + readBack.ToString("0.####",
                        CultureInfo.InvariantCulture) + ", not 0.25";
                    HookEntry.AppendLog("ERROR", "the steering pilot is DISARMED and will not steer: "
                                                 + _unresolvedReason);
                }
                HookEntry.FlushLog();
            }
            catch (Exception ex)
            {
                // Not fatal to the run: the pilot reports itself unusable and the replacement,
                // if patched, does nothing but call through.
                _enabled = false;
                _unresolvedReason = "warm-up failed: " + ex.GetType().Name + ": " + ex.Message;
                HookEntry.AppendLog("ERROR", "the steering pilot FAILED its warm-up and is "
                                             + "disarmed, so no steering will be attempted: "
                                             + _unresolvedReason);
                HookEntry.FlushLog();
            }
        }

        /// <summary>
        /// The angle to write this frame, in the client's own input frame.
        ///
        /// `World.cs:12692` computes `MoveAngle.AddRadians(-WorldRotation + aimOffset)`, so
        /// an input of `worldHeading + WorldRotation` produces a world direction of
        /// `worldHeading` when the aim offset is zero.
        ///
        /// IT APPLIES THE CORRECTION IN **EVERY** MODE, INCLUDING `sweep`, AND THE FIRST VERSION
        /// DELIBERATELY DID NOT. Sweeping raw input angles (`sweep` wrote `target` and nothing else)
        /// was meant to *measure* the transform by writing a known input and reading the world
        /// heading back -- sound reasoning, and it holds only with a still camera. The run of
        /// `20261014-192048-p15744` rotated the camera through every phase, and the sweep's own
        /// numbers say what that does: `mean cos(observed - last commanded)` came out 0.829,
        /// **-0.493, -0.619**, 0.672, 0.694 -- a measurement taken against a moving reference, in
        /// which the reference's motion is indistinguishable from a wrong transform.
        ///
        /// The correction being applied everywhere does not weaken the test; it makes it a NULL
        /// test, which is a stronger one. The commanded world heading is now `target` in every
        /// mode, so **the observed heading must equal the target whatever the camera does**, and the
        /// residual is the transform's error rather than the camera's motion. To keep that legible
        /// the phase summary now reports the world rotation it mixed in (`_phaseSumRotCos/Sin`), so
        /// a reader can see the correction was actually exercised rather than assume it.
        /// </summary>
        private static float PhaseAngle(float worldRotation)
        {
            if (_phase >= _phaseTargets.Length)
            {
                return _commandedRadians;
            }
            float target = _phaseTargets[_phase] * ((float)Math.PI / 180f);
            return target + worldRotation;
        }

        /// <summary>Move to the next phase when the current one has run its frames.</summary>
        private static void AdvancePhase()
        {
            if (_phase >= _phaseTargets.Length)
            {
                return;
            }
            if (_phaseStartFrame == 0)
            {
                _phaseStartFrame = _frame;
                HookEntry.AppendLog("INFO", "steering phase " + (_phase + 1) + "/" + _phaseTargets.Length
                                            + " begins: " + _phaseNames[_phase]);
                HookEntry.FlushLog();
            }
            if (_phaseFrames > 0 && (_frame - _phaseStartFrame) >= _phaseFrames)
            {
                EmitPhaseSummary(_phase);
                _phase++;
                _phaseStartFrame = _frame;
                ResetPhaseAccumulators();
                if (_phase >= _phaseTargets.Length)
                {
                    _finished = true;
                    ReleaseInput();
                    EmitRunSummary();
                    HookEntry.AppendLog("INFO", "steering plan complete after " + _frame
                                                + " frame(s); the input was released and the path "
                                                + "continues to be called, now only calling through.");
                    HookEntry.FlushLog();
                }
                else
                {
                    HookEntry.AppendLog("INFO", "steering phase " + (_phase + 1) + "/"
                                                + _phaseTargets.Length + " begins: " + _phaseNames[_phase]);
                    HookEntry.FlushLog();
                }
            }
        }

        /// <summary>
        /// Stop steering, and put the input back the way a player who is not pressing
        /// anything would have it.
        ///
        /// THE RELEASE EXISTS BECAUSE THE ALTERNATIVE IS A `Moving = true` THAT NEVER
        /// STOPS. The pilot is the last writer before the integrator runs, so a dropped
        /// input would leave the client integrating a heading forever -- the player would
        /// walk until something else cleared the flag. Releasing is not politeness; it is
        /// the difference between a bounded experiment and a run that has to be killed.
        /// </summary>
        private static void ReleaseInput()
        {
            try
            {
                object world = _getWorld();
                if (world == null)
                {
                    return;
                }
                object input = _getInput(_getGameScene(world));
                if (input == null)
                {
                    return;
                }
                _setMoving(input, false);
                _setMoveSpeed(input, 0f);
            }
            catch
            {
                // Nothing to do about it here, and nothing should be printed per frame.
            }
        }

        // ===================================================================================
        // Measurement
        // ===================================================================================

        private static void Accumulate(float dx, float dy)
        {
            double length = Math.Sqrt((double)dx * dx + (double)dy * dy);
            if (length < MovementFloor)
            {
                return;
            }
            _phaseMoved++;
            _totalMoved++;
            _phaseSumAbs += length;

            // The observed heading and the alignment with what was commanded.
            //
            // WHICH FRAME'S ROTATION BELONGS TO WHICH FRAME'S DISPLACEMENT IS THE WHOLE of this
            // measurement, and getting it wrong is silent. The displacement accumulated here was
            // produced by the input written at call N-1, which was executed by the original
            // integrator of call N-1 -- one call ago -- using the camera rotation that was live at
            // call N-1. So the rotation to record is `_prevRotation`, not the one just read, and the
            // commanded angle to compare against is `_prevCommandedRadians`, not this call's.
            // `EndCall` below rotates all three one step forward.
            double observed = Math.Atan2(dy, dx);
            double worldHeading = _prevCommandedRadians - _prevRotation;
            _phaseSumSin += Math.Sin(observed);
            _phaseSumCos += Math.Cos(observed);
            _phaseSumCosine += Math.Cos(observed - worldHeading);
            _phaseSumRotSin += Math.Sin(_prevRotation);
            _phaseSumRotCos += Math.Cos(_prevRotation);
        }

        /// <summary>
        /// Ages the three per-call values, at the END of the call, so that the accumulator above --
        /// which runs at the START of the next call -- sees the input and rotation that produced the
        /// displacement it is about to measure.
        /// </summary>
        private static void EndCall(float rotation, float commanded)
        {
            _prevRotation = _lastRotation;
            _lastRotation = rotation;
            _prevCommandedRadians = _commandedRadians;
            _commandedRadians = commanded;
        }

        private static void ResetPhaseAccumulators()
        {
            _phaseMoved = 0;
            _phaseSumCosine = 0;
            _phaseSumAbs = 0;
            _phaseSumSin = 0;
            _phaseSumCos = 0;
            _phaseSumRotSin = 0;
            _phaseSumRotCos = 0;
        }

        private static void EmitPhaseSummary(int phase)
        {
            if (phase < 0 || phase >= _phaseTargets.Length)
            {
                return;
            }
            double observed = _phaseMoved > 0 ? Math.Atan2(_phaseSumSin, _phaseSumCos) : double.NaN;
            double meanCosine = _phaseMoved > 0 ? _phaseSumCosine / _phaseMoved : double.NaN;
            double meanAbs = _phaseMoved > 0 ? _phaseSumAbs / _phaseMoved : double.NaN;
            // The circular mean of the camera rotation this phase mixed in, in degrees. Printed so
            // that "the correction was exercised" is a number in the log rather than an assumption
            // about what the operator did with the mouse.
            double meanRotation = _phaseMoved > 0
                ? Math.Atan2(_phaseSumRotSin, _phaseSumRotCos) * 180.0 / Math.PI
                : double.NaN;
            HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                "steering phase {0} ({1}): target {2:0.#}deg, moved on {3} frame(s), "
                + "observed heading {4:0.0}deg, mean |delta| {5:0.0000} world units, "
                + "mean cos(observed - commanded world heading) {6:0.000}, "
                + "mean WorldRotation {7:0.0}deg",
                phase + 1, _phaseNames[phase], _phaseTargets[phase], _phaseMoved,
                observed * 180.0 / Math.PI, meanAbs, meanCosine, meanRotation));
            HookEntry.FlushLog();
        }

        private static void EmitRunSummary()
        {
            HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                "STEERING SUMMARY | frames {0}, frames the player moved {1}, "
                + "skipped: no-player {2}, dead-or-safe {3} | mode '{4}'",
                _frame, _totalMoved, _skippedNoPlayer, _skippedNotAlive, _mode));
            HookEntry.FlushLog();
        }

        private static void LogFrame(object input, float rotation, float x, float y,
                                     float dx, float dy, float commanded)
        {
            if ((_loggedFrames++ % LogEveryFrames) != 0)
            {
                return;
            }
            float readBack = _getMoveAngleRadians(input);
            HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                "steer frame {0} phase {1} cmd {2:0.0}deg wrote {3:0.0000}rad read-back {4:0.0000}rad "
                + "rot {5:0.0}deg pos ({6:0.000},{7:0.000}) d ({8:0.0000},{9:0.0000}) |d| {10:0.0000}",
                _frame, _phase + 1, commanded * 180.0 / Math.PI, commanded, readBack,
                rotation * 180.0 / Math.PI, x, y, dx, dy,
                Math.Sqrt((double)dx * dx + (double)dy * dy)));
            HookEntry.FlushLog();
        }

        // ===================================================================================
        // The managed replacement on the movement integrator
        // ===================================================================================
        //
        // THIS METHOD IS WHAT MINHOOK'S `jmp` LANDS IN, and that is not an implementation
        // detail: it is the reason the actuator is safe.  `World.hehe_EB2C_E5A5_EE82_E9C5_
        // EF68(float, float)` is an ordinary instance method, so on x64 the receiver is in
        // RCX and the two floats are in XMM1 and XMM2; a static method taking those three
        // explicitly has the same ABI, and the game's own `call` becomes a
        // managed-to-managed call with no native frame anywhere in the chain
        // (MANAGED-ENTRY-HANDOFF.md section 3, and PHASE2-SCOPE.md section 4.4 for the
        // measurement that settled it).
        //
        // THE ORIGINAL IS CALLED ON EVERY PATH.  A replacement that steered and returned
        // would stop the player's movement, collision, escape handling and `GmMove`
        // emission in one line -- the most destructive thing this file could do -- so the
        // call-through happens even when the steering path threw.

        /// <summary>
        /// The replacement: steer, then run the game's own movement tick.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static void MovementIntegratorReplacement(IntPtr self, float logicDt, float frameDt)
        {
            // THE ATTACK INPUT FIRST, AND IT IS INDEPENDENT OF STEERING. This replacement is
            // patched for `--hold-fire` even when `DRELAY_MOVE_STEER` is unset, in which case
            // `BeforeOriginal` below returns immediately and only this call acts. On a focused
            // frame `FireControl` writes nothing, so the client's own input poll remains the only
            // writer and a steering run's behaviour is unchanged.
            try
            {
                FireControl.BeforeOriginal();
            }
            catch (Exception ex)
            {
                if (System.Threading.Interlocked.Exchange(ref _fireFailureLogged, 1) == 0)
                {
                    HookEntry.AppendLog("ERROR", "the fire control threw before the movement "
                                                 + "replacement ran; the movement tick still runs: "
                                                 + ex.GetType().Name + ": " + ex.Message);
                    HookEntry.FlushLog();
                }
            }

            try
            {
                BeforeOriginal();
            }
            catch (Exception ex)
            {
                // Swallowed for the reason the frame replacement's catch gives: an
                // exception escaping into the game's movement tick is worse than a missed
                // experiment. `BeforeOriginal` already logs and counts its own failures, so
                // this only catches something in the call itself.
                if (System.Threading.Interlocked.Exchange(ref _failureLogged, 1) == 0)
                {
                    HookEntry.AppendLog("ERROR", "the movement replacement threw before calling "
                                                 + "through; the game's movement tick still runs: "
                                                 + ex.GetType().Name + ": " + ex.Message);
                    HookEntry.FlushLog();
                }
            }

            CallOriginal(self, logicDt, frameDt);

            // THE RECEIPT, AFTER THE CLIENT HAS ACTED. `Player.Attacking` is recomputed from
            // `GameInput.Shooting` inside the call above (`World.cs:12805`), so a true value here
            // is the client accepting the held input rather than the hook merely asserting it.
            // The steering pilot's own measurement runs before the call for the opposite reason;
            // the two do not share state.
            try
            {
                FireControl.AfterOriginal();
            }
            catch (Exception ex)
            {
                if (System.Threading.Interlocked.Exchange(ref _fireFailureLogged, 2) != 2)
                {
                    HookEntry.AppendLog("ERROR", "the fire control's post-call read threw; the "
                                                 + "movement tick has already run: "
                                                 + ex.GetType().Name + ": " + ex.Message);
                    HookEntry.FlushLog();
                }
            }
        }

        /// <summary>
        /// Continue into the real method through MinHook's trampoline, as a MANAGED
        /// function pointer -- `delegate* managed`, never `delegate* unmanaged`, because
        /// the unmanaged form is a managed-to-native transition and puts a preemptive
        /// thread state under the original body (PHASE2-SCOPE.md section 4.4).
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void CallOriginal(IntPtr self, float logicDt, float frameDt)
        {
            long trampoline = Marshal.ReadInt64(HookEntry.SharedBlockPointer,
                                                GeneratedLayout.Off_managedMovementTrampoline);
            if (trampoline == 0)
            {
                // Must not happen: the native side publishes the trampoline before it
                // enables the hook, because the first call arrives immediately. Returning
                // would freeze the player in place, so this is loud.
                if (System.Threading.Interlocked.Exchange(ref _failureLogged, 2) != 2)
                {
                    HookEntry.AppendLog("ERROR", "the movement replacement ran with no trampoline "
                                                 + "published; the game's movement tick cannot run "
                                                 + "and the player will not move");
                    HookEntry.FlushLog();
                }
                return;
            }

            unsafe
            {
                ((delegate* managed<IntPtr, float, float, void>)(IntPtr)trampoline)(self, logicDt, frameDt);
            }
        }

        /// <summary>
        /// Prepare and publish the replacement, and warm everything it calls -- the same
        /// discipline as the frame tick's and the collision hook's, for the same reason: a
        /// method compiled on its first call is compiled from inside a patched game
        /// method, which is a JIT in the middle of the frame.
        ///
        /// CALLED ON EVERY RUN, WHETHER OR NOT THE OPERATOR ASKED FOR STEERING.  Publishing
        /// the address costs one JIT of a method that will never be entered, and it means
        /// the plumbing -- the shared slot, the native dispatch by target name, the
        /// trampoline handshake -- is exercised by every run rather than only by the runs
        /// where a mistake would move the player.  What the switch decides is whether
        /// MinHook's `jmp` is aimed at it at all; the native side reads that.
        /// </summary>
        public static void Publish()
        {
            MethodInfo method = typeof(SteeringPilot).GetMethod(
                nameof(MovementIntegratorReplacement), BindingFlags.Public | BindingFlags.Static);
            if (method == null)
            {
                HookEntry.AppendLog("ERROR", "the movement replacement was not found by name; "
                                             + "nothing published and the target will not be patched");
                HookEntry.FlushLog();
                return;
            }

            MethodInfo callOriginal = typeof(SteeringPilot).GetMethod(
                "CallOriginal", BindingFlags.NonPublic | BindingFlags.Static);
            if (callOriginal != null)
            {
                RuntimeHelpers.PrepareMethod(callOriginal.MethodHandle);
            }
            RuntimeHelpers.PrepareMethod(method.MethodHandle);
            PreparePilotPath();

            IntPtr entry = method.MethodHandle.GetFunctionPointer();
            Marshal.WriteInt64(HookEntry.SharedBlockPointer,
                               GeneratedLayout.Off_managedMovementReplacement, entry.ToInt64());
            HookEntry.AppendLog("INFO", "managed movement replacement published at 0x"
                                        + entry.ToInt64().ToString("X")
                                        + "; the native side jumps straight into it only when "
                                        + "--move-steer asked for it");
            HookEntry.FlushLog();
        }

        /// <summary>
        /// Prepare the pilot's own static methods before the patch goes live, so the frame path is
        /// not compiled from inside a patched frame.
        ///
        /// THESE ARE ORDINARY METHODS, WHICH IS WHY THIS ONE IS SAFE. The warm-up's removed pass
        /// called `PrepareMethod` on the emitted accessors' `Method` -- a `DynamicMethod`, whose
        /// handle the runtime is not obliged to accept -- and that is what died at startup. Every
        /// name in the list below resolves to a normally declared static method with a real
        /// `RuntimeMethodHandle`, and this has run on every launch since the first build of the
        /// pilot.
        ///
        /// `PrepareMethod` covers the method named and nothing it calls, so the callees on the
        /// frame path are named explicitly. The accessor delegates are not in the list because
        /// `FieldAccessor` compiles each of them at resolve, where `CreateDelegate` is called.
        ///
        /// **IT MATCHES BY NAME ACROSS ALL OVERLOADS, AND THAT IS A FIX RATHER THAN A STYLE.**
        /// This used to call `GetMethod(name, flags)` once per name. `Type.GetMethod` throws
        /// `AmbiguousMatchException` when a name has more than one overload, and the moment
        /// Deliverable 3.3 added `WriteInput(object, float, float)` beside the original
        /// `WriteInput(object, float)`, this method threw -- on the frame-path warm-up, from inside
        /// `Publish`, which took the whole `Publish` call with it:
        ///
        ///     publishing the movement replacement threw; the movement target will not be patched
        ///     ... System.Reflection.AmbiguousMatchException: Ambiguous match found for
        ///     'Drelay.Bootstrap.SteeringPilot Void WriteInput(System.Object, Single)'.
        ///
        /// So an overload silently cost the project its actuator -- every steering run, not just the
        /// dodge's -- and nothing about the build could see it, because it is a runtime lookup. The
        /// synthetic probe (`tools\Probe-DodgeDryRun.ps1`) is what caught it. Iterating the methods
        /// and matching the name cannot be ambiguous, so no future overload can repeat it.
        /// </summary>
        private static void PreparePilotPath()
        {
            string[] names =
            {
                "BeforeOriginal", "WriteInput", "StopInput", "PhaseAngle", "AdvancePhase",
                "ReleaseInput", "Accumulate", "EndCall", "EmitPhaseSummary", "EmitRunSummary",
                "LogFrame", "ParsePlan", "BuildStatus", "Missing", "Resolve", "Warm",
            };
            MethodInfo[] methods = typeof(SteeringPilot).GetMethods(
                BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static);
            for (int i = 0; i < methods.Length; i++)
            {
                bool wanted = false;
                for (int n = 0; n < names.Length; n++)
                {
                    if (names[n] == methods[i].Name)
                    {
                        wanted = true;
                        break;
                    }
                }
                if (!wanted)
                {
                    continue;
                }
                try
                {
                    RuntimeHelpers.PrepareMethod(methods[i].MethodHandle);
                }
                catch
                {
                    // A callee that is generic or otherwise unprepared is skipped; the rest of
                    // the path is still warmed, and the failure is not silent because the publish
                    // log follows.
                }
            }
        }
    }
}
