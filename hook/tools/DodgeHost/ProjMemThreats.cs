// ProjMemThreats.cs -- the LIVE bullets, turned into the solver's plain-data threats.
//
// WHAT THIS FILE REPLACES, AND WHAT IT PRECISELY PRESERVES.
//
// `ThreatBook` predicts a bullet's path from the wire's spawn record: a position, an angle, a
// fan, and a per-owner-type average speed.  It has to, because the network says nothing else.
// The memory walk now publishes the client's own objects, so the prediction is no longer
// needed: each record carries the bullet's OBSERVED position and MEASURED velocity, and the
// model becomes
//
//     position(t) = observed position + measured velocity * t
//
// with the sample grid re-anchored on the live position every walk.  The straight-line
// assumption is still an assumption (nine families in `Projectile.GetPosition` curve), but it
// is now the only one left: speed, heading and current position are read, not guessed.  The
// solver sees exactly the same `Trajectory` shape either way, which is why the decision path
// needs no change.
//
// THE ONE THING THE WIRE COULD SAY AND MEMORY CANNOT: `Projectile.HitsPlayer`.  The walk
// reads the nodes of the learned Projectile MethodTable; the wire's owner filter is not
// available per node.  `HitsPlayer = true` is therefore the conservative reading -- the same
// one `ThreatBook` makes -- and a self-fired projectile in the learned class would be dodged.
// That is an over-approximation of danger, which is the safe direction, and it is stated here
// rather than discovered in a run.
//
// A RECORD WITH NO MEASURED VELOCITY IS PUBLISHED AS A STATIONARY HAZARD.
//
// `vx/vy` are zero on a bullet's first walk (no previous position) and on a delta the walk
// refuses to call motion (a recycled pointer, a >4 u jump).  There is no direction to use, and
// inventing one (the wire's average speed, say) would be a guess about where the bullet is
// going -- the exact error this file exists to remove.  So the record is filled at its
// observed position for the whole horizon: it covers the place the bullet is right now and
// claims nothing about where it will be.  One walk later (20 ms at 50 Hz) it carries its
// measured velocity.  `Frozen` counts these, so a run that never measures velocity is visible
// in the summary instead of quiet.
//
// IDENTITY.  `PmRec.flags` is the node's `+0xD0` serial: unique per node at one tick, stable
// over its life, and ZONE-scoped (run 9 saw 1457/1458 in two consecutive zones).  The key is
// therefore `(zone << 32) | serial`, with the zone generation published by the walk (it rises
// on a replaced World OR a replaced layer, runs 6 and 10 changed zone with the same World).
// Nothing is cached per serial in this class -- the samples are rebuilt from the live record
// every walk -- so there is no map to reset; the zone makes the key honest instead.

using System;
using System.Collections.Generic;
using Drelay.Bootstrap;

namespace Drelay.DodgeHost
{
    public sealed class ProjMemThreats
    {
        private readonly List<Candidate> _candidates = new List<Candidate>();
        private readonly List<Trajectory> _pool = new List<Trajectory>();
        private readonly List<Candidate> _info = new List<Candidate>();

        /// <summary>The admitted candidates, parallel to the last <see cref="Fill"/>
        /// (`--dump-threats`): same order as `DodgeSnapshot.Threats`, after cull, cap and
        /// the reachability test.</summary>
        public IReadOnlyList<Candidate> Info => _info;

        /// <summary>Threats published (one per live record, after cull and cap).</summary>
        public long Filled;

        /// <summary>Records published without a measured velocity, cumulative over the run.</summary>
        public long Frozen;

        /// <summary>Records published without a measured velocity in the LAST fill.  This is the
        /// number a live run reads: a few per burst is the one-walk lag, a number that tracks
        /// `count` is a velocity that never becomes known.</summary>
        public int FrozenLast;

        /// <summary>Records whose live position was outside `--cull`.</summary>
        public long Culled;

        /// <summary>Records dropped by `--max-threats` (the nearest win).</summary>
        public long Dropped;

