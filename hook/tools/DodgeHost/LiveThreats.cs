// LiveThreats.cs -- the decision path's sensor when the probe's memory walk is armed.
//
// WHY THIS REPLACES THE WIRE MODEL WHEN IT CAN.  `ThreatBook` has to *predict* a bullet's
// position from its spawn: the wire carries one `Projectiles` frame and nothing after it, so
// every later position is `spawn + average speed * age * direction`.  The probe's
// `drelayProjMem` carries what the client's own `Projectile.LateUpdate` committed: the live
// position and a measured velocity, every logic tick.  That is strictly better for the
// question the solver asks ("where will this bullet be in the next 600 ms") and it also
// gives the one removal signal the wire never has: a node that is absent from the live set
// is gone, whatever made it go (hit, wall, expiry, zone change).
//
// THE MODEL HERE IS ONE SENTENCE: re-anchor on the observed position every tick and
// extrapolate the observed velocity.  Fine for every family while it is flying straight, and
// still right at the anchor for a curved family (the velocity lags one tick; the position
// does not).  `ProjDesc.GetPosition` is the accuracy improvement, not a correctness fix.
//
// IDENTITY IS THE NODE SERIAL, NOT THE POINTER.  The probe publishes `+0xD0` (`PmRec.flags`),
// measured unique within a class at one tick and stable over a node's life.  It is
// **zone-scoped**: a zone re-creates objects with the same serial values (run 9 saw
// 1457/1458 in two consecutive zones).  The host therefore keys by (MethodTable, serial) and
// treats a same-key record whose position jumps more than the probe's own 4 u motion gate as
// a new incarnation.  In practice that reset fires at the first frame of a new zone, and the
// "absent from the live set" rule removes everything the new zone does not carry.
//
// WHAT THIS FILE DOES NOT DO.  It does not decide, does not read the wire, and does not know
// owner ids or damage: `drelayProjMem` publishes the learned projectile class and its
// geometry only.  A threat built here is hostile by assumption (`HitsPlayer = true`), which
// is the same assumption the ring model makes.  The probe a step earlier does read the
// node's own `HitsPlayer`/`PlayerOwned` booleans when it can prove their offset and simply
// does not publish those nodes (2026-12-09: the first fixed-offset attempt discarded every
// threat; it is discovered and fail-open now).

using System;
using System.Collections.Generic;
using Drelay.Bootstrap;

namespace Drelay.DodgeHost
{
    /// <summary>The live projectile set from `drelayProjMem`, keyed and re-anchored per tick.</summary>
    public sealed class LiveThreatBook
    {
        /// <summary>A per-tick position jump larger than this is a new node, not motion.  The
        /// same 4 u gate the probe uses before it will call a delta a velocity.</summary>
        public const float MotionGate = 4.0f;

        private sealed class Node
        {
            public int Mt;
            public int Serial;
            public float X;
            public float Y;
            public float Vx;
            public float Vy;
            public float LastVx;
            public float LastVy;
            public double FirstSeen;
            public int SeenFrame;
        }

        private readonly Dictionary<long, Node> _nodes = new Dictionary<long, Node>();
        private readonly List<Candidate> _candidates = new List<Candidate>();
        private readonly List<Trajectory> _pool = new List<Trajectory>();
        private readonly List<ThreatBook.ThreatInfo> _info = new List<ThreatBook.ThreatInfo>();

        private int _frame;

        /// <summary>Live records this book has consumed (a record per tick is not counted again).</summary>
        public long Ingested;

        /// <summary>Serial keys that left the live set (removed, expired, hit, or a zone change).</summary>
        public long Removed;

        /// <summary>A key whose position jumped: the serial was reused by a new node.</summary>
        public long Resets;

        /// <summary>Records visible in the most recent snapshot.</summary>
        public int LiveCount;

        /// <summary>Per-threat metadata, parallel to the last <see cref="Fill"/>.</summary>
        public IReadOnlyList<ThreatBook.ThreatInfo> Info => _info;

