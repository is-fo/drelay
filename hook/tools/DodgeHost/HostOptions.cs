// HostOptions.cs -- the command line, and the one place a default lives.
//
// THE DEFAULTS ARE MEASUREMENTS, NOT GUESSES.  Each one names the document that produced
// it; a reader changing one should be able to see which measurement they are overruling.
// The two that are genuinely open (projectile radius and the fan gap's units) are marked
// as such and are options rather than constants.

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text.Json;

namespace Drelay.DodgeHost
{
    public sealed class HostOptions
    {
        public string Mode = "live";

        /// <summary>Stop after this many seconds; 0 runs until Ctrl+C or the probe stops.</summary>
        public double Seconds = 0.0;

        /// <summary>Decide and log, but never write `cmdAngle`/`cmdSteer`.</summary>
        public bool DryRun;

        /// <summary>
        /// One `threat` line per threat per decision, for a replay that can be compared with
        /// what the operator saw.  Off by default: 96 threats at 50 Hz is 4 800 lines a second.
        /// </summary>
        public bool DumpThreats;

        /// <summary>
        /// Per-owner-type projectile speeds, u/s, loaded from `--speed-table`.  Empty/null when
        /// the table was not given, so `ThreatBook.SpeedFor` falls back to the measured slow
        /// family and the default.  The WIRE model's law only: `ProjMemThreats` carries a
        /// measured velocity per bullet and never consults this.
        /// </summary>
        public Dictionary<int, float> SpeedTable;

        public string SpeedTablePath;

        /// <summary>
        /// The default projectile speed for the WIRE model (`ThreatBook.SpeedFor`), u/s:
        /// measured 10.4 u/s p50 over 34 joined enemy hits (§3.5).  The live memory model
        /// does not use it -- it has a measured velocity per bullet.
        /// </summary>
        public double Speed = 10.0;

        /// <summary>
        /// The player's walk speed BEFORE the first measured step, u/s.  `PlayerMotion`
        /// measures the real one from consecutive positions (the old adapter's
        /// `UpdateSpeed`); this is only what the solver budgets with until then, and it is
        /// `PlayerMotion.NominalSpeed` (8.2, the managed build's own starting estimate)
        /// rather than the projectile default above -- the two are different quantities.
        /// </summary>
        public double PlayerSpeed = PlayerMotion.NominalSpeed;

        /// <summary>
        /// `World.WorldRotation`, radians.  The managed adapter read this class static and
        /// converted the player's intent into the world frame with it; the AOT build cannot
        /// reach the static, and the measurement on record is **0.0 on every logged frame**
        /// (`INPUT-ACTUATION-SPEC.md` §6.3, `PHASE3-HANDOFF.md`).  Set it if the camera was
        /// rotated: intent = MoveAngle - rotation, and the probe writes the commanded world
        /// heading unconverted, so this is also the frame the command lands in.
        /// </summary>
        public double Rotation = 0.0;

        /// <summary>
        /// Learn the input-frame rotation from the course the character actually walks instead
        /// of trusting `--rotation`. On by default: the 2026-12-10 13:14 run walked **opposite**
        /// the commanded heading for the whole session (~165-180 deg), because the client's
        /// `WorldRotation` is not reachable on the AOT build and the host assumed zero. See
        /// `SteerFrame`. `--rotation N` turns this off and pins the value.
        /// </summary>
        public bool AutoRotation = true;

        /// <summary>Speed for the one slow family measured so far, u/s.  §3.5:
        /// owner type 1136 averaged 4.8 u/s.</summary>
        public double SlowSpeed = 4.8;

        public int SlowOwnerType = 1136;

        /// <summary>`GameObject.Radius` used by the solver's collision disc.  The legacy
        /// solver's own default is 0.25 and the measured disc was 0.41 (§3.5).</summary>
        public double PlayerRadius = 0.25;

