// ThreatBook.cs -- the wire's spawn records, turned into the solver's plain-data threats.
//
// WHAT THIS FILE IS, AND WHAT IT IS NOT.
//
// It is the AOT replacement for `DodgeAdapter`'s sensor half: it consumes `ProjRec`s (one per
// `Projectiles` (0x56) entry) and fills `DodgeSnapshot.Threats` with sampled trajectories.
// It does NOT re-implement the solver, and it deliberately introduces no dodge policy of its
// own -- every decision is `DodgeSolver.Decide`, the same source file the legacy hook and the
// offline harness compile.
//
// THE ONE MODEL THIS FILE ADDS, STATED WHERE IT IS.
//
// The wire gives a spawn position, an angle, an `Amount`/`AngleGap` fan, and an owner type.
// It does not give speed, lifetime, size, or the per-family trajectory function -- all of that
// lives in the client's `ProjDesc`, which a network-only host cannot see.  So the model is a
// STRAIGHT LINE AT A MEASURED AVERAGE SPEED:
//
//     position(t) = spawn + speed * t * (cos angle, sin angle)
//
// with the per-bullet angle `angle + gap * (i - (Amount-1)/2)` from `Entity.cs:1879-1890`.
// The handoff's measurement (§3.5) is what makes that defensible for a first host: over 34
// joined enemy hits the average speed was 4.1-19.1 u/s (p50 10.4), and 25/34 had at least
// 0.3 s of flight.  It is wrong for the nine curved/anchored families in `Projectile.GetPosition`
// (WIRE-STATE-SPEC §4.1), and the report says so rather than pretending otherwise.
//
// THE AGE IS MEASURED, NOT ASSUMED.  `ProjRec.qpc` is written when the relay's `recv` hook
// sees the frame, so `now - qpc` is the flight age at decision time.  Samples start at `age`,
// not zero: a bullet 400 ms into its flight must not be re-simulated from its spawn.

using System;
using System.Collections.Generic;
using Drelay.Bootstrap;

namespace Drelay.DodgeHost
{
    public sealed class ThreatBook
    {
        /// <summary>Records kept before the oldest is dropped.  The ring holds 256; expiry is
        /// by age, so this is a bound on a pathological burst, not the normal case.</summary>
        public const int MaxSpawns = 192;

        private readonly List<SpawnRec> _spawns = new List<SpawnRec>();
        private readonly List<Candidate> _candidates = new List<Candidate>();
        private readonly List<Trajectory> _pool = new List<Trajectory>();
        private RingCursor _cursor;

        /// <summary>Total spawn records this host has consumed.</summary>
        public long Ingested;

        /// <summary>Records the ring overwrote before this host read them.</summary>
        public long Dropped;

        /// <summary>Records read but rejected before they became threats (owner filter, age).</summary>
        public long Filtered;

        public long CursorNext => _cursor.Next;

        public long CursorDropped => _cursor.Dropped;

        public int SpawnCount => _spawns.Count;

        /// <summary>
        /// Whether a spawn younger than `seconds` is in the book.  The memory walk is the
        /// authority on live bullets, but if it is armed and has published nothing for a while
        /// while the wire is still announcing spawns, the walk has learned a class that is not
        /// the projectiles (runs 3/B/5/7/8 and the `projmem11-164357` capture all did).  That
        /// is the one case this host may fall back to the wire model, and the freshness test is
        /// what keeps a genuinely quiet zone from counting as blindness.
        /// </summary>
        public bool HasSpawnYoungerThan(double nowSeconds, double seconds)
        {
            for (int i = _spawns.Count - 1; i >= 0; i--)
            {
                double age = nowSeconds - _spawns[i].SpawnSeconds;
                if (age < -2.0) continue;
                if (age <= seconds) return true;
            }
            return false;
        }

        /// <summary>Test seam: add a spawn without a memory map.  Offline checks only.</summary>
        public void Add(SpawnRec rec)
        {
            if (rec.Amount == 0) rec.Amount = 1;
            _spawns.Add(rec);
        }

        public void Clear()
        {
            _spawns.Clear();
            _cursor = default(RingCursor);
        }

        public void Prime(long head)
        {
            _cursor.Prime(head);
            _spawns.Clear();
        }

        /// <summary>Reads the ring's new records.  Returns how many were appended.</summary>
        public int Ingest(ISpawnChannel ring, double qpcFrequency, HostOptions options)
        {
            long first;
            int count;
            _cursor.Advance(ring.Head, ProjectileRing.Capacity, out first, out count);
            Dropped = _cursor.Dropped;
            if (count <= 0) return 0;

            int appended = 0;
            for (int i = 0; i < count; i++)
            {
                SpawnRec rec;
                if (!ring.TryRead(first + i, out rec)) continue;
                rec.SpawnSeconds = qpcFrequency > 0.0 ? rec.Qpc / qpcFrequency : 0.0;
                if (rec.Amount == 0) rec.Amount = 1;   // only when the wire said 0; 1 is the safe reading
                if (IsIgnored(rec, options)) { Filtered++; continue; }
                _spawns.Add(rec);
                Ingested++;
                appended++;
            }
            if (_spawns.Count > MaxSpawns)
            {
                int drop = _spawns.Count - MaxSpawns;
                _spawns.RemoveRange(0, drop);
                Filtered += drop;
            }
            return appended;
        }

        private static bool IsIgnored(SpawnRec rec, HostOptions options)
        {
            for (int i = 0; i < options.IgnoreOwners.Count; i++)
            {
                if (rec.OwnerId == options.IgnoreOwners[i]) return true;
            }
            return false;
        }

