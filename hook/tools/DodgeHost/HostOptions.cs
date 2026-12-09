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
        /// Where threats come from.  `auto` uses the probe's live projectile snapshot
        /// (`drelayProjMem`) as soon as it is armed with a learned class, and falls back to the
        /// wire's spawn model while the walk is still learning; `live` never falls back;
        /// `ring` forces the old wire-only model.  The live set wins because it carries the
        /// observed position and velocity and gives "absent = gone" removal.
        /// </summary>
        public string Sensor = "auto";

        /// <summary>
        /// The collision window the solver's pathfinder searches.  `open` is a local
        /// all-walkable window centred on the player: it enables the old path model (the
        /// path's spacetime danger field routes around projectiles) without claiming terrain
        /// knowledge this seam does not have yet.  `none` is the pre-path host and is the A/B.
        /// </summary>
        public string GridMode = "open";

        /// <summary>Half-width of the open window, in cells.  The old adapter used 64
        /// (a 128-cell window, 16 KB); `PathPlanner.MaxGridWidth` is 192.</summary>
        public int GridRadius = 64;

        /// <summary>Player walk speed, u/s.  Measured 20.21 u in 2.03 s = 9.96
        /// (`HANDOFF-20261209-AOT-MERGE-AND-DODGE.md` §2, waypoint walk).</summary>
        public double Speed = 10.0;

        /// <summary>Speed for the one slow family measured so far, u/s.  §3.5:
        /// owner type 1136 averaged 4.8 u/s.</summary>
        public double SlowSpeed = 4.8;

        public int SlowOwnerType = 1136;

        /// <summary>`GameObject.Radius` used by the solver's collision disc.  The legacy
        /// solver's own default is 0.25 and the measured disc was 0.41 (§3.5).</summary>
        public double PlayerRadius = 0.25;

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
        /// Per-owner-type projectile speeds, u/s, loaded from `--speed-table`.  Empty when the
        /// table was not given, so `SpeedFor` falls back to the measured slow family and 10.
        /// </summary>
        public Dictionary<int, float> SpeedTable;

        public string SpeedTablePath;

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
                    case "--sensor":
                        if (next != null && (next.Equals("auto", StringComparison.OrdinalIgnoreCase) ||
                                            next.Equals("live", StringComparison.OrdinalIgnoreCase) ||
                                            next.Equals("ring", StringComparison.OrdinalIgnoreCase)))
                        {
                            o.Sensor = next.ToLowerInvariant();
                        }
                        else { error = "--sensor needs auto, live or ring"; return o; }
                        i++;
                        break;
                    case "--grid":
                        if (next != null && (next.Equals("open", StringComparison.OrdinalIgnoreCase) ||
                                            next.Equals("none", StringComparison.OrdinalIgnoreCase)))
                        {
                            o.GridMode = next.ToLowerInvariant();
                        }
                        else { error = "--grid needs open or none"; return o; }
                        i++;
                        break;
                    case "--grid-radius": if (!Int(next, out o.GridRadius)) { error = Bad(a); return o; } i++; break;
                    case "--seconds": if (!Num(next, out o.Seconds)) { error = Bad(a); return o; } i++; break;
                    case "--speed": if (!Num(next, out o.Speed)) { error = Bad(a); return o; } i++; break;
                    case "--slow-speed": if (!Num(next, out o.SlowSpeed)) { error = Bad(a); return o; } i++; break;
                    case "--slow-owner": if (!Int(next, out o.SlowOwnerType)) { error = Bad(a); return o; } i++; break;
                    case "--player-radius": if (!Num(next, out o.PlayerRadius)) { error = Bad(a); return o; } i++; break;
                    case "--bullet-radius": if (!Num(next, out o.BulletRadius)) { error = Bad(a); return o; } i++; break;
                    case "--max-age": if (!Num(next, out o.MaxAge)) { error = Bad(a); return o; } i++; break;
                    case "--cull": if (!Num(next, out o.Cull)) { error = Bad(a); return o; } i++; break;
                    case "--lifetime": if (!Num(next, out o.Lifetime)) { error = Bad(a); return o; } i++; break;
                    case "--max-threats": if (!Int(next, out o.MaxThreats)) { error = Bad(a); return o; } i++; break;
                    case "--hz": if (!Num(next, out o.Hz)) { error = Bad(a); return o; } i++; break;
                    case "--preset": o.Preset = next ?? ""; i++; break;
                    case "--step-ms": if (!Num(next, out o.StepMs)) { error = Bad(a); return o; } i++; break;
                    case "--samples": if (!Int(next, out o.Samples)) { error = Bad(a); return o; } i++; break;
                    case "--log": o.LogPath = next; i++; break;
                    case "--speed-table": o.SpeedTablePath = next; i++; break;
                    case "--ignore-owner": if (!Int(next, out int owner)) { error = Bad(a); return o; } o.IgnoreOwners.Add(owner); i++; break;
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
            if (o.Samples < 2 || o.Samples > Drelay.Bootstrap.Trajectory.MaxSamples)
            {
                error = "--samples must be 2.." + Drelay.Bootstrap.Trajectory.MaxSamples;
                return o;
            }
            if (o.StepMs <= 0.0) { error = "--step-ms must be positive"; return o; }
            if (o.MaxThreats < 1) { error = "--max-threats must be positive"; return o; }
            if (o.GridRadius < 2 ||
                o.GridRadius > (Drelay.Bootstrap.PathPlanner.MaxGridWidth / 2))
            {
                error = "--grid-radius must be 2.." + (Drelay.Bootstrap.PathPlanner.MaxGridWidth / 2);
                return o;
            }
            if (o.SpeedTablePath != null)
            {
                error = LoadSpeedTable(o);
                if (error != null) return o;
            }
            return o;
        }

        /// <summary>
        /// Reads `--speed-table`: a flat JSON object of owner type -> speed, u/s.  An object
        /// value with a `speed` field is accepted too, so the JSON that `hit_angle.py --json`
        /// and `hit_report.py --speeds` write can be used directly.  The table is a
        /// measurement of the family, so a non-positive or unparseable entry is an error, not
        /// a silent fallback: a typo would otherwise look like a calibrated run.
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
  --speed N            player walk speed, u/s                         [10.0]
  --player-radius N    player collision radius                        [0.25]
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
  --speed-table PATH   JSON object of ownerType -> u/s, overrides --speed/--slow-speed
  --sensor M           auto (live when armed) | live | ring             [auto]
  --grid M             open (local pathfinding window) | none            [open]
  --grid-radius N      half the window, cells (2..96)                   [64]
  --dump-threats       one line per threat per decision (needs --log to be useful)
  --log PATH           write one line per decision
  --quiet              no per-second console summary
";
    }
}