        /// <summary>
        /// World units added to the player's collision radius before the solver tests anything.
        ///
        /// THE CLIENT'S DISC IS A LOWER BOUND, NOT A TARGET.  `HitCharacter` tests
        /// `DistanceSquared < (Player.Radius + Projectile.Radius)^2`, and the solver reproduces
        /// that exactly -- so a plan whose closest approach is 0.01 u outside the disc is
        /// "safe" and scores as such.  The 2026-12-10 11:42 run says what that costs: on the
        /// 33 enemy hits that had a chosen move in the preceding 400 ms, the chosen plan's own
        /// clearance was p50 **0.046 u**, p90 0.999 u.  The dodge was aiming at the edge with
        /// sub-centimetre margin, and a 20 ms walk moves a 10 u/s bullet 0.2 u -- five times
        /// the margin the plan was betting on.  Every prediction error (a curved family, a
        /// stale sample, a frame of actuation lag) therefore converts straight into a hit.
        ///
        /// This knob is the fix: the solver is asked to keep `--disc-margin` of air around the
        /// disc, so the *preference* for a comfortable plan becomes a hard floor under it.  It
        /// is not a second model -- there is still one geometry, `(playerR + margin) + bulletR`
        /// -- and it is applied at the snapshot boundary, so every admission rule, the stand
        /// and intent early-outs, the decision window and the escape gate all see the same
        /// number.  Zero reproduces the client's own test exactly (the offline suites and the
        /// managed build run at zero).
        ///
        /// WHY 0.15.  It is half a 30 ms sample of a 10 u/s bullet and roughly one walk of the
        /// player's own step: the scale of the errors the plan cannot see.  Tune it down if a
        /// run shows `NoAdmissible` rising, up if chosen clearance stays at the margin and hits
        /// continue.  `--disc-margin 0` is the old behaviour, byte for byte.
        /// </summary>
        public double DiscMargin = 0.15;

        /// <summary>`Desc.Size` is not on the wire (§4.1), so this is a calibration value:
        /// 0.41 measured disc - 0.25 player radius.</summary>
        public double BulletRadius = 0.16;

        /// <summary>Ignore spawns older than this.  §5.1: the ring is an event queue and a
        /// record older than the horizon is not a live threat; 2 s is twice the horizon.</summary>
        public double MaxAge = 2.0;

        /// <summary>Spawn-to-player cull, world units.  Larger than any measured flight
        /// distance (§3.5 p50 5.5, max 16.27) with room for the extrapolated position.</summary>
        public double Cull = 40.0;

        /// <summary>Assumed projectile lifetime, s.  `ProjDesc.Lifetime` is not on the wire.
        /// Samples past it are frozen rather than extrapolated (the solver's own rule).</summary>
        public double Lifetime = 2.0;

        /// <summary>Trajectory cap.  96 x 21 samples is ~8 KB of floats per frame.</summary>
        public int MaxThreats = 96;

        /// <summary>Decision rate.  50 Hz is inside the 5 Hz player sample and the 59 Hz
        /// client tick; the old adapter decided once per client frame.</summary>
        public double Hz = 50.0;

        /// <summary>A named tuning from `DodgeConfig.Preset`: balanced, assist, evasive.</summary>
        public string Preset = "balanced";

        /// <summary>
        /// Multiplier on the two score terms that point at the direction the player is HOLDING,
        /// `WeightIntent` and `WeightGoal`, applied after the preset. 1.0 is the preset unchanged.
        ///
        /// WHY THIS IS NOT A PRESET. `assist` already leans on the held direction (intent
        /// 0.40 -> 0.90, goal 0.90 -> 1.60), but it moves five other numbers with them -- the
        /// safety weights, the move penalty, the hysteresis and `StandStops` -- so a run of it
        /// cannot say which change the feel came from. This knob moves the direction terms and
        /// nothing else, which makes it an A/B of one thing on the live seam.
        ///
        /// IT CANNOT ADMIT A CANDIDATE. Intent and goal are scored in `ScoreAll`, after
        /// `Admit` has already built the admissible set, so this trades clearance for obedience
        /// only among moves that passed the same safety test as before. The `IntentSafe`
        /// early-out is also untouched: a held direction the solver can walk is still obeyed
        /// outright, and this knob only decides what happens when it cannot.
        ///
        /// 0 is legal and is the A/B's off position: it removes both terms, which is the
        /// "safety only" dodge the project started from. See `--disc-margin` for the other half
        /// of the same trade -- that one shrinks the area the solver refuses, this one makes it
        /// prefer the player's line inside the area it still refuses.
        /// </summary>
        public double DirectionLean = 1.0;

