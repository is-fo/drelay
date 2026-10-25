// QuestReader.cs -- the PUBLIC HALF of the quest-marker reader: the surface, and no lookup in it.
//
// =====================================================================================
// WHAT THIS FILE IS, AND WHY THE REAL ONE IS NOT NEXT TO IT
// =====================================================================================
//
// `PLAN-AUTOFARM.md` section 13 records the operator's constraint: the auto-farmer's decision code
// is not shared. The quest reader is part of that decision: it decides WHICH markers are live, which
// of them can be entered with the client's own `ActivatableObject.Activate(0)`, and which are stale
// names from the previous map. The public tree carries this file instead: the same class name, the
// same public surface, and no behaviour. `Fill` publishes no marker, so every snapshot this build
// produces is the snapshot the dodge would have produced with the quest branch absent.
//
// The private file lives at `hook/private/QuestReader.cs`, which `hook/.gitignore` ignores. It
// defines `Drelay.Bootstrap.QuestReader` with exactly this surface. The build removes this file and
// compiles `hook/private/**/*.cs` instead whenever the private directory is present -- the same rule
// `Farmer.cs` and its private module follow, applied by `build.ps1` and the three `.csproj` files,
// so the stub and the private reader are never both in one assembly.
//
// =====================================================================================
// WHY A STUB AND NOT A MISSING TYPE OR A REFLECTIVE LOOKUP
// =====================================================================================
//
// The callers are not optional: `DodgeAdapter`'s warm-up (`Prepare`) resolves this type by name and
// its frame path calls `Fill`, `TraceRecorder` quotes the counters, and both offline projects compile
// the reader to check the quest column of a trace. A missing type would force every one of them to
// be compiled twice, and "the public build" would be a different program rather than the same
// program with one module declined. A runtime `Assembly.LoadFrom` plugin would put a first call to
// un-JITted managed code inside a patched game frame, which is what `DodgeAdapter.Prepare` exists to
// prevent.
//
// One file, swapped at build time, is the whole mechanism. This copy resolves nothing, finds nothing,
// activates nothing and counts nothing -- and says so in `Status()`, which is what the report line
// prints and what an operator reads first.
//
// =====================================================================================
// THE SURFACE IS DELIBERATELY IDENTICAL
// =====================================================================================
//
// The properties and methods below are the private reader's own public surface, kept in step by
// hand, so this file is a drop-in replacement in EITHER direction and the report, the trace header
// and the harness compile against one type. A member added to the private reader but not here breaks
// the public build loudly, which is the right failure: the private module is allowed to hide its
// decisions, not its shape.
//
// The counters are the exception only in that they are pinned at zero here; they are still
// properties of the same name and type, so a caller never asks whether the module is installed.

using System.Reflection;

namespace Drelay.Bootstrap
{
    /// <summary>
    /// The active quest markers, as the PUBLIC BUILD declares them. This implementation does
    /// nothing: it resolves no world, fills no snapshot, activates nothing, and counts nothing. The
    /// private module (`hook/private/QuestReader.cs`) is the one that reads the client.
    /// </summary>
    public static class QuestReader
    {
        /// <summary>
        /// Why the reader has no answer in this build. The private reader replaces the text with the
        /// lookup state it actually reached.
        /// </summary>
        public static string UnresolvedReason => "the quest reader is private (hook/private/QuestReader.cs); this is the public stub";

        /// <summary>False in the public build, because nothing was ever resolved.</summary>
        public static bool Available => false;

        // --- The report's counters ----------------------------------------------------------
        //
        // THE SAME PROPERTIES, ALL ZERO. The report prints them, the trace header records them and
        // the harness reads them without asking whether the module is installed.

        /// <summary>Live markers the reader saw.</summary>
        public static long MarkersSeen => 0;

        /// <summary>Markers skipped because no position could be read.</summary>
        public static long MarkersSkipped => 0;

        /// <summary>Markers whose data named the previous map.</summary>
        public static long MarkersStale => 0;

        /// <summary>Activations attempted through the client's own input path.</summary>
        public static long ActivationsAttempted => 0;

        /// <summary>Activations that threw or were refused.</summary>
        public static long ActivationsFailed => 0;

        /// <summary>Markers found by the periodic registry walk rather than `World.Quest`.</summary>
        public static long DataMarkers => 0;

        /// <summary>Objects the registry walk inspected on the last scan.</summary>
        public static long ScannedObjects => 0;

        /// <summary>True once the registry walk has run.</summary>
        public static bool Scanned => false;

        /// <summary>The report's one-line summary of the reader, and why it is not installed.</summary>
        public static string Status()
        {
            return "quest reader: public stub, not installed (" + UnresolvedReason + ")";
        }

        /// <summary>One line per live marker. Nothing is live in the public build.</summary>
        public static string DescribeLive()
        {
            return "quests=0 (public stub)";
        }

        /// <summary>Zeroes the counters. They are already zero here.</summary>
        public static void ResetCounters()
        {
        }

        /// <summary>
        /// Resolves the client's `World`, `Quest` and `EventQuests` hierarchy. False in the public
        /// build: nothing was resolved and the reason is in <see cref="UnresolvedReason"/>.
        /// </summary>
        public static bool Resolve(Assembly game, string worldTypeName)
        {
            return false;
        }

        /// <summary>
        /// Takes the `World.Shared` field the adapter already resolved instead of walking the
        /// assembly again. Nothing happens here: this build has no reader to hand it to.
        /// </summary>
        public static void ResolveWorld(FieldInfo sharedField)
        {
        }

        /// <summary>
        /// Publishes the active markers into the frame's snapshot. Nothing is published: the goal,
        /// its distance and the marker counters stay at the values the dodge would have produced
        /// with the quest branch switched off.
        /// </summary>
        public static void Fill(DodgeSnapshot s, DodgeConfig config)
        {
        }

        /// <summary>
        /// Enters a marker through the client's own `ActivatableObject.Activate(0)`. False in the
        /// public build, with the reason the caller logs.
        /// </summary>
        public static bool TryActivate(object marker, out string reason)
        {
            reason = UnresolvedReason;
            return false;
        }
    }
}
