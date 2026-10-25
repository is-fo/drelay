// FireControl.cs -- keep the client's own attack input held while the game is not focused.
//
// =====================================================================================
// THE DEFECT THIS EXISTS FOR
// =====================================================================================
//
// The client's Auto-Fire input option is enough to shoot only while its window is focused.
// `DesktopInput.Update` opens with
//
//     if (!base.Scene.WindowFocused) {
//         F418 = false; Shooting = false; AutoShooting = false; Moving = false;
//         ...; return;
//     }                                                   // DesktopInput.cs:313-321
//
// so the moment the window loses focus the client itself clears `GameInput.Shooting` on every
// frame and never reaches the auto-fire latch that would have set it (`:798`).  The world keeps
// updating -- `DarzaWindow.Update` calls `CurrentScene.UpdateScene` unconditionally
// (`DarzaWindow.cs:1839-1843`), and that is why the dodge/farmer can still walk an unfocused
// character -- but `World`'s movement integrator reads `GameInput.Shooting` at `World.cs:12805`
// and finds false, so the character stops attacking.  The operator's report is exactly that:
// auto-fire on, the character follows and dodges, and it stops shooting as soon as the game is
// not the foreground window.
//
// =====================================================================================
// WHY THE FIX IS AN ACTUATOR AND NOT A FOCUS TRICK
// =====================================================================================
//
// The client has a real way to pretend it is focused: `Scene.PreUpdate` treats the window as
// input-active when `DarzaWindow.ForceInputActiveUntilMs` is in the future
// (`Scene.cs:673-703`), a field the client's own focus-request path sets to `now + 167 ms`.  A
// hook could set it to a huge value once and the whole input pipeline would keep running.
//
// That is the wrong instrument.  It does not restore one input; it restores **all** of them --
// mouse buttons, mouse position, the keyboard, every menu and ability binding -- and it
// suppresses the client's own `ResetInputState` on focus loss (`Scene.cs:685-695`).  The game
// would then be reading input from a window it does not own, for the sake of one boolean.
//
// So the hook writes the one field the integrator actually asks:
//
//     GameScene.GameInput.Shooting = true          // GameInput.Shooting, a public bool
//
// **and only on frames the client itself says the window is unfocused** (`Scene.WindowFocused`,
// the same property `DesktopInput.Update` tests).  While the window is focused this module writes
// nothing at all, so the client's own input poll -- auto-fire latch, mouse button, touch -- is
// exactly as it was.  That property is resolved by name and read through an emitted getter
// (`FieldAccessor.BoolProperty`), not by reflection on the frame.
//
// =====================================================================================
// WHERE IT RUNS, AND WHY THAT PLACE
// =====================================================================================
//
// `World.hehe_EB2C_E5A5_EE82_E9C5_EF68(float, float)` is the movement integrator, and the
// bootstrap already installs a managed replacement on its entry for Phase 3's steering
// (`SteeringPilot.MovementIntegratorReplacement`).  This module is called from that replacement,
// before the original runs, for the reason the steering write lives there too:
//
//   * `DesktopInput.Update` has already cleared `Shooting` by the time the integrator runs, so a
//     write after it is the value `World.cs:12805` reads;
//   * the original then does the client's own work -- `Player.Attacking`, `Player.Shoot`, the
//     aimbot angle, the weapon gates, the cooldown, the outbound shot -- so the hook only holds
//     the input, it never invents a shot;
//   * the call is on the game's own thread, from a managed-to-managed call, so no transition or
//     allocation is introduced (MANAGED-ENTRY-HANDOFF.md section 3).
//
// The replacement is patched when `DRELAY_HOOK_FIRE_REPLACEMENT=1` (the launcher's `--hold-fire`,
// or `--autofarm`, which implies it) as well as for the steering switch; the native side's
// `movementIntegrator` branch owns that decision.  The behaviour itself is armed by
// `DRELAY_HOLD_FIRE=1`, the value the launcher writes beside the flag.
//
// =====================================================================================
// WHAT IT DELIBERATELY DOES NOT DO
// =====================================================================================
//
//   * it does not write `Player.Attacking` or call `Player.Shoot`.  `Shooting` is the client's own
//     input and everything downstream of it is the client's own path;
//   * it does not fire in a safe world, while the player is dead, in spirit mode, or during the
//     first frames of a world.  Those are the same gates the steering pilot reads, and a write
//     through any of them is at best ignored and at worst a frame the client is about to clear;
//   * it does not touch the game's Auto-Fire setting.  The option remains the operator's, and
//     while the window is focused this module is a no-op -- so turning the setting off still stops
//     the character shooting, which is the property that makes the setting meaningful;

