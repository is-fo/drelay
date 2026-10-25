// FireControlVerify -- the offline check for `FireControl.cs`.
//
// =====================================================================================
// WHY THIS EXISTS
// =====================================================================================
//
// `FireControl` is the one module that writes the attack input, and its whole contract is a
// condition: write `GameInput.Shooting` when the client reports the window as **unfocused**, and
// write nothing on every other frame.  That condition cannot be tested against the game without a
// session, and the injection suite's synthetic host has no `World`, `GameScene` or `GameInput` at
// all; the bridge between "the module compiles" and "the module does what the header says" would
// otherwise be a reading of the source by the person who wrote it.
//
// So the REAL `FireControl.cs` and the REAL `FieldAccessor.cs` are compiled here against a fake
// game whose shape is the client's own (checked against `hook/work/decomp`):
//
//     Scene          (DarzasDominion.Nodes.Scene)              public bool WindowFocused
//     GameScene      (: Scene)                                 public GameInput GameInput
//     GameInput      (DarzasDominion.Darza.Game.UI.GameInput)  public bool Shooting
//     World          (DarzasDominion.Darza.Game.World)         static Shared, GameScene,
//                                                              Player, PlayerDead, SafeWorld
//     Player         (: Character : Entity)                    public bool Attacking,
//                                                              public new int Health
//     Character                                                 public bool SpiritMode
//     Entity                                                    public double Health
//
// The `new int Health` shadow is deliberately kept: the real client has it (`Player.cs:1547`), and
// `FireControl` resolves `Health` by name through `FieldAccessor.Double`, whose conversion is the
// thing that must survive the shadow. A fake with one `double` would test a shape the client does
// not have, which is the mistake `WorldLogVerify` paid for and documents.
//
// It writes nothing into the repository; the project's output is under `bin/`, which is ignored.
using System;
using System.Collections.Generic;

namespace DarzasDominion.Nodes
{
    /// <summary>
    /// `DarzasDominion.Nodes.Scene`, reduced to the one property `FireControl` reads.  The real
    /// property is `public bool WindowFocused => hehe_...E911;` (`Scene.cs:168`), which is the same
    /// predicate the client's own `DesktopInput.Update` tests (`DesktopInput.cs:313`).
    /// </summary>
    public class Scene
    {
        public bool WindowFocused { get; set; }
    }
}

namespace DarzasDominion.Darza.Game.UI
{
    /// <summary>`DarzasDominion.Darza.Game.UI.GameInput`, the two fields the input poll writes.</summary>
    public class GameInput
    {
        public bool Shooting;
        public bool AutoShooting;
    }
}

namespace DarzasDominion.Darza.Game.Objects.Entities
{
    /// <summary>`Entity`, with the `double Health` the client declares (`Entity.cs:84`).</summary>
    public class Entity
    {
        public double Health = 100.0;
    }

    /// <summary>`Character`, with the `SpiritMode` field (`Character.cs:87`).</summary>
    public class Character : Entity
    {
        public bool SpiritMode;
    }

    /// <summary>
    /// `Player`, with the `int Health` that shadows `Entity`'s double (`Player.cs:1547`) and the
    /// `Attacking` flag the integrator recomputes (`Player.cs:1357`).
    /// </summary>
    public class Player : Character
    {
        public new int Health = 100;
        public bool Attacking;
    }
}

namespace DarzasDominion.Darza.Game
{
    /// <summary>
    /// `GameScene`, whose only job here is to carry `GameInput` and inherit `WindowFocused`.
    /// The real one is `DarzasDominion.Darza.Scenes.GameScene`; the module finds it through
    /// `World.GameScene.FieldType`, so its namespace is not part of the contract.
    /// </summary>
    public class GameScene : DarzasDominion.Nodes.Scene
    {
        public DarzasDominion.Darza.Game.UI.GameInput GameInput;
    }

    /// <summary>`World`, with the five members `FireControl.Resolve` names.</summary>
    public class World
    {
        public static World Shared;
        public GameScene GameScene;
        public DarzasDominion.Darza.Game.Objects.Entities.Player Player;
        public bool PlayerDead;
        public bool SafeWorld;
    }
}