        /// <summary>
        /// Ignore `drelayMapGrid` and hand the solver `Grid = default`, which is the pre-grid
        /// behaviour: `PathPlanner` says `NoGrid`, rules 1/2/3 are vacuous, and the client's own
        /// collision is the only wall handling.
        ///
        /// IT EXISTS FOR THE A/B, not as a fallback. The grid's effect is a live question -- a
        /// detour can be better or worse than grinding along a wall -- and a run with the block
        /// removed is not a control, because the probe build, the zone, the enemies and the
        /// operator all change with it. One binary, one flag, the same session shape: that is
        /// the only comparison the decision log can honestly support.
        /// </summary>
        public bool NoGrid;

        /// <summary>Trajectory geometry.  30 ms x 21 samples = 600 ms, the solver's
        /// `HorizonMs` (§DodgeConfig.Default).</summary>
        public double StepMs = 30.0;
        public int Samples = 21;

        /// <summary>`AngleGap` units.  §2.4's measurement says the live values (45/72/90)
        /// are degrees; the client's conversion has not been read out of the decomp.</summary>
        public bool GapIsDegrees = true;

        /// <summary>Owner ids to drop.  The wire has no local-player id, so this is the
        /// operator's exclusion for anything the ring carries that is not a threat.</summary>
        public readonly List<int> IgnoreOwners = new List<int>();

        /// <summary>
        /// Which sensor feeds the threats: `auto` (the memory walk once it is armed, the wire
        /// ring before that), `ring` (always the wire), `mem` (always the memory walk, and
        /// refusing to start without it).  `auto` is the default because the walk is armed in
        /// the first frame on this build, and its bullets carry measured velocity; the ring is
        /// the fallback for a run with `projmem=0` or while the MethodTable is still learning.
        /// </summary>
        public string ProjectileSource = "auto";

        public string LogPath;

        public bool Quiet;

