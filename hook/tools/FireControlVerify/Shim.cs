// A stand-in for the two hook symbols `FireControl.cs` uses. The real ones live in
// `StartupHook.cs`, which cannot be compiled without the game and the native shared block.
namespace Drelay.Bootstrap
{
    internal static class ManagedArmingProbe
    {
        internal const string WorldTypeName = "DarzasDominion.Darza.Game.World";
        internal const string PlayerTypeName = "DarzasDominion.Darza.Game.Objects.Entities.Player";
    }

    /// <summary>The log sink, reduced to the two calls the frame path makes.</summary>
    internal static class HookEntry
    {
        public static void AppendLog(string level, string message)
        {
        }

        public static void FlushLog()
        {
        }
    }
}