        /// <summary>Drops spawns past `--max-age`.  A record is an event, not a state.</summary>
        public void Expire(double nowSeconds, HostOptions options)
        {
            for (int i = _spawns.Count - 1; i >= 0; i--)
            {
                double age = nowSeconds - _spawns[i].SpawnSeconds;
                if (age > options.MaxAge || age < -2.0) _spawns.RemoveAt(i);
            }
        }

        /// <summary>
        /// Fills `snapshot.Threats` for this frame.  The nearest trajectories win when the cap
        /// is reached, because a threat 39 units away cannot arrive inside the horizon.
        /// </summary>
        public void Fill(DodgeSnapshot snapshot, double nowSeconds, HostOptions options)
        {
            snapshot.Threats.Clear();
            _candidates.Clear();

            float px = snapshot.Player.X;
            float py = snapshot.Player.Y;
            float cull2 = (float)(options.Cull * options.Cull);

            for (int i = 0; i < _spawns.Count; i++)
            {
                SpawnRec spawn = _spawns[i];
                double age = nowSeconds - spawn.SpawnSeconds;
                if (age < 0.0) age = 0.0;
                if (age > options.MaxAge) continue;

                float gap = GapRadians(spawn.AngleGap, options);
                int amount = spawn.Amount < 1 ? 1 : spawn.Amount;
                if (amount > 16) amount = 16;   // a malformed count must not cost a frame
                float centre = (amount - 1) * 0.5f;
                float speed = SpeedFor(spawn.OwnerType, options);

                for (int b = 0; b < amount; b++)
                {
                    float angle = spawn.Angle + gap * (b - centre);
                    float x = spawn.X + speed * (float)age * (float)Math.Cos(angle);
                    float y = spawn.Y + speed * (float)age * (float)Math.Sin(angle);
                    float dx = x - px;
                    float dy = y - py;
                    float d2 = (dx * dx) + (dy * dy);
                    if (d2 > cull2) continue;
                    _candidates.Add(new Candidate
                    {
                        Spawn = spawn,
                        Bullet = b,
                        Amount = amount,
                        Angle = angle,
                        Age = (float)age,
                        DistanceSquared = d2,
                    });
                }
            }

            _candidates.Sort(CompareByDistance);

            int cap = options.MaxThreats;
            if (_candidates.Count > cap)
            {
                Filtered += _candidates.Count - cap;
                _candidates.RemoveRange(cap, _candidates.Count - cap);
            }

            for (int i = 0; i < _candidates.Count; i++)
            {
                Trajectory t = Rent(i);
                FillTrajectory(t, _candidates[i], options);
                snapshot.Threats.Add(t);
            }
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
        /// The one measured speed law this build has: 10 u/s default, 4.8 u/s for owner type
        /// 1136 (`HANDOFF-...-DODGE.md` §3.5).  `ProjDesc.Speed` is not on the wire, so this
        /// is a per-owner-type average, not a constant of the game.
        /// </summary>
        public static float SpeedFor(int ownerType, HostOptions options)
        {
            return ownerType == options.SlowOwnerType ? (float)options.SlowSpeed : (float)options.Speed;
        }

        public static float GapRadians(float gap, HostOptions options)
        {
            return options.GapIsDegrees ? gap * ((float)Math.PI / 180.0f) : gap;
        }

        /// <summary>
        /// One threat's sampled path.  Samples start at the bullet's current age and are frozen
        /// -- not extrapolated -- past `--lifetime`, which is the solver's own
        /// "freeze past the trace, never extrapolate" rule (`DodgeSnapshot.Trajectory.Alive`).
        /// </summary>
        public static void FillTrajectory(Trajectory into, Candidate c, HostOptions options)
        {
            SpawnRec spawn = c.Spawn;
            float speed = SpeedFor(spawn.OwnerType, options);
            float cos = (float)Math.Cos(c.Angle);
            float sin = (float)Math.Sin(c.Angle);

            float liveX = spawn.X + speed * c.Age * cos;
            float liveY = spawn.Y + speed * c.Age * sin;

            int n = options.Samples;
            if (n > Trajectory.MaxSamples) n = Trajectory.MaxSamples;
            float stepSeconds = (float)(options.StepMs / 1000.0);
            float lifetime = (float)options.Lifetime;

            float lastX = liveX;
            float lastY = liveY;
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
                float x = spawn.X + speed * t * cos;
                float y = spawn.Y + speed * t * sin;
                into.Xs[s] = x;
                into.Ys[s] = y;
                into.Alive[s] = true;
                lastX = x;
                lastY = y;
            }
            // Samples past `n` must not leak from the pooled object's previous frame.
            for (int s = n; s < Trajectory.MaxSamples; s++)
            {
                into.Xs[s] = lastX;
                into.Ys[s] = lastY;
                into.Alive[s] = false;
            }

            into.Count = n;
            into.StepMs = (float)options.StepMs;
            into.LiveX = liveX;
            into.LiveY = liveY;
            into.Radius = (float)options.BulletRadius;
            into.Damage = spawn.Damage;
            into.Projectable = true;
            into.HitsPlayer = true;          // the wire cannot say otherwise; see the class comment
            into.LocalSeedDerived = false;
            into.Key = KeyOf(spawn, c.Bullet);
            into.StartTime = (int)(spawn.SpawnSeconds * 1000.0);
        }

        private static long KeyOf(SpawnRec spawn, int bullet)
        {
            long k = (uint)spawn.OwnerId;
            k = (k << 21) ^ (uint)spawn.StartId;
            k = (k << 6) ^ (uint)spawn.Index;
            k = (k << 4) ^ (uint)bullet;
            return k;
        }

        public struct Candidate
        {
            public SpawnRec Spawn;
            public int Bullet;
            public int Amount;
            public float Angle;
            public float Age;
            public float DistanceSquared;
        }
    }
}