        public static HostOptions Parse(string[] args, out string error)
        {
            HostOptions o = new HostOptions();
            error = null;

            int start = 0;
            if (args.Length > 0 && !args[0].StartsWith("--", StringComparison.Ordinal))
            {
                o.Mode = args[0].ToLowerInvariant();
                start = 1;
            }

            for (int i = start; i < args.Length; i++)
            {
                string a = args[i];
                string next = i + 1 < args.Length ? args[i + 1] : null;
                switch (a)
                {
                    case "--dry-run": o.DryRun = true; break;
                    case "--quiet": o.Quiet = true; break;
                    case "--dump-threats": o.DumpThreats = true; break;
                    case "--seconds": if (!Num(next, out o.Seconds)) { error = Bad(a); return o; } i++; break;
                    case "--speed": if (!Num(next, out o.Speed)) { error = Bad(a); return o; } i++; break;
                    case "--player-speed": if (!Num(next, out o.PlayerSpeed)) { error = Bad(a); return o; } i++; break;
                    case "--rotation":
                        // `auto` (the default) learns the frame from the walked course; a number
                        // pins it, which is what `--rotation 0` does for the old behaviour.
                        if (next != null && next.Equals("auto", StringComparison.OrdinalIgnoreCase))
                        {
                            o.AutoRotation = true;
                        }
                        else if (!Num(next, out o.Rotation)) { error = Bad(a); return o; }
                        else { o.AutoRotation = false; }
                        i++;
                        break;
                    case "--slow-speed": if (!Num(next, out o.SlowSpeed)) { error = Bad(a); return o; } i++; break;
                    case "--slow-owner": if (!Int(next, out o.SlowOwnerType)) { error = Bad(a); return o; } i++; break;
                    case "--player-radius": if (!Num(next, out o.PlayerRadius)) { error = Bad(a); return o; } i++; break;
                    case "--disc-margin": if (!Num(next, out o.DiscMargin)) { error = Bad(a); return o; } i++; break;
                    case "--bullet-radius": if (!Num(next, out o.BulletRadius)) { error = Bad(a); return o; } i++; break;
                    case "--max-age": if (!Num(next, out o.MaxAge)) { error = Bad(a); return o; } i++; break;
                    case "--cull": if (!Num(next, out o.Cull)) { error = Bad(a); return o; } i++; break;
                    case "--lifetime": if (!Num(next, out o.Lifetime)) { error = Bad(a); return o; } i++; break;
                    case "--max-threats": if (!Int(next, out o.MaxThreats)) { error = Bad(a); return o; } i++; break;
                    case "--hz": if (!Num(next, out o.Hz)) { error = Bad(a); return o; } i++; break;
                    case "--preset": o.Preset = next ?? ""; i++; break;
                    case "--direction-lean": if (!Num(next, out o.DirectionLean)) { error = Bad(a); return o; } i++; break;
                    case "--no-grid": o.NoGrid = true; break;
                    case "--step-ms": if (!Num(next, out o.StepMs)) { error = Bad(a); return o; } i++; break;
                    case "--samples": if (!Int(next, out o.Samples)) { error = Bad(a); return o; } i++; break;
                    case "--log": o.LogPath = next; i++; break;
                    case "--speed-table": o.SpeedTablePath = next; i++; break;
                    case "--ignore-owner": if (!Int(next, out int owner)) { error = Bad(a); return o; } o.IgnoreOwners.Add(owner); i++; break;
                    case "--source":
                        if (next != null && (next.Equals("auto", StringComparison.OrdinalIgnoreCase)
                                          || next.Equals("ring", StringComparison.OrdinalIgnoreCase)
                                          || next.Equals("mem", StringComparison.OrdinalIgnoreCase)))
                        {
                            o.ProjectileSource = next.ToLowerInvariant();
                        }
                        else { error = "--source needs auto, ring or mem"; return o; }
                        i++;
                        break;
                    case "--gap-units":
                        if (next != null && next.Equals("radian", StringComparison.OrdinalIgnoreCase)) o.GapIsDegrees = false;
                        else if (next != null && next.Equals("degree", StringComparison.OrdinalIgnoreCase)) o.GapIsDegrees = true;
                        else { error = "--gap-units needs degree or radian"; return o; }
                        i++;
                        break;
                    case "--help":
                    case "-h":
                        o.Mode = "help";
                        break;
                    default:
                        error = "unknown option: " + a;
                        return o;
                }
            }

            if (o.Hz < 5.0 || o.Hz > 240.0) { error = "--hz must be 5..240"; return o; }
            if (o.Speed <= 0.0) { error = "--speed must be positive"; return o; }
            if (o.PlayerSpeed <= 0.0) { error = "--player-speed must be positive"; return o; }
            if (o.DiscMargin < 0.0 || o.DiscMargin > 1.0) { error = "--disc-margin must be 0..1"; return o; }
            if (o.DirectionLean < 0.0 || o.DirectionLean > 10.0) { error = "--direction-lean must be 0..10"; return o; }
            if (o.Samples < 2 || o.Samples > Drelay.Bootstrap.Trajectory.MaxSamples)
            {
                error = "--samples must be 2.." + Drelay.Bootstrap.Trajectory.MaxSamples;
                return o;
            }
            if (o.StepMs <= 0.0) { error = "--step-ms must be positive"; return o; }
            if (o.MaxThreats < 1) { error = "--max-threats must be positive"; return o; }
            if (o.SpeedTablePath != null)
            {
                error = LoadSpeedTable(o);
                if (error != null) return o;
            }
            return o;
        }