using System;
using System.Globalization;
using System.Reflection;
using System.Runtime.CompilerServices;

namespace Drelay.Bootstrap
{
    /// <summary>
    /// Holds the client's `GameInput.Shooting` true on frames it would otherwise clear because the
    /// window is not focused. See the file header for the defect and for why this is an actuator
    /// rather than a focus spoof.
    /// </summary>
    public static class FireControl
    {
        private const string EnvHoldFire = "DRELAY_HOLD_FIRE";

        /// <summary>
        /// Frames of live world before the first write, matching the steering pilot's grace. A
        /// world transition leaves the previous world's input object in place for a frame or two;
        /// firing into a frame the client is already replacing is not evidence of anything.
        /// </summary>
        private const int StartupGraceFrames = 30;

        /// <summary>
        /// One line per 600 held frames -- about ten seconds at 60 Hz. The line is evidence, not a
        /// trace: the first write and then a counter that proves the write kept happening, which
        /// is what distinguishes "the module ran" from "it was patched and never entered".
        /// </summary>
        private const long LogEveryHeldFrames = 600;

        // ---------------------------------------------------------------------------
        // Resolved game state. All of it is looked up once, at the resolve callback.
        // ---------------------------------------------------------------------------

        private static bool _resolved;
        private static bool _enabled;
        private static string _unresolvedReason = "not attempted";
        private static string _statusLine = "not attempted";

        private static FieldInfo _worldSharedField;
        private static FieldInfo _worldGameSceneField;
        private static FieldInfo _worldPlayerField;
        private static FieldInfo _worldPlayerDeadField;
        private static FieldInfo _worldSafeWorldField;
        private static FieldInfo _gameSceneInputField;
        private static FieldInfo _inputShootingField;
        private static FieldInfo _playerSpiritModeField;
        private static FieldInfo _playerHealthField;
        private static FieldInfo _playerAttackingField;
        private static PropertyInfo _sceneWindowFocusedProperty;

        private static Func<object> _getWorld;
        private static Func<object, object> _getGameScene;
        private static Func<object, object> _getInput;
        private static Func<object, object> _getPlayer;
        private static Func<object, bool> _getPlayerDead;
        private static Func<object, bool> _getSafeWorld;
        private static Func<object, bool> _getSpiritMode;
        private static Func<object, double> _getHealth;
        private static Func<object, bool> _getAttacking;
        private static Func<object, bool> _getWindowFocused;
        private static Action<object, bool> _setShooting;

        // ---------------------------------------------------------------------------
        // Counters. The frame path increments these and nothing else allocates.
        // ---------------------------------------------------------------------------

        private static long _frames;
        private static long _held;
        private static long _attackingAfterCall;
        private static long _skippedFocused;
        private static long _skippedInactive;
        private static long _skippedNoInput;
        private static int _startupGrace;
        private static bool _heldThisFrame;
        private static int _failureLogged;

        /// <summary>Whether every field this module touches resolved.</summary>
        public static bool Resolved => _resolved;

        /// <summary>Whether `DRELAY_HOLD_FIRE=1` asked for the behaviour.</summary>
        public static bool Enabled => _enabled;

        /// <summary>Why not, when it did not resolve.</summary>
        public static string UnresolvedReason => _unresolvedReason;

        /// <summary>A sentence for the startup log: what was resolved, and what will happen.</summary>
        public static string Status()
        {
            return _statusLine;
        }

        // ===================================================================================
        // Resolution
        // ===================================================================================

