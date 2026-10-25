// Program.cs -- the assertions for `FireControl.cs`.
//
// The contract, in one line: the client's own `GameInput.Shooting` is held true on a frame the
// client reports as unfocused, and on no other frame -- and only when `DRELAY_HOLD_FIRE=1`.
//
// Every assertion below is about that contract rather than about the source: the fake world is
// driven through the module's real `Resolve`, `BeforeOriginal` and `AfterOriginal`, and the value
// checked is the one the client's movement integrator would read.
using System;
using DarzasDominion.Darza.Game;
using DarzasDominion.Darza.Game.Objects.Entities;
using DarzasDominion.Darza.Game.UI;
using Drelay.Bootstrap;

namespace Drelay.FireControlVerify
{
    internal static class Program
    {
        private static int _checks;
        private static int _failed;

        private static void Check(string name, bool ok, string detail)
        {
            _checks++;
            Console.WriteLine("  " + (ok ? "PASS" : "FAIL") + "  " + name
                              + (string.IsNullOrEmpty(detail) ? "" : "  -- " + detail));
            if (!ok)
            {
                _failed++;
            }
        }

        private static int Main()
        {
            Console.WriteLine("FireControlVerify -- the attack input, against a fake game");
            Console.WriteLine();

            // THE SWITCH IS READ AT RESOLVE, so it must be set before the first Resolve.
            Environment.SetEnvironmentVariable("DRELAY_HOLD_FIRE", "1");

            var player = new Player { Health = 100 };
            var input = new GameInput();
            var scene = new GameScene { GameInput = input, WindowFocused = true };
            var world = new World
            {
                GameScene = scene,
                Player = player,
                PlayerDead = false,
                SafeWorld = false,
            };
            World.Shared = world;

            bool resolved = FireControl.Resolve(typeof(World).Assembly);
            Check("the module resolves against the client's own shape", resolved,
                  FireControl.UnresolvedReason);
            Check("the switch arms it", FireControl.Enabled, "DRELAY_HOLD_FIRE=1");
            if (!resolved)
            {
                return 1;
            }

            // FOCUSED: the client's own input poll owns the field, so the module must not write.
            scene.WindowFocused = true;
            for (int i = 0; i < 60; i++)
            {
                FireControl.BeforeOriginal();
                FireControl.AfterOriginal();
            }
            Check("a focused frame is not written", input.Shooting == false,
                  "Shooting stayed " + input.Shooting);

            // UNFOCUSED, WITH THE GRACE: the first 30 frames are the world-settling window.
            input.Shooting = false;
            scene.WindowFocused = false;
            for (int i = 0; i < 30; i++)
            {
                FireControl.BeforeOriginal();
            }
            Check("the startup grace writes nothing", input.Shooting == false,
                  "after 30 unfocused frame(s): Shooting=" + input.Shooting);

            // THE FIRST POST-GRACE UNFOCUSED FRAME IS THE WHOLE FEATURE.
            FireControl.BeforeOriginal();
            Check("the first post-grace unfocused frame holds Shooting", input.Shooting,
                  "Shooting=" + input.Shooting);

            // THE CLIENT'S OWN INTEGRATOR LINE, SIMULATED: `Attacking = Shooting && !KnockedUp`.
            player.Attacking = input.Shooting;
            FireControl.AfterOriginal();
            Check("the post-call read does not disturb the client's Attacking", player.Attacking,
                  "Attacking=" + player.Attacking);

            // BACK TO FOCUSED: the module yields, and the client's value is left untouched.
            input.Shooting = false;
            scene.WindowFocused = true;
            FireControl.BeforeOriginal();
            Check("focus regained stops the write immediately", input.Shooting == false,
                  "Shooting=" + input.Shooting);

            // THE GATES. Each is a frame the client itself would clear, so a write through it is
            // at best ignored and at worst a value that outlives the branch that cleared it.
            CheckGate("a safe world is not fired in", () => world.SafeWorld = true,
                      () => world.SafeWorld = false, input, scene);
            CheckGate("a dead player is not fired for", () => world.PlayerDead = true,
                      () => world.PlayerDead = false, input, scene);
            CheckGate("spirit mode is not fired in", () => player.SpiritMode = true,
                      () => player.SpiritMode = false, input, scene);
            CheckGate("a zero-health player is not fired for", () => player.Health = 0,
                      () => player.Health = 100, input, scene);

            // A MISSING INPUT OBJECT MUST BE A SKIP, NOT A THROW.
            scene.GameInput = null;
            input.Shooting = false;
            FireControl.BeforeOriginal();
            Check("a missing GameInput is skipped", input.Shooting == false, "");
            scene.GameInput = input;

            // THE SWITCH OFF IS THE ABSENCE OF THE FEATURE, on the same live input.
            Environment.SetEnvironmentVariable("DRELAY_HOLD_FIRE", "0");
            bool resolvedOff = FireControl.Resolve(typeof(World).Assembly);
            input.Shooting = false;
            scene.WindowFocused = false;
            FireControl.BeforeOriginal();
            Check("DRELAY_HOLD_FIRE=0 writes nothing", resolvedOff && !FireControl.Enabled
                                                      && input.Shooting == false,
                  "resolved=" + resolvedOff + " enabled=" + FireControl.Enabled
                  + " Shooting=" + input.Shooting);

            // THE WARM-UP MUST BE SAFE ON A RESOLVED MODULE, because the bootstrap calls it on
            // every run before any patch exists.
            try
            {
                FireControl.Warm();
                Check("the warm-up does not throw", true, "");
            }
            catch (Exception ex)
            {
                Check("the warm-up does not throw", false, ex.GetType().Name + ": " + ex.Message);
            }

            Console.WriteLine();
            if (_failed == 0)
            {
                Console.WriteLine("FIRECONTROL VERIFY: OK -- " + _checks + " check(s)");
                return 0;
            }
            Console.WriteLine("FIRECONTROL VERIFY: FAILED -- " + _failed + " of " + _checks);
            return 1;
        }

        /// <summary>
        /// One gate: set it, prove no write happens, clear it and prove the write comes back. The
        /// second half is what distinguishes a gate from a module that stopped working.
        /// </summary>
        private static void CheckGate(string name, Action set, Action clear, GameInput input,
                                      GameScene scene)
        {
            set();
            input.Shooting = false;
            scene.WindowFocused = false;
            FireControl.BeforeOriginal();
            Check(name, input.Shooting == false, "Shooting=" + input.Shooting);

            clear();
            input.Shooting = false;
            FireControl.BeforeOriginal();
            Check(name + " (and the next frame fires again)", input.Shooting,
                  "Shooting=" + input.Shooting);
        }
    }
}
