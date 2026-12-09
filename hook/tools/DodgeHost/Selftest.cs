// Selftest.cs -- the offline checks for the host's own half.
//
// WHAT THESE PROVE, AND WHAT THEY DO NOT.
//
// They prove the adapter: that the spawn model produces the trajectory the solver expects
// (age-anchored, fan-expanded, frozen past its assumed lifetime), that the ring cursor wraps
// and counts what it lost, that the settings that are supposed to be measurements are the
// measured values, and that the host maps a decision to a command the way the probe's two
// cells require.  They also exercise the real `DodgeSolver` on hand-built threats, so a change
// to the solver that breaks "a head-on threat produces a safe move" fails here.
//
// They do NOT prove the client.  Only a live run can say whether a straight line at 10 u/s is
// a good model of the projectile that is actually flying at the character; the solver's own
// `DodgeSnapshot` contract and the join of `ProjHit` to its spawn are the instruments for that
// question, and they live in the capture evidence, not here.

using System;
using System.Collections.Generic;
using System.Globalization;
using Drelay.Bootstrap;

namespace Drelay.DodgeHost
{
    internal static class Selftest
    {
        private static int _passed;
        private static int _failed;

        public static int Run()
        {
            _passed = 0;
            _failed = 0;
            HostOptions options = new HostOptions();
            double now = 100.0;

            Check("empty snapshot is NoThreat", () =>
            {
                DodgeSnapshot s = NewSnapshot(options, now);
                DodgeDecision d = NewSolver(options).Decide(s);
                return d.Action == DodgeAction.None && d.Reason == DodgeReason.NoThreat;
            });

            Check("a stale snapshot is Degraded", () =>
            {
                DodgeSnapshot s = NewSnapshot(options, now, stale: true);
                DodgeDecision d = NewSolver(options).Decide(s);
                return d.Action == DodgeAction.Degraded;
            });

            Check("head-on threat produces a safe move", () =>
            {
                DodgeSnapshot s = NewSnapshot(options, now);
                // Bullet spawned 8 units east 0.2 s ago, travelling west at the measured 10 u/s.
                AddLinear(s, options, 8.0f, 0.0f, (float)Math.PI, 0.2f, now);
                DodgeDecision d = NewSolver(options).Decide(s);
                if (d.Action != DodgeAction.Move) return false;
                double sep = MinSeparation(s, d.HeadingRadians, 0.5);
                double toward = Math.Abs(Math.Atan2(Math.Sin(d.HeadingRadians), Math.Cos(d.HeadingRadians)));
                bool intoTheBullet = toward < (Math.PI / 4.0);   // heading within 45 deg of due east
                return !intoTheBullet && sep > 0.5;
            });

            Check("an already-touching threat still evaluates the frame", () =>
            {
                DodgeSnapshot s = NewSnapshot(options, now);
                AddLinear(s, options, 0.1f, 0.0f, (float)Math.PI, 0.0f, now);
                DodgeDecision d = NewSolver(options).Decide(s);
                return d.Action != DodgeAction.Degraded && d.EvaluatedCount > 0;
            });

            Check("trajectory is age-anchored and 21 x 30 ms", () =>
            {
                DodgeSnapshot s = NewSnapshot(options, now);
                AddLinear(s, options, 8.0f, 0.0f, (float)Math.PI, 0.2f, now);
                Trajectory t = s.Threats[0];
                // At age 0.2 the bullet is 2.0 units west of its spawn, i.e. at (6,0).
                bool liveOk = Math.Abs(t.LiveX - 6.0f) < 0.01f && Math.Abs(t.LiveY) < 0.01f;
                bool gridOk = t.Count == 21 && Math.Abs(t.StepMs - 30.0f) < 0.001f;
                // And 300 ms later it is at (3,0), which the sample grid must carry.
                bool sampleOk = Math.Abs(t.XAt(10) - 3.0f) < 0.05f;
                return liveOk && gridOk && sampleOk;
            });

            Check("samples freeze past the assumed lifetime", () =>
            {
                HostOptions shortLife = new HostOptions { Lifetime = 2.0 };
                DodgeSnapshot s = NewSnapshot(shortLife, now);
                AddLinear(s, shortLife, 8.0f, 0.0f, (float)Math.PI, 1.9f, now);
                Trajectory t = s.Threats[0];
                int n = t.Count;
                return Math.Abs(t.Xs[n - 1] - t.Xs[n - 2]) < 1e-5f;
            });

            Check("a fan is expanded per bullet, 72 degrees apart", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                SpawnRec rec = SyntheticSpawn(10.0f, 0.0f, 0.0f, now - 0.1, o);
                rec.Amount = 5;
                rec.AngleGap = 72.0f;
                book.Add(rec);
                DodgeSnapshot s = NewSnapshot(o, now);
                book.Expire(now, o);
                book.Fill(s, now, o);
                if (s.Threats.Count != 5) return false;
                List<double> angles = new List<double>();
                for (int i = 0; i < s.Threats.Count; i++)
                {
                    Trajectory t = s.Threats[i];
                    angles.Add(Math.Atan2(t.Ys[1] - t.Ys[0], t.Xs[1] - t.Xs[0]) * (180.0 / Math.PI));
                }
                angles.Sort();
                for (int i = 0; i < angles.Count; i++)
                {
                    double expected = -144.0 + (72.0 * i);
                    if (Math.Abs(angles[i] - expected) > 0.01) return false;
                }
                return true;
            });