        /// <summary>
        /// Find every field and accessor the module touches, and read the switch.
        ///
        /// Returns false with a reason rather than throwing: the fire module shares the
        /// integrator replacement with the steering pilot, and a build whose `WindowFocused`
        /// moved must cost this module and not the movement tick.  The frame read, the dodge and
        /// the steering write all survive its failure.
        /// </summary>
        public static bool Resolve(Assembly game)
        {
            try
            {
                _enabled = Environment.GetEnvironmentVariable(EnvHoldFire) == "1";

                Type worldType = game.GetType(ManagedArmingProbe.WorldTypeName);
                if (worldType == null)
                {
                    _unresolvedReason = "type " + ManagedArmingProbe.WorldTypeName + " not found";
                    _statusLine = "the fire control is NOT available: " + _unresolvedReason;
                    return false;
                }

                const BindingFlags Any =
                    BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;

                _worldSharedField = worldType.GetField("Shared", Any);
                _worldGameSceneField = worldType.GetField("GameScene", Any);
                _worldPlayerField = worldType.GetField("Player", Any);
                _worldPlayerDeadField = worldType.GetField("PlayerDead", Any);
                _worldSafeWorldField = worldType.GetField("SafeWorld", Any);

                Type gameSceneType = _worldGameSceneField?.FieldType;
                _gameSceneInputField = gameSceneType?.GetField("GameInput", Any);
                // `WindowFocused` IS INHERITED FROM `Scene`, and `GetProperty` walks the base
                // chain for a public instance property. It is the same predicate the client's
                // `DesktopInput.Update` tests (`DesktopInput.cs:313`), which is the whole point:
                // this module compensates for that early return and for nothing else.
                _sceneWindowFocusedProperty = gameSceneType?.GetProperty("WindowFocused", Any);

                Type inputType = _gameSceneInputField?.FieldType;
                _inputShootingField = inputType?.GetField("Shooting", Any);

                Type playerType = game.GetType(ManagedArmingProbe.PlayerTypeName);
                _playerSpiritModeField = playerType?.GetField("SpiritMode", Any);
                _playerHealthField = playerType?.GetField("Health", Any);
                _playerAttackingField = playerType?.GetField("Attacking", Any);

                string missing = Missing();
                if (missing != null)
                {
                    _unresolvedReason = "field(s) or accessor(s) not found: " + missing;
                    _statusLine = "the fire control is NOT available: " + _unresolvedReason
                                  + " -- the frame read and the movement tick are unaffected";
                    return false;
                }

                // The delegates, not `FieldInfo.GetValue`: every read on this path is on the
                // game's own frame thread, and a boxing read per frame is the cost
                // `FieldAccessor` exists to remove (PHASE2-SCOPE.md section 4.11).
                _getWorld = FieldAccessor.Static(_worldSharedField);
                _getGameScene = FieldAccessor.Reference(_worldGameSceneField);
                _getInput = FieldAccessor.Reference(_gameSceneInputField);
                _getPlayer = FieldAccessor.Reference(_worldPlayerField);
                _getPlayerDead = FieldAccessor.Bool(_worldPlayerDeadField);
                _getSafeWorld = FieldAccessor.Bool(_worldSafeWorldField);
                _getSpiritMode = FieldAccessor.Bool(_playerSpiritModeField);
                _getHealth = FieldAccessor.Double(_playerHealthField);
                _getAttacking = FieldAccessor.Bool(_playerAttackingField);
                _getWindowFocused = FieldAccessor.BoolProperty(_sceneWindowFocusedProperty);
                _setShooting = FieldAccessor.BoolSetter(_inputShootingField);

                _resolved = true;
                _unresolvedReason = null;
                _statusLine = BuildStatus();
                return true;
            }
            catch (Exception ex)
            {
                _unresolvedReason = ex.GetType().Name + ": " + ex.Message;
                _statusLine = "the fire control is NOT available: " + _unresolvedReason
                              + " -- the frame read and the movement tick are unaffected";
                return false;
            }
        }

        private static string Missing()
        {
            string[] names =
            {
                "World.Shared", "World.GameScene", "World.Player", "World.PlayerDead",
                "World.SafeWorld", "GameScene.GameInput", "GameInput.Shooting",
                "GameScene.WindowFocused", "Player.SpiritMode", "Player.Health",
                "Player.Attacking",
            };
            MemberInfo[] members =
            {
                _worldSharedField, _worldGameSceneField, _worldPlayerField, _worldPlayerDeadField,
                _worldSafeWorldField, _gameSceneInputField, _inputShootingField,
                _sceneWindowFocusedProperty, _playerSpiritModeField, _playerHealthField,
                _playerAttackingField,
            };
            var missing = new System.Collections.Generic.List<string>();
            for (int i = 0; i < members.Length; i++)
            {
                if (members[i] == null)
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
                return "the fire control resolved all 11 accessor(s) and is IDLE "
                       + "(DRELAY_HOLD_FIRE unset); it writes no input";
            }
            return "the fire control is ARMED: on a frame the client reports as unfocused, "
                   + "GameInput.Shooting is held true before the movement integrator runs, and "
                   + "the client's own Player.Attacking / Player.Shoot path does the rest";
        }

        /// <summary>Prints the plan to the log, once, at resolve time.</summary>
        public static void LogPlan()
        {
            HookEntry.AppendLog("INFO", Status());
            HookEntry.FlushLog();
        }

        // ===================================================================================
        // The frame path
        // ===================================================================================

