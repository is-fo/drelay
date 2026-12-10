// ProjRead.cs -- `DodgeHost projread`: print the live projectile snapshot.
//
// WHY THIS IS A MODE AND NOT PART OF `read`.  `read` answers "can the host see the seam
// and decide?" -- it needs drelayState and the spawn ring.  This mode answers a narrower
// question that only the memory walk can: "does `drelayProjMem` carry the live bullets,
// and do the offsets still decode?"  Keeping it separate means a run with `projmem=0`
// (the walk off) still reads the seam, and a wrong ProjMem offset is one command away
// from a diagnosis instead of being buried in a decision log.
//
// Nothing here decides or writes: it is the read layer, the same one the decision path
// will use once the host consumes live bullets.

using System;
using System.Globalization;

namespace Drelay.DodgeHost
{
    internal static class ProjRead
    {
        public static int Run(HostOptions options)
        {
            ProjMemBlock block;
            try
            {
                block = ProjMemBlock.Open();
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine(
                    "no drelayProjMem block: is DrelayState.dll injected with projmem=1? ({0})",
                    ex.Message);
                return 2;
            }

            using (block)
            {
                ProjMemSnapshot s;
                string error;
                if (!block.TryRead(out s, out error))
                {
                    Console.Error.WriteLine("drelayProjMem is not readable: " + error);
                    return 2;
                }

                Console.WriteLine(
                    "projmem magic 0x{0:X8} version {1} pid {2}",
                    s.Magic, s.Version, s.Pid);
                Console.WriteLine(
                    "state {0} mt 0x{1:X8} frames {2} seq {3}",
                    s.State, s.Mt, s.Frames, s.Seq);
                Console.WriteLine(
                    "count {0} nodes {1} player ({2}, {3}) zone {4}",
                    s.Count, s.Nodes, F(s.PlayerX), F(s.PlayerY), s.Zone);
                Console.WriteLine(
                    "layout layeroff 0x{0:X} listoff {1} listmode {2}",
                    s.LayerOff, s.ListOff, s.ListMode);
                Console.WriteLine(
                    "cost last {0}us max {1}us spawns {2} votes {3}",
                    s.CostUs, s.MaxCostUs, s.SpawnsSeen, s.Votes);
                if (s.Version >= ProjMemBlock.VersionDescriptor)
                {
                    // The offsets the probe discovered and is reading (version 2).  A zero
                    // here is "not adopted yet", and the probe's `projfield` lines say why.
                    Console.WriteLine(
                        "fields hits 0x{0:X} owned 0x{1:X} damage 0x{2:X} radius 0x{3:X}",
                        s.HitsOff, s.OwnOff, s.DamageOff, s.RadiusOff);
                }

                if (s.Count == 0)
                {
                    Console.WriteLine(
                        "rec none" + (s.Mt == 0
                            ? " (no MethodTable learned yet; state {0})"
                            : " (the learned table has no live nodes right now)"));
                }
                for (int i = 0; i < s.Count; i++)
                {
                    LiveProj r = s.Records[i];
                    string rec = string.Format(CultureInfo.InvariantCulture,
                        "rec {0} id 0x{1:X8} ({2}, {3}) vel ({4}, {5}) mt 0x{6:X8}",
                        i, (uint)r.Serial, F(r.X), F(r.Y), F(r.Vx), F(r.Vy), r.Mt);
                    if (s.Version >= ProjMemBlock.VersionDescriptor)
                    {
                        rec += string.Format(CultureInfo.InvariantCulture,
                            " radius {0} size {1} dmg {2} speed {3} life {4} owner 0x{5:X2}",
                            F(r.Radius), F(r.Size), r.Damage, F(r.Speed), F(r.Lifetime),
                            r.Owner);
                    }
                    Console.WriteLine(rec);
                }
            }
            return 0;
        }

        private static string F(float value)
        {
            return value.ToString("0.000", CultureInfo.InvariantCulture);
        }
    }
}