        public void Clear()
        {
            _nodes.Clear();
            _candidates.Clear();
            _info.Clear();
            _pool.Clear();
            _frame = 0;
            LiveCount = 0;
        }

        /// <summary>
        /// Consumes one armed snapshot (`state == 2`, a learned MethodTable).  Every record
        /// either updates its node, replaces it (same serial, a jump), or is new; every node
        /// not in this snapshot is dropped, which is the removal rule.
        /// </summary>
        public void Update(ProjMemSnapshot snapshot, double nowSeconds)
        {
            _frame++;
            int count = snapshot == null ? 0 : snapshot.Count;
            LiveCount = count;

            for (int i = 0; i < count; i++)
            {
                LiveProj rec = snapshot.Records[i];
                long key = KeyOf(rec.Mt, rec.Serial);

                Node node;
                if (_nodes.TryGetValue(key, out node))
                {
                    float dx = rec.X - node.X;
                    float dy = rec.Y - node.Y;
                    if (rec.Mt != node.Mt || (dx * dx) + (dy * dy) > MotionGate * MotionGate)
                    {
                        // The serial was reused: a new zone or a recycled object.  The old
                        // age/velocity belong to a different node and must not leak into it.
                        Resets++;
                        node = NewNode(rec, nowSeconds);
                        _nodes[key] = node;
                    }
                }
                else
                {
                    node = NewNode(rec, nowSeconds);
                    _nodes[key] = node;
                    Ingested++;
                }

                node.X = rec.X;
                node.Y = rec.Y;
                if (rec.Vx != 0.0f || rec.Vy != 0.0f)
                {
                    node.Vx = rec.Vx;
                    node.Vy = rec.Vy;
                    node.LastVx = rec.Vx;
                    node.LastVy = rec.Vy;
                }
                else
                {
                    // The probe publishes zero on a bullet's first frame and on a jump it
                    // refuses to call motion.  Keep the last measured velocity for the
                    // samples; a stationary family stays at zero only if it never moved.
                    node.Vx = node.LastVx;
                    node.Vy = node.LastVy;
                }
                node.SeenFrame = _frame;
            }

            if (_nodes.Count > count)
            {
                List<long> gone = null;
                foreach (KeyValuePair<long, Node> pair in _nodes)
                {
                    if (pair.Value.SeenFrame == _frame) continue;
                    if (gone == null) gone = new List<long>();
                    gone.Add(pair.Key);
                }
                if (gone != null)
                {
                    for (int i = 0; i < gone.Count; i++)
                    {
                        _nodes.Remove(gone[i]);
                        Removed++;
                    }
                }
            }
        }

        /// <summary>
        /// Fills `snapshot.Threats` from the current live set: nearest first, capped, with a
        /// sample grid that starts at the observed position and moves at the observed
        /// velocity.  Samples past `--lifetime` are frozen, exactly as the ring model freezes
        /// them, so a blind tail never scores as clear.
        /// </summary>
        public void Fill(DodgeSnapshot snapshot, double nowSeconds, HostOptions options)
        {
            snapshot.Threats.Clear();
            _candidates.Clear();
            _info.Clear();

            float px = snapshot.Player.X;
            float py = snapshot.Player.Y;
            float cull2 = (float)(options.Cull * options.Cull);

            foreach (KeyValuePair<long, Node> pair in _nodes)
            {
                Node node = pair.Value;
                float dx = node.X - px;
                float dy = node.Y - py;
                float d2 = (dx * dx) + (dy * dy);
                if (d2 > cull2) continue;
                Candidate c = default(Candidate);
                c.Key = pair.Key;
                c.Serial = node.Serial;
                c.X = node.X;
                c.Y = node.Y;
                c.Vx = node.Vx;
                c.Vy = node.Vy;
                c.Age = (float)(nowSeconds - node.FirstSeen);
                c.DistanceSquared = d2;
                _candidates.Add(c);
            }

            _candidates.Sort(CompareByDistance);
            int cap = options.MaxThreats;
            if (_candidates.Count > cap)
            {
                _candidates.RemoveRange(cap, _candidates.Count - cap);
            }

            for (int i = 0; i < _candidates.Count; i++)
            {
                Candidate c = _candidates[i];
                Trajectory t = Rent(i);
                FillTrajectory(t, c, options);
                snapshot.Threats.Add(t);
                _info.Add(Describe(t, c, px, py));
            }
        }