        /// <summary>Records whose sampled path never reaches the player's disc (the old
        /// adapter's `CouldReach` admission test).</summary>
        public long Unreachable;

        /// <summary>Zone generations seen, i.e. World/layer changes plus the first adoption.</summary>
        public long ZoneChanges;

        /// <summary>The zone the last fill used; 0 means the walk has not adopted a layer yet.</summary>
        public int Zone;

        /// <summary>Records in the last snapshot (before cull).</summary>
        public int Records;

        /// <summary>True when the last snapshot was armed (`state=2`): it is authoritative,
        /// including the case `count == 0`, which means "there are no bullets".</summary>
        public bool Armed;

        /// <summary>The key a threat from this record would carry.  Exposed for the selftest
        /// and for the decision log, so "is this the same bullet as last walk?" is answerable.</summary>
        public static long KeyOf(int zone, int serial, int index)
        {
            // A record whose serial could not be read (`0`) keeps its slot index so two such
            // records are still distinct; a real serial is never 0 on a live node.
            uint low = serial != 0 ? (uint)serial : (uint)(index + 1);
            return (long)(((ulong)(uint)zone << 32) | low);
        }

        /// <summary>
        /// Fills `into.Threats` from one consistent `drelayProjMem` snapshot.  Returns the
        /// number of threats published.  The caller decides whether the snapshot is used at
        /// all (`Armed`); this method is pure with respect to the probe.
        /// </summary>
        public int Fill(DodgeSnapshot into, ProjMemSnapshot snap, HostOptions options)
        {
            into.Threats.Clear();
            _candidates.Clear();
            _info.Clear();
            FrozenLast = 0;

            if (snap == null)
            {
                Records = 0;
                Armed = false;
                return 0;
            }
            Armed = snap.State == 2;
            if (snap.Count <= 0)
            {
                Records = 0;
                return 0;
            }

            if (snap.Zone != Zone)
            {
                Zone = snap.Zone;
                ZoneChanges++;
            }
            Records = snap.Count;

            float px = into.Player.X;
            float py = into.Player.Y;
            float cull2 = (float)(options.Cull * options.Cull);
            int usable = snap.Count;
            if (usable > snap.Records.Length) usable = snap.Records.Length;

            for (int i = 0; i < usable; i++)
            {
                LiveProj r = snap.Records[i];
                float dx = r.X - px;
                float dy = r.Y - py;
                float d2 = (dx * dx) + (dy * dy);
                if (d2 > cull2) { Culled++; continue; }
                _candidates.Add(new Candidate
                {
                    X = r.X,
                    Y = r.Y,
                    Vx = r.Vx,
                    Vy = r.Vy,
                    Serial = r.Serial,
                    Mt = r.Mt,
                    Index = i,
                    DistanceSquared = d2,
                });
            }

            _candidates.Sort(CompareByDistance);

            int cap = options.MaxThreats;
            if (_candidates.Count > cap)
            {
                Dropped += _candidates.Count - cap;
                _candidates.RemoveRange(cap, _candidates.Count - cap);
            }

            for (int i = 0; i < _candidates.Count; i++)
            {
                Candidate c = _candidates[i];
                Trajectory t = Rent(i);
                FillTrajectory(t, c, options);
                // THE OLD ADAPTER'S ADMISSION TEST (`DodgeAdapter.CouldReach`, line 1405): a
                // bullet that never comes within the player's disc plus its own radius inside
                // the sampled horizon is not a threat, and the solver must not spend a
                // candidate set on it. Samples past `--lifetime` are frozen, so a stationary
                // record is admitted only when it is already on the player.
                if (!CouldReach(t, into.Player.X, into.Player.Y, into.Player.Radius))
                {
                    Unreachable++;
                    continue;
                }
                into.Threats.Add(t);
                _info.Add(c);
            }

            Filled += into.Threats.Count;
            return into.Threats.Count;
        }

        private static int CompareByDistance(Candidate a, Candidate b)
        {
            return a.DistanceSquared.CompareTo(b.DistanceSquared);
        }