        /// <summary>
        /// Reads `--speed-table`: a flat JSON object of owner type -> speed, u/s.  An object
        /// value with a `speed` field is accepted too, so the JSON that `hit_angle.py
        /// --speeds-out` writes can be used directly.  The table is a measurement of the
        /// family, so a non-positive or unparseable entry is an error, not a silent fallback:
        /// a typo would otherwise look like a calibrated run.
        /// </summary>
        private static string LoadSpeedTable(HostOptions o)
        {
            string text;
            try
            {
                text = File.ReadAllText(o.SpeedTablePath);
            }
            catch (Exception ex)
            {
                return "cannot read --speed-table " + o.SpeedTablePath + ": " + ex.Message;
            }

            JsonDocument doc;
            try
            {
                doc = JsonDocument.Parse(text);
            }
            catch (Exception ex)
            {
                return "--speed-table is not valid JSON: " + ex.Message;
            }

            using (doc)
            {
                JsonElement root = doc.RootElement;
                JsonElement map = root;
                if (root.ValueKind == JsonValueKind.Object &&
                    root.TryGetProperty("speeds", out JsonElement nested))
                {
                    map = nested;
                }
                if (map.ValueKind != JsonValueKind.Object)
                {
                    return "--speed-table must be a JSON object of ownerType -> speed";
                }

                o.SpeedTable = new Dictionary<int, float>();
                foreach (JsonProperty prop in map.EnumerateObject())
                {
                    int ownerType;
                    if (!int.TryParse(prop.Name, NumberStyles.Integer, CultureInfo.InvariantCulture,
                                      out ownerType))
                    {
                        return "--speed-table key '" + prop.Name + "' is not an owner type";
                    }
                    JsonElement value = prop.Value;
                    if (value.ValueKind == JsonValueKind.Object)
                    {
                        JsonElement inner;
                        if (!value.TryGetProperty("speed", out inner))
                        {
                            return "--speed-table entry '" + prop.Name + "' has no speed";
                        }
                        value = inner;
                    }
                    double speed;
                    if (value.ValueKind != JsonValueKind.Number || !value.TryGetDouble(out speed) ||
                        speed <= 0.0 || speed > 200.0)
                    {
                        return "--speed-table entry '" + prop.Name + "' is not a plausible speed";
                    }
                    o.SpeedTable[ownerType] = (float)speed;
                }
            }
            return null;
        }

        private static string Bad(string option) => option + " needs a number";

        private static bool Num(string text, out double value)
        {
            return double.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out value);
        }

        private static bool Int(string text, out int value)
        {
            return int.TryParse(text, NumberStyles.Integer, CultureInfo.InvariantCulture, out value);
        }

        public static string Usage =>
@"DodgeHost -- the NativeAOT probe's decision host.

  DodgeHost read                    print the live seam, the ring and one decision
  DodgeHost projread                print the live projectile snapshot (drelayProjMem)
  DodgeHost live [options]          decide at --hz and write cmdAngle/cmdSteer
  DodgeHost sim [options]           the same loop against a synthetic probe, in process
  DodgeHost selftest                offline checks; exit 0 on green

options
  --seconds N          stop after N seconds (0: until Ctrl+C / the probe stops)
  --dry-run            decide and log, never write the command cells
  --preset NAME        balanced (default) | assist | evasive
  --direction-lean N   multiplier on the held-direction terms, intent and
                       goal, after the preset (1 = preset, 0 = safety only) [1.0]
  --speed N            default projectile speed, wire model only, u/s   [10.0]
  --player-speed N     player walk speed before the first measurement   [8.2]
  --rotation N         WorldRotation, radians, or `auto`; auto learns it from
                       the course the character walks                  [auto]
  --player-radius N    player collision radius                        [0.25]
  --disc-margin N      air kept around the collision disc, units       [0.15]
  --bullet-radius N    projectile collision radius                    [0.16]
  --slow-speed N       speed of the measured slow family, u/s          [4.8]
  --slow-owner N       its owner type                                  [1136]
  --max-age N          ignore spawns older than N seconds              [2.0]
  --cull N             spawn-to-player cull distance, units            [40]
  --lifetime N         assumed projectile lifetime, seconds            [2.0]
  --max-threats N      trajectory cap                                 [96]
  --hz N               decisions per second                            [50]
  --step-ms N          trajectory sample step, ms                      [30]
  --samples N          samples per trajectory (<=21)                   [21]
  --gap-units U        degree | radian for AngleGap                    [degree]
  --ignore-owner N     drop this owner id (repeatable)
  --speed-table PATH   JSON object of ownerType -> u/s, wire model only (overrides --speed)
  --dump-threats       one line per threat per decision (needs --log to be useful)
  --source S           auto | ring | mem: which sensor feeds the threats [auto]
  --no-grid            ignore drelayMapGrid: the pre-grid A/B (PathPlanner says NoGrid)
  --log PATH           write one line per decision
  --quiet              no per-second console summary
";
    }
}