        /// <summary>
        /// The sample grid for one live bullet.  Sample zero is the observed position, so the
        /// solver's anchor rule ("the sample at delta zero is where the bullet is") holds by
        /// construction; every later sample is `position + velocity * t`.
        /// </summary>
        public static void FillTrajectory(Trajectory into, Candidate c, HostOptions options)
        {
            int n = options.Samples;
            if (n > Trajectory.MaxSamples) n = Trajectory.MaxSamples;
            float stepSeconds = (float)(options.StepMs / 1000.0);
            float lifetime = (float)options.Lifetime;

            float lastX = c.X;
            float lastY = c.Y;
            for (int s = 0; s < n; s++)
            {
                float t = c.Age + (s * stepSeconds);
                if (t > lifetime)
                {
                    into.Xs[s] = lastX;
                    into.Ys[s] = lastY;
                    into.Alive[s] = false;
                    continue;
                }
                float x = c.X + c.Vx * (s * stepSeconds);
                float y = c.Y + c.Vy * (s * stepSeconds);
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
            into.Damage = 0.0f;
            into.Projectable = true;
            into.HitsPlayer = true;          // the live record carries no owner yet
            into.LocalSeedDerived = false;
            into.Key = c.Key;
            into.StartTime = (int)(c.Age * 1000.0f);
        }

        private static ThreatBook.ThreatInfo Describe(Trajectory t, Candidate c, float px, float py)
        {
            float min2 = float.MaxValue;
            for (int s = 0; s < t.Count; s++)
            {
                float dx = t.Xs[s] - px;
                float dy = t.Ys[s] - py;
                float d2 = (dx * dx) + (dy * dy);
                if (d2 < min2) min2 = d2;
            }
            float liveDx = t.LiveX - px;
            float liveDy = t.LiveY - py;
            ThreatBook.ThreatInfo info = default(ThreatBook.ThreatInfo);
            info.Key = t.Key;
            info.Source = ThreatBook.SourceLive;
            info.Serial = c.Serial;
            info.Vx = c.Vx;
            info.Vy = c.Vy;
            info.LiveX = t.LiveX;
            info.LiveY = t.LiveY;
            info.Age = c.Age;
            info.ToPlayer = (float)Math.Sqrt((liveDx * liveDx) + (liveDy * liveDy));
            info.MinDistance = min2 == float.MaxValue ? info.ToPlayer : (float)Math.Sqrt(min2);
            info.Amount = 1;
            return info;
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

        private static Node NewNode(LiveProj rec, double nowSeconds)
        {
            Node node = new Node();
            node.Mt = rec.Mt;
            node.Serial = rec.Serial;
            node.Vx = rec.Vx;
            node.Vy = rec.Vy;
            node.LastVx = rec.Vx;
            node.LastVy = rec.Vy;
            node.FirstSeen = nowSeconds;
            return node;
        }

        /// <summary>The zone-scoped serial plus the MethodTable: a serial alone can collide
        /// with a node of another class, and the probe publishes both.</summary>
        public static long KeyOf(int mt, int serial)
        {
            return ((long)(uint)mt << 32) | (uint)serial;
        }

        public struct Candidate
        {
            public long Key;
            public int Serial;
            public float X;
            public float Y;
            public float Vx;
            public float Vy;
            public float Age;
            public float DistanceSquared;
        }
    }
}