        private Trajectory Rent(int index)
        {
            while (_pool.Count <= index) _pool.Add(new Trajectory());
            return _pool[index];
        }

        /// <summary>
        /// One live bullet's sampled path.  Samples start at the observed position (t = 0) and
        /// are frozen -- never extrapolated -- past `--lifetime`, the same "freeze past the
        /// trace" rule the solver applies to the wire model.
        /// </summary>
        public void FillTrajectory(Trajectory into, Candidate c, HostOptions options)
        {
            bool moving = c.Vx != 0.0f || c.Vy != 0.0f;
            if (!moving) { Frozen++; FrozenLast++; }
            int n = options.Samples;
            if (n > Trajectory.MaxSamples) n = Trajectory.MaxSamples;
            if (n < 1) n = 1;
            float stepSeconds = (float)(options.StepMs / 1000.0);
            float lifetime = (float)options.Lifetime;

            float lastX = c.X;
            float lastY = c.Y;
            for (int s = 0; s < n; s++)
            {
                float t = s * stepSeconds;
                if (t > lifetime)
                {
                    into.Xs[s] = lastX;
                    into.Ys[s] = lastY;
                    into.Alive[s] = false;
                    continue;
                }
                // A stationary record leaves every sample on the observed position: the
                // velocity is unknown, and a guessed direction is worse than a point.
                float x = c.X + (c.Vx * t);
                float y = c.Y + (c.Vy * t);
                into.Xs[s] = x;
                into.Ys[s] = y;
                into.Alive[s] = true;
                lastX = x;
                lastY = y;
            }
            for (int s = n; s < Trajectory.MaxSamples; s++)
            {
                into.Xs[s] = lastX;
                into.Ys[s] = lastY;
                into.Alive[s] = false;
            }

            into.Count = n;
            into.StepMs = (float)options.StepMs;
            into.LiveX = c.X;
            into.LiveY = c.Y;
            into.Radius = (float)options.BulletRadius;
            into.Damage = 0.0f;              // not read: the node's damage is not on the walk yet
            into.DamagePercent = 0.0f;
            into.ManaDamage = 0;
            // THE OLD SAMPLER'S LINEARITY GATE (`TrajectorySampler.FillSamples`'s last line,
            // `LinearityGate.IsLinear`). It is the same shared source file the managed build
            // ran. A stiff prediction is projectable; a stationary one is not -- there is no
            // direction to extend -- and saying "projectable" about it would let a blind tail
            // paint danger along a lane that does not exist.
            into.Projectable = moving
                && LinearityGate.IsLinear(into.Xs, into.Ys, n, LinearityGate.DefaultTolerance);
            into.HitsPlayer = true;          // see the class comment: the memory walk cannot say
            into.LocalSeedDerived = false;
            into.Key = KeyOf(Zone, c.Serial, c.Index);
            into.StartTime = 0;
        }

        /// <summary>
        /// Whether a bullet's sampled path could reach the player's disc.
        ///
        /// PORTED VERBATIM FROM `DodgeAdapter.CouldReach` (lines 1405-1422), including its
        /// second clause: a path whose FIRST sample is within `radius + 2 u` is admitted even
        /// when no later sample comes inside the disc, because a bullet that is already on top
        /// of the player must not be culled by a sampling grid that straddles it.
        /// </summary>
        public static bool CouldReach(Trajectory t, float px, float py, float playerRadius)
        {
            float r = playerRadius + t.Radius;
            float r2 = r * r;
            for (int sample = 0; sample < t.Count; sample++)
            {
                float dx = t.Xs[sample] - px;
                float dy = t.Ys[sample] - py;
                if ((dx * dx) + (dy * dy) <= r2)
                {
                    return true;
                }
            }
            float cx = t.Xs[0] - px;
            float cy = t.Ys[0] - py;
            float near = r + 2.0f;
            return (cx * cx) + (cy * cy) <= (near * near);
        }

        public struct Candidate
        {
            public float X;
            public float Y;
            public float Vx;
            public float Vy;
            public int Serial;
            public int Mt;
            public int Index;
            public float DistanceSquared;
        }
    }
}
