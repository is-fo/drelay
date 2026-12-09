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
//
// THE ONE THING THAT REMOVES A THREAT IS A HIT.  `ProjHit` (0x66) says the client resolved a
// hit for `StartId + bulletIndex`; `IngestHits` marks that bullet dead and `Fill` skips it, so
// the book holds no ghost for a projectile the wire has already retired.  Expiry by age is the
// only other removal -- the wire says nothing about a projectile that expires or hits a wall.
// This is the wire model's removal signal; the memory sensor's removal signal is a bullet's
// absence from the live set, which `ProjMemThreats` gets for free.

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
        private readonly List<ThreatInfo> _info = new List<ThreatInfo>();
        private readonly HashSet<int> _deadBullets = new HashSet<int>();
        private readonly List<HitRec> _newHits = new List<HitRec>();
        private RingCursor _cursor;
        private RingCursor _hitCursor;

        /// <summary>Total spawn records this host has consumed.</summary>
        public long Ingested;

        /// <summary>Records the ring overwrote before this host read them.</summary>
        public long Dropped;

        /// <summary>Records read but rejected before they became threats (owner filter, age).</summary>
        public long Filtered;

        /// <summary>The bullets the wire has reported as hits (and therefore dead).</summary>
        public long HitsApplied;

        /// <summary>Hit records the ring overwrote before this host read them.</summary>
        public long HitsDropped;

        /// <summary>The hit records read by the most recent <see cref="IngestHits"/>.</summary>
        public IReadOnlyList<HitRec> NewHits => _newHits;

        /// <summary>Per-threat metadata, parallel to the last <see cref="Fill"/> (dump-threats).</summary>
        public IReadOnlyList<ThreatInfo> Info => _info;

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
            _deadBullets.Clear();
            _newHits.Clear();
            _cursor = default(RingCursor);
            _hitCursor = default(RingCursor);
        }

        public void Prime(long head)
        {
            _cursor.Prime(head);
            _spawns.Clear();
            _deadBullets.Clear();
        }

        /// <summary>Point the hit cursor at `head` without replaying history.</summary>
        public void PrimeHits(long head)
        {
            _hitCursor.Prime(head);
        }

        /// <summary>Test seam: mark a bullet id dead without a hit ring.  Offline checks only.</summary>
        public bool RemoveBullet(int projectileId)
        {
            SpawnRec spawn;
            if (!TryFindSpawn(projectileId, out spawn)) return false;
            _deadBullets.Add(projectileId);
            return true;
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
                for (int i = 0; i < drop; i++) ForgetBullets(_spawns[i]);
                _spawns.RemoveRange(0, drop);
                Filtered += drop;
            }
            return appended;
        }

        /// <summary>
        /// Reads the hit ring's new records and marks the named bullets dead.  A hit is the
        /// only removal evidence the wire carries, so this is what stops the wire model dodging
        /// the ghost of a bullet that already hit, expired or hit a wall an hour of frames ago.
        /// Returns how many bullets were newly marked dead (a hit whose spawn has aged out
        /// removes nothing); `NewHits` holds every record read for the caller's log.
        /// </summary>
        public int IngestHits(IHitChannel ring, double qpcFrequency)
        {
            _newHits.Clear();
            if (ring == null) return 0;
            long first;
            int count;
            _hitCursor.Advance(ring.Head, HitRing.Capacity, out first, out count);
            HitsDropped = _hitCursor.Dropped;
            if (count <= 0) return 0;

            int applied = 0;
            for (int i = 0; i < count; i++)
            {
                HitRec hit;
                if (!ring.TryRead(first + i, out hit)) continue;
                hit.HitSeconds = qpcFrequency > 0.0 ? hit.Qpc / qpcFrequency : 0.0;
                _newHits.Add(hit);
                if (RemoveBullet(hit.ProjectileId))
                {
                    HitsApplied++;
                    applied++;
                }
            }
            return applied;
        }

        /// <summary>
        /// Finds the spawn a `ProjectileId` belongs to.  The wire's id is `StartId + i` for
        /// bullet `i` of a fan (`Entity.cs:1918`), so the match is a range, not equality.  The
        /// newest matching spawn wins: ids are reused after a long enough run.
        /// </summary>
        public bool TryFindSpawn(int projectileId, out SpawnRec spawn)
        {
            for (int i = _spawns.Count - 1; i >= 0; i--)
            {
                SpawnRec s = _spawns[i];
                int amount = s.Amount < 1 ? 1 : s.Amount;
                if (projectileId >= s.StartId && projectileId < s.StartId + amount)
                {
                    spawn = s;
                    return true;
                }
            }
            spawn = default(SpawnRec);
            return false;
        }

        /// <summary>
        /// Turns one hit into the numbers the operator asked for: where the host believed the
        /// bullet was at the hit instant, and where the player (and therefore the collision)
        /// actually was.  `matched` is false when the spawn is no longer in the book, which is
        /// itself a measurement (a hit older than `--max-age`).
        /// </summary>
        public bool TryDescribeHit(HitRec hit, float playerX, float playerY, HostOptions options,
                                   out HitReport report)
        {
            report = default(HitReport);
            report.ProjectileId = hit.ProjectileId;
            report.ObjectId = hit.ObjectId;
            report.PlayerProj = hit.PlayerProj;
            report.PlayerX = playerX;
            report.PlayerY = playerY;

            SpawnRec spawn;
            if (!TryFindSpawn(hit.ProjectileId, out spawn))
            {
                // The spawn has already aged out of the book; the hit is a real event we can
                // no longer place.  The caller logs it as unmatched rather than guessing.
                return false;
            }

            int amount = spawn.Amount < 1 ? 1 : spawn.Amount;
            int bullet = hit.ProjectileId - spawn.StartId;
            float gapRadians = GapRadians(spawn.AngleGap, options);
            float centre = (amount - 1) * 0.5f;
            float angle = spawn.Angle + gapRadians * (bullet - centre);
            float speed = SpeedFor(spawn.OwnerType, options);
            double age = hit.HitSeconds - spawn.SpawnSeconds;
            if (age < 0.0) age = 0.0;

            float predX = spawn.X + speed * (float)age * (float)Math.Cos(angle);
            float predY = spawn.Y + speed * (float)age * (float)Math.Sin(angle);

            report.Matched = true;
            report.OwnerId = spawn.OwnerId;
            report.OwnerType = spawn.OwnerType;
            report.StartId = spawn.StartId;
            report.Index = spawn.Index;
            report.Amount = amount;
            report.Bullet = bullet;
            report.Angle = angle;
            report.Speed = speed;
            report.Age = age;
            report.PredX = predX;
            report.PredY = predY;
            report.SpawnX = spawn.X;
            report.SpawnY = spawn.Y;
            report.Gap = (float)Math.Sqrt(
                ((predX - playerX) * (predX - playerX)) + ((predY - playerY) * (predY - playerY)));
            return true;
        }

        /// <summary>Drops spawns past `--max-age`.  A record is an event, not a state.</summary>
        public void Expire(double nowSeconds, HostOptions options)
        {
            for (int i = _spawns.Count - 1; i >= 0; i--)
            {
                double age = nowSeconds - _spawns[i].SpawnSeconds;
                if (age > options.MaxAge || age < -2.0)
                {
                    ForgetBullets(_spawns[i]);
                    _spawns.RemoveAt(i);
                }
            }
        }

        /// <summary>Drops the dead flags of a spawn that is leaving the book, so the set is bounded.</summary>
        private void ForgetBullets(SpawnRec spawn)
        {
            int amount = spawn.Amount < 1 ? 1 : spawn.Amount;
            for (int b = 0; b < amount; b++) _deadBullets.Remove(spawn.StartId + b);
        }

        private static bool IsIgnored(SpawnRec rec, HostOptions options)
        {
            for (int i = 0; i < options.IgnoreOwners.Count; i++)
            {
                if (rec.OwnerId == options.IgnoreOwners[i]) return true;
            }
            return false;
        }

        /// <summary>
        /// Fills `snapshot.Threats` for this frame.  The nearest trajectories win when the cap
        /// is reached, because a threat 39 units away cannot arrive inside the horizon.
        /// </summary>
        public void Fill(DodgeSnapshot snapshot, double nowSeconds, HostOptions options)
        {
            snapshot.Threats.Clear();
            _candidates.Clear();
            _info.Clear();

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
                    if (_deadBullets.Contains(spawn.StartId + b)) continue;   // the wire said it hit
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
                _info.Add(Describe(t, _candidates[i], px, py));
            }
        }

        /// <summary>The per-threat facts a `--dump-threats` run needs and a `Trajectory` must not carry.</summary>
        private static ThreatInfo Describe(Trajectory t, Candidate c, float px, float py)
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
            ThreatInfo info = default(ThreatInfo);
            info.Key = t.Key;
            info.Source = SourceWire;
            info.OwnerId = c.Spawn.OwnerId;
            info.OwnerType = c.Spawn.OwnerType;
            info.StartId = c.Spawn.StartId;
            info.Index = c.Spawn.Index;
            info.Bullet = c.Bullet;
            info.Amount = c.Amount;
            info.Age = c.Age;
            info.LiveX = t.LiveX;
            info.LiveY = t.LiveY;
            info.ToPlayer = (float)Math.Sqrt((liveDx * liveDx) + (liveDy * liveDy));
            info.MinDistance = min2 == float.MaxValue ? info.ToPlayer : (float)Math.Sqrt(min2);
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

        /// <summary>
        /// The measured speed law.  `--speed-table` (owner type -> u/s) wins when it has the
        /// type, because it is measured per family; then the one calibrated slow family
        /// (type 1136, `HANDOFF-...-DODGE.md` §3.5); then the 10 u/s default.  `ProjDesc.Speed`
        /// is not on the wire, so every one of these is an average over observed flights.  This
        /// is the WIRE model's law only: the memory sensor carries a measured velocity per
        /// bullet and never consults it.
        /// </summary>
        public static float SpeedFor(int ownerType, HostOptions options)
        {
            if (options.SpeedTable != null)
            {
                float measured;
                if (options.SpeedTable.TryGetValue(ownerType, out measured) && measured > 0.0f)
                {
                    return measured;
                }
            }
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

        /// <summary>What `--dump-threats` prints for one trajectory in one decision.</summary>
        public const int SourceWire = 0;
        public const int SourceLive = 1;

        public struct ThreatInfo
        {
            public long Key;
            public int Source;          // SourceWire or SourceLive
            public int Serial;          // drelayProjMem node serial (live only)
            public float Vx;            // measured velocity, u/s (live only)
            public float Vy;
            public int OwnerId;
            public int OwnerType;
            public int StartId;
            public int Index;
            public int Bullet;
            public int Amount;
            public float Age;
            public float LiveX;
            public float LiveY;
            public float ToPlayer;
            public float MinDistance;
        }

        /// <summary>One hit resolved against the book: predicted vs. actual at the hit.</summary>
        public struct HitReport
        {
            public bool Matched;
            public int ProjectileId;
            public int ObjectId;
            public int PlayerProj;
            public int OwnerId;
            public int OwnerType;
            public int StartId;
            public int Index;
            public int Bullet;
            public int Amount;
            public float SpawnX;
            public float SpawnY;
            public float Angle;
            public float Speed;
            public double Age;
            public float PredX;
            public float PredY;
            public float PlayerX;
            public float PlayerY;
            public float Gap;
        }
    }
}