        /// <summary>
        /// Called at the top of the movement integrator's replacement, before the original runs.
        /// On a focused frame this returns immediately and writes nothing.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static void BeforeOriginal()
        {
            _heldThisFrame = false;
            if (!_resolved || !_enabled)
            {
                return;
            }

            try
            {
                object world = _getWorld();
                if (world == null)
                {
                    _skippedInactive++;
                    return;
                }

                object scene = _getGameScene(world);
                if (scene == null)
                {
                    _skippedInactive++;
                    return;
                }

                // THE ONE CONDITION THIS MODULE EXISTS FOR. `DesktopInput.Update` cleared
                // `Shooting` before this call because the window is not focused; while it *is*
                // focused the client's own poll owns the field and this module must not touch it.
                if (_getWindowFocused(scene))
                {
                    _skippedFocused++;
                    return;
                }

                // The client's own gates, for the reason the steering pilot reads them: the
                // integrator clears everything itself when the player is dead or transferring
                // (`World.cs:12673-12682`), and a safe world has nothing to shoot.
                if (_getPlayerDead(world) || _getSafeWorld(world))
                {
                    _skippedInactive++;
                    return;
                }

                object player = _getPlayer(world);
                if (player == null || _getSpiritMode(player) || _getHealth(player) <= 0.0)
                {
                    _skippedInactive++;
                    return;
                }

                if (_startupGrace < StartupGraceFrames)
                {
                    _startupGrace++;
                    return;
                }

                object input = _getInput(scene);
                if (input == null)
                {
                    _skippedNoInput++;
                    return;
                }

                _frames++;
                _setShooting(input, true);
                _heldThisFrame = true;
                _held++;

                if (_held == 1 || (_held % LogEveryHeldFrames) == 0)
                {
                    LogHeld();
                }
            }
            catch (Exception ex)
            {
                if (System.Threading.Interlocked.Exchange(ref _failureLogged, 1) == 0)
                {
                    HookEntry.AppendLog("ERROR", "the fire control threw; the game is unaffected "
                                                 + "and the movement tick continues untouched: "
                                                 + ex.GetType().Name + ": " + ex.Message);
                    HookEntry.FlushLog();
                }
            }
        }

        /// <summary>
        /// Called after the original integrator has run, for the one measurement that shows the
        /// client acted on the held input: `Player.Attacking` is recomputed from
        /// `GameInput.Shooting` at `World.cs:12805`, so it is true when -- and only when -- the
        /// client accepted the write. The counter is reported with the held-frame count.
        /// </summary>
        [MethodImpl(MethodImplOptions.NoInlining)]
        public static void AfterOriginal()
        {
            if (!_heldThisFrame)
            {
                return;
            }
            _heldThisFrame = false;
            try
            {
                object world = _getWorld();
                if (world == null)
                {
                    return;
                }
                object player = _getPlayer(world);
                if (player != null && _getAttacking(player))
                {
                    _attackingAfterCall++;
                }
            }
            catch
            {
                // The measurement is evidence, not a gate; the input write already happened.
            }
        }

        private static void LogHeld()
        {
            HookEntry.AppendLog("INFO", string.Format(CultureInfo.InvariantCulture,
                "fire control: the window is unfocused, so the client's own input poll left Shooting "
                + "false; the hook has held it true on {0} frame(s) and the client's own "
                + "Player.Attacking was true after the call on {1}. Skipped {2} focused frame(s), "
                + "{3} inactive frame(s) and {4} with no input object",
                _held, _attackingAfterCall, _skippedFocused, _skippedInactive, _skippedNoInput));
            HookEntry.FlushLog();
        }

        /// <summary>
        /// Prepare the frame path before the patch goes live. These are ordinary static methods
        /// with real handles, so `RuntimeHelpers.PrepareMethod` is the same instrument the
        /// steering pilot uses for its own path (`SteeringPilot.PreparePilotPath`), and it exists
        /// for the same reason: a method first compiled from inside a patched game method is a JIT
        /// in the middle of the frame.
        /// </summary>
        internal static void Warm()
        {
            if (!_resolved)
            {
                return;
            }
            // THE GETTER IS CALLED THROUGH THE EMITTED DELEGATE ON EVERY FRAME, so its own body
            // must not be compiled for the first time from inside the patched integrator. It is a
            // one-line property and the JIT would normally inline it, but the DynamicMethod calls
            // it by handle, which is still a JIT on first entry.
            try
            {
                MethodInfo getter = _sceneWindowFocusedProperty?.GetGetMethod(nonPublic: true);
                if (getter != null)
                {
                    RuntimeHelpers.PrepareMethod(getter.MethodHandle);
                }
            }
            catch
            {
            }

            string[] names = { "BeforeOriginal", "AfterOriginal", "LogHeld" };
            MethodInfo[] methods = typeof(FireControl).GetMethods(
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
                    // A callee that cannot be prepared is skipped; the publish log follows and
                    // the module still reports itself armed.
                }
            }
        }
    }
}