            Check("spawns older than --max-age are dropped", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                book.Add(SyntheticSpawn(5.0f, 0.0f, 0.0f, now - 3.0, o));
                book.Expire(now, o);
                return book.SpawnCount == 0;
            });

            Check("ring cursor wraps, counts drops, and re-primes", () =>
            {
                RingCursor c = default(RingCursor);
                c.Prime(0);
                long first;
                int count;
                c.Advance(3, 256, out first, out count);
                if (first != 0 || count != 3 || c.Dropped != 0) return false;
                c.Advance(300, 256, out first, out count);
                if (first != 44 || count != 256 || c.Dropped != 41) return false;
                c.Advance(300, 256, out first, out count);
                if (count != 0) return false;
                c.Advance(5, 256, out first, out count);   // probe restarted
                return count == 0 && c.Next == 5;
            });

            Check("the measured speed law is the configured one", () =>
            {
                HostOptions o = new HostOptions();
                return Math.Abs(ThreatBook.SpeedFor(1136, o) - 4.8f) < 1e-4f
                    && Math.Abs(ThreatBook.SpeedFor(999, o) - 10.0f) < 1e-4f;
            });

            Check("a --speed-table entry overrides the default and the slow family", () =>
            {
                HostOptions o = new HostOptions();
                o.SpeedTable = new Dictionary<int, float> { { 787, 12.4f }, { 1136, 4.4f } };
                return Math.Abs(ThreatBook.SpeedFor(787, o) - 12.4f) < 1e-4f
                    && Math.Abs(ThreatBook.SpeedFor(1136, o) - 4.4f) < 1e-4f
                    && Math.Abs(ThreatBook.SpeedFor(4242, o) - 10.0f) < 1e-4f;
            });

            Check("a hit removes exactly the bullet it names", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                SpawnRec rec = SyntheticSpawn(10.0f, 0.0f, 0.0f, now - 0.1, o);
                rec.Amount = 5;
                rec.AngleGap = 72.0f;
                rec.StartId = 500;
                book.Add(rec);
                if (!book.RemoveBullet(502)) return false;
                DodgeSnapshot s = NewSnapshot(o, now);
                book.Fill(s, now, o);
                if (s.Threats.Count != 4) return false;
                bool sawTwo = false;
                for (int i = 0; i < book.Info.Count; i++)
                {
                    if (book.Info[i].Bullet == 2) sawTwo = true;
                }
                return !sawTwo;
            });

            Check("a hit for an unknown projectile removes nothing and is unmatched", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                book.Add(SyntheticSpawn(10.0f, 0.0f, 0.0f, now - 0.1, o));
                if (book.RemoveBullet(777777)) return false;
                HitRec hit = default(HitRec);
                hit.ProjectileId = 777777;
                ThreatBook.HitReport r;
                bool matched = book.TryDescribeHit(hit, 0.0f, 0.0f, o, out r);
                return !matched && !r.Matched;
            });

            Check("the hit ring's records are converted and applied", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                SpawnRec rec = SyntheticSpawn(5.0f, 0.0f, (float)Math.PI, now - 0.2, o);
                rec.StartId = 9000;
                book.Add(rec);
                FakeHitRing ring = new FakeHitRing();
                HitRec hit = default(HitRec);
                hit.Qpc = 5_000_000;             // 5 s at a 1 MHz clock
                hit.ProjectileId = 9000;
                hit.ObjectId = 42;
                ring.Add(hit);
                book.PrimeHits(0);
                int applied = book.IngestHits(ring, 1_000_000.0);
                DodgeSnapshot s = NewSnapshot(o, now);
                book.Fill(s, now, o);
                return applied == 1 && s.Threats.Count == 0 && book.HitsApplied == 1
                    && book.NewHits.Count == 1
                    && Math.Abs(book.NewHits[0].HitSeconds - 5.0) < 1e-6;
            });

            Check("a hit's predicted position is where the bullet reached the player", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                SpawnRec rec = SyntheticSpawn(8.0f, 0.0f, (float)Math.PI, now - 0.8, o);
                rec.StartId = 7000;
                book.Add(rec);
                HitRec hit = default(HitRec);
                hit.ProjectileId = 7000;
                hit.HitSeconds = now;
                ThreatBook.HitReport r;
                bool ok = book.TryDescribeHit(hit, 0.0f, 0.0f, o, out r);
                return ok && Math.Abs(r.PredX) < 0.01f && Math.Abs(r.PredY) < 0.01f
                    && r.Gap < 0.01f && r.Bullet == 0 && Math.Abs(r.Age - 0.8) < 1e-3
                    && r.OwnerType == 0;
            });

            Check("a fan hit is predicted on its own bullet's line", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                SpawnRec rec = SyntheticSpawn(0.0f, 0.0f, 0.0f, now - 0.5, o);
                rec.StartId = 2000;
                rec.Amount = 2;
                rec.AngleGap = 90.0f;            // bullet 1 is +45 degrees
                book.Add(rec);
                HitRec hit = default(HitRec);
                hit.ProjectileId = 2001;
                hit.HitSeconds = now;
                ThreatBook.HitReport r;
                bool ok = book.TryDescribeHit(hit, 0.0f, 0.0f, o, out r);
                double expect = 10.0 * 0.5 * Math.Cos(Math.PI / 4.0);
                return ok && r.Bullet == 1 && Math.Abs(r.PredX - expect) < 0.02
                    && Math.Abs(r.PredY - expect) < 0.02;
            });

            Check("AngleGap is converted from degrees", () =>
            {
                HostOptions o = new HostOptions();
                return Math.Abs(ThreatBook.GapRadians(90.0f, o) - (Math.PI / 2.0)) < 1e-5
                    && Math.Abs(ThreatBook.GapRadians(90.0f, new HostOptions { GapIsDegrees = false }) - 90.0f) < 1e-5;
            });

            Check("live records become re-anchored trajectories", () =>
            {
                HostOptions o = new HostOptions();
                LiveThreatBook live = new LiveThreatBook();
                ProjMemSnapshot pm = LiveSnapshot(7, LiveRec(6.0f, 0.0f, -10.0f, 0.0f, 0x1457));
                live.Update(pm, now);
                DodgeSnapshot s = NewSnapshot(o, now);
                s.Player.X = 0.0f;
                s.Player.Y = 0.0f;
                live.Fill(s, now + 0.01, o);
                if (s.Threats.Count != 1) return false;
                Trajectory t = s.Threats[0];
                bool anchor = Math.Abs(t.LiveX - 6.0f) < 0.01f && Math.Abs(t.Ys[0]) < 0.01f;
                bool ahead = Math.Abs(t.XAt(10) - 3.0f) < 0.05f;   // 300 ms at -10 u/s
                bool key = t.Key == LiveThreatBook.KeyOf(7, 0x1457);
                return anchor && ahead && key && t.Count == 21;
            });

            Check("a live serial absent from the next snapshot is gone", () =>
            {
                HostOptions o = new HostOptions();
                LiveThreatBook live = new LiveThreatBook();
                live.Update(LiveSnapshot(7, LiveRec(6.0f, 0.0f, 0.0f, 0.0f, 9)), now);
                DodgeSnapshot s = NewSnapshot(o, now);
                live.Fill(s, now, o);
                if (s.Threats.Count != 1) return false;
                live.Update(LiveSnapshot(7), now + 0.02);
                live.Fill(s, now + 0.02, o);
                return s.Threats.Count == 0 && live.Removed == 1;
            });

            Check("a reused live serial with a jump is a new node", () =>
            {
                HostOptions o = new HostOptions();
                LiveThreatBook live = new LiveThreatBook();
                live.Update(LiveSnapshot(7, LiveRec(10.0f, 0.0f, 0.0f, 0.0f, 5)), now);
                live.Update(LiveSnapshot(7, LiveRec(-10.0f, 0.0f, 0.0f, 0.0f, 5)), now + 0.02);
                DodgeSnapshot s = NewSnapshot(o, now + 0.02);
                live.Fill(s, now + 0.02, o);
                if (s.Threats.Count != 1) return false;
                return live.Resets == 1 && Math.Abs(s.Threats[0].LiveX + 10.0f) < 0.01f
                    && Math.Abs(s.Threats[0].Xs[0] + 10.0f) < 0.01f;
            });

            Check("a zero velocity keeps the last measured one", () =>
            {
                HostOptions o = new HostOptions();
                LiveThreatBook live = new LiveThreatBook();
                live.Update(LiveSnapshot(7, LiveRec(6.0f, 0.0f, -10.0f, 0.0f, 3)), now);
                live.Update(LiveSnapshot(7, LiveRec(5.9f, 0.0f, 0.0f, 0.0f, 3)), now + 0.01);
                DodgeSnapshot s = NewSnapshot(o, now + 0.01);
                live.Fill(s, now + 0.01, o);
                if (s.Threats.Count != 1) return false;
                Trajectory t = s.Threats[0];
                return Math.Abs(t.XAt(10) - (5.9f - 3.0f)) < 0.05f;
            });

            Check("an open grid and a forward goal start the pathfinder", () =>
            {
                HostOptions o = new HostOptions();
                DodgeSnapshot s = NewSnapshot(o, now);
                s.Player.X = 100.0f;
                s.Player.Y = 100.0f;
                s.Player.Moving = true;
                s.Player.IntentValid = true;
                s.Player.IntentRadians = 0.0f;          // due east
                s.Grid = OpenGrid(100.0f, 100.0f, 64);
                DodgeSolver solver = NewSolver(o);
                solver.Decide(s);
                return solver.Path.Stats.Searches > 0
                    && solver.Path.Stats.NoGridFrames == 0
                    && solver.Path.Stats.PathsFound > 0;
            });

            Check("the pathfinder routes around a projectile on the goal ray", () =>
            {
                HostOptions o = new HostOptions();
                DodgeSnapshot s = NewSnapshot(o, now);
                s.Player.X = 100.0f;
                s.Player.Y = 100.0f;
                s.Player.Moving = true;
                s.Player.IntentValid = true;
                s.Player.IntentRadians = 0.0f;
                s.Grid = OpenGrid(100.0f, 100.0f, 64);
                // A bullet standing on the ray five units east: the only way to the goal
                // cell at x=112 is around its disc, so the path must be longer than 12.
                s.Threats.Add(StaticThreat(106.0f, 100.0f, o));
                DodgeSolver solver = NewSolver(o);
                solver.Decide(s);
                // The straight ray through the bullet's cell is dangerous at the time the
                // player would arrive there, and the route the search returns is longer than
                // the 12-unit straight line: the planner went round, not through.
                return solver.Path.Stats.PathsFound > 0
                    && solver.Path.Stats.WallCrossings == 0
                    && solver.Path.DebugThreatCount > 0
                    && solver.Path.DebugDangerAt(106.0f, 100.0f, 0.6f) > 0.5f
                    && solver.Path.Length > 12.5f;
            });

            Check("without a grid the pathfinder is honestly absent", () =>
            {
                HostOptions o = new HostOptions { GridMode = "none" };
                DodgeSnapshot s = NewSnapshot(o, now);
                s.Player.X = 100.0f;
                s.Player.Y = 100.0f;
                s.Player.Moving = true;
                s.Player.IntentValid = true;
                s.Player.IntentRadians = 0.0f;
                // `NewSnapshot` leaves `Grid` default, exactly the pre-path host.
                DodgeSolver solver = NewSolver(o);
                solver.Decide(s);
                return solver.Path.Stats.NoGridFrames > 0
                    && solver.Path.Stats.PathsFound == 0;
            });

            Check("only Move becomes a command", () =>
            {
                DodgeDecision move = default(DodgeDecision); move.Action = DodgeAction.Move;
                DodgeDecision none = default(DodgeDecision); none.Action = DodgeAction.None;
                DodgeDecision escape = default(DodgeDecision); escape.Action = DodgeAction.Escape;
                DodgeDecision degraded = default(DodgeDecision); degraded.Action = DodgeAction.Degraded;
                return DodgeLoop.ShouldSteer(move) && !DodgeLoop.ShouldSteer(none)
                    && !DodgeLoop.ShouldSteer(escape) && !DodgeLoop.ShouldSteer(degraded);
            });

            Check("the preset is a real preset", () =>
            {
                HostOptions o = new HostOptions { Preset = "assist" };
                DodgeConfig c = DodgeLoop.ConfigFor(o);
                return c.PresetName == "assist" && c.SampleCount == 21;
            });

            Check("a frozen frame counter is not death", () =>
            {
                // The live defect: `Shared.frames` is published as 0, so a host that watched it
                // aborted a healthy client.  Another monotonic counter moving must mean alive.
                Liveness l = new Liveness();
                l.Prime(0.0, 0, 0, 0);
                return l.Update(1.5, 0, 0, 100) == LivenessState.Alive
                    && l.Update(3.0, 0, 0, 200) == LivenessState.Alive
                    && l.Update(5.5, 0, 0, 300) == LivenessState.Alive;
            });

            Check("all counters frozen degrades, then aborts", () =>
            {
                Liveness l = new Liveness();
                l.Prime(0.0, 7, 7, 7);
                return l.Update(1.0, 7, 7, 7) == LivenessState.Alive
                    && l.Update(2.5, 7, 7, 7) == LivenessState.Stale
                    && l.Update(6.5, 7, 7, 7) == LivenessState.Abort;
            });

            Check("a counter moving again clears a stale verdict", () =>
            {
                Liveness l = new Liveness();
                l.Prime(0.0, 7, 7, 7);
                l.Update(2.5, 7, 7, 7);
                return l.Update(3.0, 8, 7, 7) == LivenessState.Alive;
            });

            Check("a negative wire health is unknown, not four billion HP", () =>
            {
                SharedState unknown = default(SharedState);
                unknown.Health = -11;
                SharedState alive = default(SharedState);
                alive.Health = 420;
                return DodgeLoop.HealthOf(unknown) == 0 && DodgeLoop.HealthOf(alive) == 420;
            });

            Console.WriteLine();
            Console.WriteLine("{0}/{1} PASS", _passed, _passed + _failed);
            return _failed == 0 ? 0 : 1;
        }

        private static DodgeSolver NewSolver(HostOptions options)
        {
            return new DodgeSolver(DodgeLoop.ConfigFor(options));
        }

        private static DodgeSnapshot NewSnapshot(HostOptions options, double now, bool stale = false)
        {
            DodgeSnapshot s = new DodgeSnapshot();
            s.Frame = 0;
            s.ClockMs = (float)(now * 1000.0);
            s.FrameSeconds = 1.0f / 60.0f;
            s.Stale = stale;
            s.Grid = default(CollisionWindow);

            PlayerView p = default(PlayerView);
            p.X = 0.0f;
            p.Y = 0.0f;
            p.Radius = (float)options.PlayerRadius;
            p.Health = 100.0;
            p.SpeedPerSecond = (float)options.Speed;
            p.Moving = true;
            p.IntentValid = false;
            p.Dead = false;
            p.SafeWorld = false;
            s.Player = p;
            return s;
        }

        /// <summary>Adds one wire-equivalent bullet: spawn position, heading, flight age.</summary>
        private static void AddLinear(DodgeSnapshot s, HostOptions options,
                                      float spawnX, float spawnY, float angle, float age, double now)
        {
            SpawnRec rec = SyntheticSpawn(spawnX, spawnY, angle, now - age, options);
            ThreatBook.Candidate c = default(ThreatBook.Candidate);
            c.Spawn = rec;
            c.Bullet = 0;
            c.Amount = 1;
            c.Angle = angle;
            c.Age = age;
            Trajectory t = new Trajectory();
            ThreatBook.FillTrajectory(t, c, options);
            s.Threats.Add(t);
        }

        /// <summary>A snapshot shaped like the probe publishes it; the record order is the
        /// probe's (count records, then the header fields the reader exposes).</summary>
        private static ProjMemSnapshot LiveSnapshot(int mt, params LiveProj[] records)
        {
            ProjMemSnapshot pm = new ProjMemSnapshot();
            pm.Magic = ProjMemBlock.MagicValue;
            pm.Version = ProjMemBlock.VersionValue;
            pm.State = 2;
            pm.Mt = mt;
            pm.Count = records.Length;
            pm.Nodes = records.Length;
            pm.Records = records;
            return pm;
        }

        private static LiveProj LiveRec(float x, float y, float vx, float vy, int serial)
        {
            LiveProj r = default(LiveProj);
            r.X = x;
            r.Y = y;
            r.Vx = vx;
            r.Vy = vy;
            r.Mt = 7;
            r.Serial = serial;
            return r;
        }

        private static CollisionWindow OpenGrid(float x, float y, int radius)
        {
            int size = 2 * radius;
            CollisionWindow grid = default(CollisionWindow);
            grid.Present = true;
            grid.OriginX = (int)x - radius;
            grid.OriginY = (int)y - radius;
            grid.Width = size;
            grid.Height = size;
            grid.Cells = new byte[size * size];
            return grid;
        }

        /// <summary>A threat that never moves: the pathfinder's danger field is constant on
        /// its cell, so a route through it cannot be mistaken for timing luck.</summary>
        private static Trajectory StaticThreat(float x, float y, HostOptions options)
        {
            Trajectory t = new Trajectory();
            for (int i = 0; i < Trajectory.MaxSamples; i++)
            {
                t.Xs[i] = x;
                t.Ys[i] = y;
                t.Alive[i] = true;
            }
            t.Count = Trajectory.MaxSamples;
            t.StepMs = (float)options.StepMs;
            t.LiveX = x;
            t.LiveY = y;
            t.Radius = (float)options.BulletRadius;
            t.Key = 12345;
            return t;
        }

        private static SpawnRec SyntheticSpawn(float x, float y, float angle, double spawnSeconds, HostOptions options)
        {
            SpawnRec rec = default(SpawnRec);
            rec.X = x;
            rec.Y = y;
            rec.Angle = angle;
            rec.AngleGap = 0.0f;
            rec.Amount = 1;
            rec.OwnerType = 0;
            rec.Index = 0;
            rec.StartId = 1;
            rec.OwnerId = 2;
            rec.SpawnSeconds = spawnSeconds;
            rec.Damage = 10;
            return rec;
        }

        /// <summary>
        /// The closest approach over `horizon` seconds between the player walking a straight
        /// line at the configured speed along `heading` and the threat's sampled path.  This is
        /// deliberately a different arithmetic from the solver's own test: if the solver and the
        /// check agreed because they share code, the check would prove nothing.
        /// </summary>
        private static double MinSeparation(DodgeSnapshot s, float heading, double horizon)
        {
            double speed = s.Player.SpeedPerSecond;
            double min = double.MaxValue;
            for (int i = 0; i <= 200; i++)
            {
                double t = horizon * i / 200.0;
                double px = s.Player.X + speed * t * Math.Cos(heading);
                double py = s.Player.Y + speed * t * Math.Sin(heading);
                foreach (Trajectory tr in s.Threats)
                {
                    double bx = SampleAt(tr, t, true);
                    double by = SampleAt(tr, t, false);
                    double dx = bx - px;
                    double dy = by - py;
                    double d = Math.Sqrt((dx * dx) + (dy * dy));
                    if (d < min) min = d;
                }
            }
            return min;
        }

        private static double SampleAt(Trajectory t, double seconds, bool xAxis)
        {
            double index = (seconds * 1000.0) / t.StepMs;
            if (index <= 0.0) return xAxis ? t.Xs[0] : t.Ys[0];
            if (index >= t.Count - 1) return xAxis ? t.Xs[t.Count - 1] : t.Ys[t.Count - 1];
            int i = (int)index;
            double f = index - i;
            double a = xAxis ? t.Xs[i] : t.Ys[i];
            double b = xAxis ? t.Xs[i + 1] : t.Ys[i + 1];
            return a + ((b - a) * f);
        }

        /// <summary>A hit ring in memory, so the cursor/ingest path is tested without a map.</summary>
        private sealed class FakeHitRing : IHitChannel
        {
            private readonly List<HitRec> _records = new List<HitRec>();

            public void Add(HitRec rec) => _records.Add(rec);

            public uint Magic => HitRing.MagicValue;
            public uint Pid => 0;
            public long Head => _records.Count;
            public long Hits => _records.Count;
            public long Frames => 0;
            public long Rejected => 0;

            public bool TryRead(long sequence, out HitRec rec)
            {
                if (sequence < 0 || sequence >= _records.Count)
                {
                    rec = default(HitRec);
                    return false;
                }
                rec = _records[(int)sequence];
                return true;
            }
        }

        private static void Check(string name, Func<bool> body)
        {
            string detail = "";
            bool ok;
            try
            {
                ok = body();
            }
            catch (Exception ex)
            {
                ok = false;
                detail = ex.GetType().Name + ": " + ex.Message;
            }
            if (ok) _passed++; else _failed++;
            Console.WriteLine("  {0,-58} {1}  {2}", name, ok ? "PASS" : "FAIL", detail);
        }
    }
}
