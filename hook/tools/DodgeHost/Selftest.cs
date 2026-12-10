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
                for (int i = 0; i < book.Info.Count; i++)
                {
                    if (book.Info[i].Bullet == 2) return false;
                }
                return true;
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
                    && r.Gap < 0.01f && r.Bullet == 0 && Math.Abs(r.Age - 0.8) < 1e-3;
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

            Check("a negative wire health is unknown, not four billion HP", () =>
            {
                SharedState unknown = default(SharedState);
                unknown.Health = -11;
                SharedState alive = default(SharedState);
                alive.Health = 420;
                return DodgeLoop.HealthOf(unknown) == 0 && DodgeLoop.HealthOf(alive) == 420;
            });

            Check("AngleGap is converted from degrees", () =>
            {
                HostOptions o = new HostOptions();
                return Math.Abs(ThreatBook.GapRadians(90.0f, o) - (Math.PI / 2.0)) < 1e-5
                    && Math.Abs(ThreatBook.GapRadians(90.0f, new HostOptions { GapIsDegrees = false }) - 90.0f) < 1e-5;
            });

            Check("only Move and a StandStops stand become commands", () =>
            {
                DodgeDecision move = default(DodgeDecision); move.Action = DodgeAction.Move;
                DodgeDecision none = default(DodgeDecision); none.Action = DodgeAction.None;
                DodgeDecision stand = default(DodgeDecision);
                stand.Action = DodgeAction.None;
                stand.Reason = DodgeReason.StandSafe;
                DodgeDecision escape = default(DodgeDecision); escape.Action = DodgeAction.Escape;
                DodgeDecision degraded = default(DodgeDecision); degraded.Action = DodgeAction.Degraded;
                return DodgeLoop.ShouldSteer(move) && !DodgeLoop.ShouldSteer(none)
                    && !DodgeLoop.ShouldSteer(escape) && !DodgeLoop.ShouldSteer(degraded)
                    // `stand` is a Stop only when the preset says so -- balanced/evasive do,
                    // assist does not (the "never take the wheel" policy).
                    && DodgeLoop.ShouldStop(stand, true)
                    && !DodgeLoop.ShouldStop(stand, false)
                    && !DodgeLoop.ShouldStop(none, true)
                    && !DodgeLoop.ShouldStop(move, true);
            });

            Check("the preset is a real preset", () =>
            {
                HostOptions o = new HostOptions { Preset = "assist" };
                DodgeConfig c = DodgeLoop.ConfigFor(o);
                return c.PresetName == "assist" && c.SampleCount == 21;
            });

            Check("--direction-lean scales intent and goal, and nothing else", () =>
            {
                DodgeConfig plain = DodgeLoop.ConfigFor(new HostOptions { Preset = "balanced" });
                DodgeConfig lean = DodgeLoop.ConfigFor(new HostOptions { Preset = "balanced", DirectionLean = 2.0 });
                // A preset's own direction terms are what is multiplied, so the check is a ratio
                // and not a constant: `assist` leans differently and must lean by the same rule.
                DodgeConfig assist = DodgeLoop.ConfigFor(new HostOptions { Preset = "assist", DirectionLean = 2.0 });
                DodgeConfig assistPlain = DodgeLoop.ConfigFor(new HostOptions { Preset = "assist" });
                return Math.Abs(lean.WeightIntent - (plain.WeightIntent * 2.0f)) < 1e-4
                    && Math.Abs(lean.WeightGoal - (plain.WeightGoal * 2.0f)) < 1e-4
                    && Math.Abs(assist.WeightIntent - (assistPlain.WeightIntent * 2.0f)) < 1e-4
                    && Math.Abs(assist.WeightGoal - (assistPlain.WeightGoal * 2.0f)) < 1e-4
                    // The safety and continuity terms are the experiment's control, so they must
                    // not move -- a lean that also softened admission's neighbours would be a
                    // different test wearing this one's name.
                    && lean.WeightResolve == plain.WeightResolve
                    && lean.WeightClearance == plain.WeightClearance
                    && lean.WeightDurability == plain.WeightDurability
                    && lean.WeightHeading == plain.WeightHeading
                    && lean.WeightPath == plain.WeightPath
                    && lean.WeightLateral == plain.WeightLateral
                    && lean.WeightMove == plain.WeightMove;
            });

            Check("--direction-lean parses, and 0 is a legal off position", () =>
            {
                string err;
                HostOptions lean = HostOptions.Parse(new[] { "live", "--direction-lean", "2.5" }, out err);
                bool leanOk = err == null && Math.Abs(lean.DirectionLean - 2.5) < 1e-9;
                HostOptions off = HostOptions.Parse(new[] { "live", "--direction-lean", "0" }, out err);
                bool offOk = err == null && off.DirectionLean == 0.0;
                DodgeConfig offConfig = DodgeLoop.ConfigFor(off);
                HostOptions tooBig = HostOptions.Parse(new[] { "live", "--direction-lean", "11" }, out err);
                return leanOk && offOk && tooBig != null && err != null
                    && offConfig.WeightIntent == 0.0f && offConfig.WeightGoal == 0.0f;
            });

            Check("the held-direction metric is in degrees and wraps at 180", () =>
            {
                // The lean's outcome metric, asserted on the two ways it can lie: units and the
                // wrap. `-3.1` against `+3.1` is 4.77 degrees apart, not 355.23.
                double close = DodgeLoop.HeldDirectionDegrees(0.10f, -0.10f);
                double wrap = DodgeLoop.HeldDirectionDegrees(-3.1f, 3.1f);
                double half = DodgeLoop.HeldDirectionDegrees((float)Math.PI, 0.0f);
                return Math.Abs(close - (0.20 * 180.0 / Math.PI)) < 0.01
                    && wrap > 4.0 && wrap < 5.5
                    && Math.Abs(half - 180.0) < 0.01;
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

            Check("the walk's own counter keeps a quiet client alive", () =>
            {
                // moveSeq/send/recv all frozen (standing still, nothing on the wire), the
                // memory walk still publishing every tick: the dodge must keep deciding.
                Liveness l = new Liveness();
                l.Prime(0.0, 7, 7, 7, 100);
                bool alive = l.Update(1.0, 7, 7, 7, 152) == LivenessState.Alive
                          && l.Update(2.5, 7, 7, 7, 230) == LivenessState.Alive
                          && l.Update(6.5, 7, 7, 7, 440) == LivenessState.Alive;
                // And a host without the block (0) must not be kept alive by a constant.
                Liveness noWalk = new Liveness();
                noWalk.Prime(0.0, 7, 7, 7, 0);
                bool stale = noWalk.Update(2.5, 7, 7, 7, 0) == LivenessState.Stale;
                return alive && stale;
            });

            Check("a blind walk falls back to the wire only when the wire is live", () =>
            {
                const double need = DodgeLoop.BlindSeconds;
                return DodgeLoop.WalkIsBlind(true, 0, need + 0.5, true, need)
                    // not long enough, a quiet zone (no fresh spawns), the walk has bullets, or
                    // the walk is not armed: none of these is blindness.
                    && !DodgeLoop.WalkIsBlind(true, 0, need - 0.5, true, need)
                    && !DodgeLoop.WalkIsBlind(true, 0, need + 5.0, false, need)
                    && !DodgeLoop.WalkIsBlind(true, 3, need + 5.0, true, need)
                    && !DodgeLoop.WalkIsBlind(false, 0, need + 5.0, true, need);
            });

            Check("the ring can say whether a spawn is fresh", () =>
            {
                HostOptions o = new HostOptions();
                ThreatBook book = new ThreatBook();
                book.Add(SyntheticSpawn(5.0f, 0.0f, 0.0f, now - 0.5, o));
                return book.HasSpawnYoungerThan(now, 1.5)
                    && !book.HasSpawnYoungerThan(now, 0.2);
            });


            Check("the position is the live one when the walk read it", () =>
            {
                ProjMemSnapshot snap = LiveSnapshot(3, 0, 0);
                snap.PlayerX = 100.0f;
                snap.PlayerY = 200.0f;
                snap.PlayerOk = 1;
                SharedState st = default(SharedState);
                st.PlayerX = 1.0f;
                st.PlayerY = 2.0f;
                float px, py;
                bool live = DodgeLoop.PreferLivePosition(snap, st, out px, out py);
                // And a failed read falls back to the wire position rather than to (0,0).
                ProjMemSnapshot bad = LiveSnapshot(3, 0, 0);
                bad.PlayerX = 0.0f;
                bad.PlayerY = 0.0f;
                bad.PlayerOk = 0;
                float wx, wy;
                bool wire = DodgeLoop.PreferLivePosition(bad, st, out wx, out wy);
                return live && !wire
                    && Math.Abs(px - 100.0f) < 1e-4f && Math.Abs(py - 200.0f) < 1e-4f
                    && Math.Abs(wx - 1.0f) < 1e-4f && Math.Abs(wy - 2.0f) < 1e-4f;
            });

            Check("a live bullet keeps its observed position and measured velocity", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(3, 0, 1);   // armed, zone 3
                snap.Records[0] = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x1457);
                int n = live.Fill(s, snap, o);
                if (n != 1 || s.Threats.Count != 1) return false;
                Trajectory t = s.Threats[0];
                // t = 0 is the live position; 300 ms at -10 u/s is 3 units west.
                return Math.Abs(t.LiveX - 5.0f) < 0.001f
                    && Math.Abs(t.LiveY) < 0.001f
                    && Math.Abs(t.XAt(10) - 2.0f) < 0.05f
                    && t.Count == 21
                    && Math.Abs(t.StepMs - 30.0f) < 0.001f
                    && live.Frozen == 0;
            });

            Check("the field read's radius and damage reach the trajectory", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(3, 0, 1);
                LiveProj r = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x1459);
                r.Radius = 1.5f;      // Desc.Size 7.5 * 0.2: bigger than --bullet-radius
                r.Size = 7.5f;
                r.Damage = 30;
                r.Owner = 16u | 32u | 1u;   // field read valid, ownership pair valid, HitsPlayer
                snap.Records[0] = r;
                int n = live.Fill(s, snap, o);
                if (n != 1) return false;
                Trajectory t = s.Threats[0];
                return Math.Abs(t.Radius - 1.5f) < 1e-5f
                    && Math.Abs(t.Damage - 30.0f) < 1e-5f
                    && live.WithRadius == 1 && live.WithDamage == 1
                    && t.HitsPlayer && !t.LocalSeedDerived;
            });

            Check("the client's own shot is excluded when the owner booleans are known", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(3, 0, 1);
                LiveProj r = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x145A);
                r.Radius = 0.5f;
                r.Owner = 16u | 32u | 2u;   // field read valid, ownership pair valid, PlayerOwned
                snap.Records[0] = r;
                int n = live.Fill(s, snap, o);
                // A version-1 record has no owner bits: it must stay a threat (the
                // conservative reading the class comment documents).
                ProjMemSnapshot v1 = LiveSnapshot(3, 0, 1);
                v1.Version = 1u;
                v1.Records[0] = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x145B);
                int n1 = new ProjMemThreats().Fill(NewSnapshot(o, now), v1, o);
                return n == 0 && live.OwnShot == 1 && n1 == 1;
            });

            Check("the own-shot exclusion does not depend on the radius/damage read", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(3, 0, 1);
                LiveProj r = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x145D);
                // Ownership pair valid (bit5) but the radius/damage read is NOT (bit4
                // clear): a build whose `ProjDesc` layout does not validate must still
                // stop treating the player's own shots as threats.
                r.Owner = 32u | 2u;
                snap.Records[0] = r;
                int n = live.Fill(s, snap, o);
                return n == 0 && live.OwnShot == 1 && s.Threats.Count == 0;
            });

            Check("a locally-rolled seed is excluded like the old sampler did", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(3, 0, 1);
                LiveProj r = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x145C);
                r.Owner = 16u | 32u | 1u | 8u;   // ownership valid, HitsPlayer AND LocalSeedDerived
                snap.Records[0] = r;
                int n = live.Fill(s, snap, o);
                return n == 0 && live.OwnShot == 1;
            });

            Check("a lifetime value trims the tail, and never extends it", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                Trajectory shortLife = new Trajectory();
                live.FillTrajectory(shortLife, new ProjMemThreats.Candidate
                {
                    X = 5.0f, Y = 0.0f, Vx = -10.0f, Vy = 0.0f, Serial = 5, Index = 0,
                    Lifetime = 0.09f,
                }, o);
                Trajectory longLife = new Trajectory();
                live.FillTrajectory(longLife, new ProjMemThreats.Candidate
                {
                    X = 5.0f, Y = 0.0f, Vx = -10.0f, Vy = 0.0f, Serial = 6, Index = 1,
                    Lifetime = 60.0f,
                }, o);
                // 30 ms steps: sample 3 is 90 ms, past the 0.09 s lifetime.
                return shortLife.Alive[2] && !shortLife.Alive[4]
                    && longLife.Alive[20];    // the option's 2 s floor still binds
            });

            Check("a record with no measured velocity is stationary, not a guess", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                // Filled directly: the admission test would (correctly) drop a stationary
                // record that is not already on the player, which is not what this checks.
                ProjMemThreats.Candidate c = new ProjMemThreats.Candidate
                {
                    X = 4.0f, Y = 1.0f, Vx = 0.0f, Vy = 0.0f, Serial = 0x1458, Index = 0,
                };
                Trajectory t = new Trajectory();
                live.FillTrajectory(t, c, o);
                for (int i = 0; i < t.Count; i++)
                {
                    if (Math.Abs(t.Xs[i] - 4.0f) > 1e-5f || Math.Abs(t.Ys[i] - 1.0f) > 1e-5f) return false;
                }
                // A stationary trace has no direction to project along: the old sampler's
                // linearity gate must say so rather than let a blind tail invent a lane.
                return live.Frozen == 1 && t.Alive[0] && !t.Projectable;
            });

            Check("a moving record is projectable and a stationary one is not", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                Trajectory straight = new Trajectory();
                live.FillTrajectory(straight, new ProjMemThreats.Candidate
                {
                    X = 5.0f, Y = 0.0f, Vx = -10.0f, Vy = 0.0f, Serial = 1, Index = 0,
                }, o);
                Trajectory still = new Trajectory();
                live.FillTrajectory(still, new ProjMemThreats.Candidate
                {
                    X = 5.0f, Y = 0.0f, Vx = 0.0f, Vy = 0.0f, Serial = 2, Index = 1,
                }, o);
                return straight.Projectable && !still.Projectable;
            });

            Check("CouldReach admits a crossing bullet and refuses a passing one", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                Trajectory crossing = new Trajectory();
                live.FillTrajectory(crossing, new ProjMemThreats.Candidate
                {
                    X = 5.0f, Y = 0.0f, Vx = -10.0f, Vy = 0.0f, Serial = 3, Index = 0,
                }, o);
                Trajectory passing = new Trajectory();
                live.FillTrajectory(passing, new ProjMemThreats.Candidate
                {
                    X = 5.0f, Y = 3.0f, Vx = -10.0f, Vy = 0.0f, Serial = 4, Index = 1,
                }, o);
                float pr = (float)o.PlayerRadius;
                return ProjMemThreats.CouldReach(crossing, 0.0f, 0.0f, pr)
                    && !ProjMemThreats.CouldReach(passing, 0.0f, 0.0f, pr);
            });

            Check("the speed is measured from consecutive positions", () =>
            {
                PlayerMotion m = new PlayerMotion();
                m.Update(0.0f, 0.0f, 0.05f, 1.0f);       // primes; no measurement yet
                bool primed = Math.Abs(m.Speed - PlayerMotion.NominalSpeed) < 1e-4f;
                m.Update(0.5f, 0.0f, 0.05f, 1.0f);       // 0.5 u in 50 ms = 10 u/s
                return primed && Math.Abs(m.Speed - 10.0f) < 0.01f
                    && m.CourseValid && Math.Abs(m.CourseRadians) < 1e-5f
                    && m.ObservedFrames == 1;
            });

            Check("a slowed step is divided by the multiplier the actuator wrote", () =>
            {
                PlayerMotion m = new PlayerMotion();
                m.Update(0.0f, 0.0f, 0.05f, 0.7f);
                m.Update(0.35f, 0.0f, 0.05f, 0.7f);      // 0.35 u at 0.7x = 10 u/s
                return Math.Abs(m.Speed - 10.0f) < 0.01f;
            });

            Check("a blocked frame keeps the speed and holds the course six frames", () =>
            {
                PlayerMotion m = new PlayerMotion();
                m.Update(0.0f, 0.0f, 0.05f, 1.0f);
                m.Update(0.5f, 0.0f, 0.05f, 1.0f);       // 10 u/s, course 0
                float speed = m.Speed;
                bool blockedCounted = false;
                for (int i = 0; i < PlayerMotion.CourseHoldFrames; i++)
                {
                    m.Update(0.5f, 0.0f, 0.05f, 1.0f);   // pinned
                }
                blockedCounted = m.BlockedFrames == PlayerMotion.CourseHoldFrames;
                bool held = m.CourseValid;
                m.Update(0.5f, 0.0f, 0.05f, 1.0f);       // seventh frame: course expires
                return blockedCounted && held && !m.CourseValid
                    && Math.Abs(m.Speed - speed) < 1e-5f;
            });

            Check("intent is normalized into the world frame", () =>
            {
                float a = DodgeLoop.Normalize((float)(Math.PI + 0.1));
                float b = DodgeLoop.Normalize((float)(-Math.PI - 0.1));
                return Math.Abs(a - (float)(-Math.PI + 0.1)) < 1e-4f
                    && Math.Abs(b - (float)(Math.PI - 0.1)) < 1e-4f
                    && Math.Abs(DodgeLoop.Normalize(0.5f) - 0.5f) < 1e-6f;
            });

            Check("the command is the mirror of the intent conversion", () =>
            {
                // world + rotation on the way out, intent - rotation on the way in: the client
                // walks `MoveAngle - WorldRotation`, so the two must round-trip.
                float world = 0.7f;
                float rotation = 0.25f;
                float command = DodgeLoop.CommandHeading(world, rotation);
                float readBack = DodgeLoop.Normalize(command - rotation);
                return Math.Abs(command - (world + rotation)) < 1e-5f
                    && Math.Abs(readBack - world) < 1e-5f
                    && Math.Abs(DodgeLoop.CommandHeading(world, 0.0) - world) < 1e-6f;
            });

            Check("the key is (zone, serial), so two zones cannot collide", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot one = LiveSnapshot(3, 0, 1);
                one.Records[0] = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x1457);
                live.Fill(s, one, o);
                long first = s.Threats[0].Key;
                ProjMemSnapshot two = LiveSnapshot(4, 0, 1);
                two.Records[0] = Live(5.0f, 0.0f, -10.0f, 0.0f, 0x1457);
                live.Fill(s, two, o);
                long second = s.Threats[0].Key;
                return first == ProjMemThreats.KeyOf(3, 0x1457, 0)
                    && second == ProjMemThreats.KeyOf(4, 0x1457, 0)
                    && first != second
                    && live.ZoneChanges == 2;
            });

            Check("the cull and the cap keep the nearest bullets", () =>
            {
                HostOptions o = new HostOptions { Cull = 12.0, MaxThreats = 1 };
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(1, 0, 3);
                snap.Records[0] = Live(20.0f, 0.0f, 0.0f, 0.0f, 11);   // outside the cull
                snap.Records[1] = Live(2.0f, 0.0f, 0.0f, 0.0f, 12);    // nearest
                snap.Records[2] = Live(9.0f, 0.0f, 0.0f, 0.0f, 13);    // inside, capped away
                live.Fill(s, snap, o);
                return s.Threats.Count == 1
                    && Math.Abs(s.Threats[0].LiveX - 2.0f) < 0.001f
                    && live.Culled == 1
                    && live.Dropped == 1;
            });

            Check("a live head-on bullet produces a safe move", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(2, 0, 1);
                snap.Records[0] = Live(6.0f, 0.0f, -10.0f, 0.0f, 0x1457);
                live.Fill(s, snap, o);
                DodgeDecision d = NewSolver(o).Decide(s);
                if (d.Action != DodgeAction.Move) return false;
                double sep = MinSeparation(s, d.HeadingRadians, 0.5);
                double toward = Math.Abs(Math.Atan2(Math.Sin(d.HeadingRadians), Math.Cos(d.HeadingRadians)));
                return toward >= (Math.PI / 4.0) && sep > 0.5;
            });

            Check("an armed walk with no bullets publishes no threats", () =>
            {
                HostOptions o = new HostOptions();
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(2, 0, 0);
                int n = live.Fill(s, snap, o);
                return n == 0 && s.Threats.Count == 0 && live.Armed && live.Records == 0;
            });

            // ---------------------------------------------------------------------------------
            // The 2026-12-10 disc/path tuning: a tracking margin, a motion-aware threat gate,
            // and a disc for a bullet whose own radius has not been read yet.
            // ---------------------------------------------------------------------------------

            Check("the disc margin is the player radius plus --disc-margin", () =>
            {
                HostOptions o = new HostOptions { PlayerRadius = 0.25, DiscMargin = 0.15 };
                HostOptions none = new HostOptions { PlayerRadius = 0.25, DiscMargin = 0.0 };
                return Math.Abs(DodgeLoop.PlayerRadiusFor(o) - 0.40) < 1e-9
                    && Math.Abs(DodgeLoop.PlayerRadiusFor(none) - 0.25) < 1e-9;
            });

            Check("a walking player on a collision course opens the threat gate", () =>
            {
                // The bullet crosses (2.5, 0) at t = 0.3 s; the player walks +x at 8 u/s and is
                // at (2.4, 0) at that instant. The bullet's path never comes near the player's
                // CURRENT position (2.5 u away), which is the only thing the old gate asked.
                HostOptions o = new HostOptions { PlayerRadius = 0.25, DiscMargin = 0.0 };
                DodgeSnapshot walking = NewSnapshot(o, now);
                walking.Player.SpeedPerSecond = 8.0f;
                walking.Player.CourseValid = true;
                walking.Player.CourseRadians = 0.0f;
                AddLiveLine(walking, 2.5f, -3.0f, 0.0f, 10.0f, 0.18f);
                DodgeDecision w = NewSolver(o).Decide(walking);

                DodgeSnapshot standing = NewSnapshot(o, now);
                standing.Player.SpeedPerSecond = 8.0f;
                standing.Player.CourseValid = false;
                AddLiveLine(standing, 2.5f, -3.0f, 0.0f, 10.0f, 0.18f);
                DodgeDecision st = NewSolver(o).Decide(standing);

                return w.Reason != DodgeReason.NoThreat && w.EvaluatedCount > 0
                    && st.Reason == DodgeReason.NoThreat;
            });

            Check("a bullet passing ahead of a walking player is not a collision course", () =>
            {
                // Same crossing line x = 2.5, but the bullet is already 1 u along it and moving
                // away: the closest the two bodies ever come is ~2.5 u. The gate must stay shut
                // so walking next to a passing volley does not evaluate every frame.
                HostOptions o = new HostOptions { PlayerRadius = 0.25, DiscMargin = 0.0 };
                DodgeSnapshot s = NewSnapshot(o, now);
                s.Player.SpeedPerSecond = 8.0f;
                s.Player.CourseValid = true;
                s.Player.CourseRadians = 0.0f;
                AddLiveLine(s, 2.5f, 1.0f, 0.0f, 10.0f, 0.18f);
                DodgeDecision d = NewSolver(o).Decide(s);
                return d.Reason == DodgeReason.NoThreat;
            });

            Check("the margin refuses a plan that only clears the client's disc", () =>
            {
                // The bullet passes 0.50 u to the player's side. The client's disc is
                // 0.25 + 0.18 = 0.43, so with no margin standing is durably safe; with a 0.20
                // margin the same stand is inside the test disc and the solver must move.
                HostOptions plain = new HostOptions { PlayerRadius = 0.25, DiscMargin = 0.0 };
                DodgeSnapshot s0 = NewSnapshot(plain, now);
                s0.Player.Radius = (float)DodgeLoop.PlayerRadiusFor(plain);
                AddLiveLine(s0, 0.50f, -1.0f, 0.0f, 10.0f, 0.18f);
                DodgeDecision d0 = NewSolver(plain).Decide(s0);

                HostOptions margined = new HostOptions { PlayerRadius = 0.25, DiscMargin = 0.20 };
                DodgeSnapshot s1 = NewSnapshot(margined, now);
                s1.Player.Radius = (float)DodgeLoop.PlayerRadiusFor(margined);
                AddLiveLine(s1, 0.50f, -1.0f, 0.0f, 10.0f, 0.18f);
                DodgeDecision d1 = NewSolver(margined).Decide(s1);

                return d0.Reason == DodgeReason.StandSafe && d0.Action == DodgeAction.None
                    && d1.Action == DodgeAction.Move && d1.AdmissibleCount > 0
                    && d0.Clearance > 0.0f;
            });

            Check("a bullet with no disc yet takes the snapshot s median disc", () =>
            {
                HostOptions o = new HostOptions { PlayerRadius = 0.25, BulletRadius = 0.16 };
                ProjMemThreats live = new ProjMemThreats();
                DodgeSnapshot s = NewSnapshot(o, now);
                ProjMemSnapshot snap = LiveSnapshot(2, 0, 3);
                snap.Records[0] = Live(3.0f, 0.0f, -10.0f, 0.0f, 11);
                snap.Records[0].Radius = 0.25f;
                snap.Records[1] = Live(3.0f, 0.2f, -10.0f, 0.0f, 12);
                snap.Records[1].Radius = 0.25f;
                snap.Records[2] = Live(3.0f, -0.2f, -10.0f, 0.0f, 13);   // no disc read yet
                live.Fill(s, snap, o);
                if (s.Threats.Count != 3) return false;
                for (int i = 0; i < s.Threats.Count; i++)
                {
                    if (Math.Abs(s.Threats[i].Radius - 0.25f) > 1e-5f) return false;
                }

                // And with no measured disc anywhere it is still the configured fallback.
                ProjMemThreats none = new ProjMemThreats();
                DodgeSnapshot s2 = NewSnapshot(o, now);
                ProjMemSnapshot bare = LiveSnapshot(2, 0, 1);
                bare.Records[0] = Live(3.0f, 0.0f, -10.0f, 0.0f, 14);
                none.Fill(s2, bare, o);
                return s2.Threats.Count == 1
                    && Math.Abs(s2.Threats[0].Radius - 0.16f) < 1e-5f;
            });

            // ---------------------------------------------------------------------------------
            // The input frame: the client walks `world = MoveAngle - WorldRotation`, and the
            // host cannot read WorldRotation on the AOT build.
            // ---------------------------------------------------------------------------------

            Check("the steer frame learns a flipped input frame", () =>
            {
                // The client walks `desired + Offset - pi`: the loop must converge to pi.
                SteerFrame frame = new SteerFrame();
                for (int i = 0; i < 400; i++)
                {
                    float course = SteerFrame.Normalize(0.7f + (float)frame.Offset - (float)Math.PI);
                    frame.Frame(true, 0.7f, false, false, 0.0f, true, course, 8.0f);
                }
                return Math.Abs(Math.Abs(frame.Offset) - Math.PI) < 0.35
                    && frame.Corrections > 0;
            });

            Check("an aligned input frame stays aligned", () =>
            {
                SteerFrame frame = new SteerFrame();
                for (int i = 0; i < 400; i++)
                {
                    float course = SteerFrame.Normalize(-1.1f + (float)frame.Offset);
                    frame.Frame(true, -1.1f, false, false, 0.0f, true, course, 8.0f);
                }
                return Math.Abs(frame.Offset) < 0.10;
            });

            Check("an idle operator's own input gives the rotation in a few frames", () =>
            {
                // While the dodge is not steering, the client's MoveAngle produced the course, so
                // one frame says exactly what the frame offset is. 0.8 rad is deliberately not a
                // half turn: this path must not be hard-coded to pi.
                SteerFrame frame = new SteerFrame();
                const float rotation = 0.8f;
                for (int i = 0; i < 40; i++)
                {
                    float course = SteerFrame.Normalize(1.0f - rotation);
                    frame.Frame(false, 0.0f, true, true, 1.0f, true, course, 8.0f);
                }
                return Math.Abs(frame.Offset - rotation) < 0.05
                    && frame.IdleSamples >= SteerFrame.MinSamples;
            });

            Check("no movement means no calibration", () =>
            {
                // A knockback-sized step is not a walk ...
                SteerFrame fast = new SteerFrame();
                for (int i = 0; i < 200; i++)
                    fast.Frame(true, 0.7f, true, true, 1.0f, true, 2.0f, 20.0f);
                if (fast.Samples != 0 || Math.Abs(fast.Offset) > 1e-9) return false;

                // ... neither is a frame whose course could not be measured ...
                SteerFrame blind = new SteerFrame();
                for (int i = 0; i < 200; i++)
                    blind.Frame(true, 0.7f, true, true, 1.0f, false, 2.0f, 8.0f);
                if (blind.Samples != 0 || Math.Abs(blind.Offset) > 1e-9) return false;

                // ... and a player who is not walking cannot say anything about the input frame.
                SteerFrame still = new SteerFrame();
                for (int i = 0; i < 200; i++)
                    still.Frame(false, 0.0f, true, false, 1.0f, true, 2.0f, 8.0f);
                return still.Samples == 0 && Math.Abs(still.Offset) < 1e-9;
            });

            Check("a rotating input frame is followed", () =>
            {
                // pi/2 for 400 frames, then 0: the offset must come back.
                SteerFrame frame = new SteerFrame();
                for (int i = 0; i < 800; i++)
                {
                    float rotation = i < 400 ? (float)(Math.PI / 2.0) : 0.0f;
                    float course = SteerFrame.Normalize(0.3f + (float)frame.Offset - rotation);
                    frame.Frame(true, 0.3f, false, false, 0.0f, true, course, 8.0f);
                }
                return Math.Abs(frame.Offset) < 0.35;
            });

            Check("a collision window with a wall makes PathPlanner detour (Found)", () =>
            {
                // The fixture is the shape a corridor has: the goal ray goes east, a wall at
                // world x=5 blocks it from y=-12..12 except a one-cell gap at y=5. The path
                // must therefore be longer than the straight line and its first waypoint must
                // point north (toward the gap), not at the goal.
                DodgeSnapshot s = NewSnapshot(options, now);
                s.Player.X = 0.0f;
                s.Player.Y = 0.0f;
                s.Player.SpeedPerSecond = 10.0f;
                s.Grid = WallGrid(0.0f, 0.0f, 5);
                PathPlanner planner = new PathPlanner(DodgeLoop.ConfigFor(options));
                planner.Plan(s, 0.0f, true, 0.16f, 0.16f, 0.4f);
                // The straight run to the ray's target is ~14 units; the only route is through
                // the gap, so a path noticeably longer than that is the detour. (The waypoint
                // sits late on the path and its heading is only a couple of degrees off the
                // goal here -- the search really does go east first, then round -- so the
                // length is the evidence, not the heading.)
                return planner.Reason == PathReason.Found
                    && planner.WaypointValid
                    && planner.Length > 15.0f
                    && planner.Stats.PathsFound == 1
                    && planner.Stats.WallCrossings == 0;
            });

            Check("the same frame with no grid is NoGrid, not 'a map with no walls'", () =>
            {
                DodgeSnapshot s = NewSnapshot(options, now);
                s.Player.X = 0.0f;
                s.Player.Y = 0.0f;
                s.Player.SpeedPerSecond = 10.0f;
                s.Grid = default(CollisionWindow);
                PathPlanner planner = new PathPlanner(DodgeLoop.ConfigFor(options));
                planner.Plan(s, 0.0f, true, 0.16f, 0.16f, 0.4f);
                return planner.Reason == PathReason.NoGrid
                    && !planner.WaypointValid
                    && planner.Stats.NoGridFrames == 1
                    && planner.Stats.PathsFound == 0;
            });

            Check("the solver's planner consumes the snapshot grid and the waypoint detours", () =>
            {
                // The end-to-end version of the two checks above: the same `DodgeSolver.Decide`
                // the live loop calls, with the grid in the snapshot. `WeightPath` can only
                // contribute if the planner found a waypoint; `WaypointHeading` different from
                // the east goal is that contribution, and `NoGrid` without the grid is the
                // honest degradation.
                DodgeSnapshot s = NewSnapshot(options, now);
                s.Player.X = 0.0f;
                s.Player.Y = 0.0f;
                s.Player.SpeedPerSecond = 10.0f;
                s.Player.Moving = true;
                s.Player.IntentValid = true;
                s.Player.IntentRadians = 0.0f;
                s.Grid = WallGrid(0.0f, 0.0f, 5);
                // A bullet coming down the y axis at the player: the frame has a real threat
                // and a real Move, exactly the shape the live loop decides on.
                AddLiveLine(s, 0.0f, 4.0f, 0.0f, -10.0f, 0.2f);
                DodgeSolver withGrid = NewSolver(options);
                DodgeDecision dWith = withGrid.Decide(s);
                bool ran = withGrid.Path.Reason == PathReason.Found
                           && withGrid.Path.Stats.PathsFound > 0
                           && withGrid.Path.WaypointValid
                           && withGrid.Path.Length > 15.0f;

                // THE PATH TERM'S OWN A/B. Same snapshot, same grid, same threat; the only
                // difference is `WeightPath`. The chosen candidate is the same (the fan and the
                // threat dominate here), so the score delta IS the path term: ~1.0 with the
                // shipped weight and 0 without. That is the proof that `WeightPath` stopped
                // being multiplied by an empty waypoint.
                DodgeConfig noPath = DodgeLoop.ConfigFor(options);
                noPath.WeightPath = 0.0f;
                DodgeSolver withoutWeight = new DodgeSolver(noPath);
                DodgeSnapshot sameFrame = NewSnapshot(options, now);
                sameFrame.Player.X = 0.0f;
                sameFrame.Player.Y = 0.0f;
                sameFrame.Player.SpeedPerSecond = 10.0f;
                sameFrame.Player.Moving = true;
                sameFrame.Player.IntentValid = true;
                sameFrame.Player.IntentRadians = 0.0f;
                sameFrame.Grid = WallGrid(0.0f, 0.0f, 5);
                AddLiveLine(sameFrame, 0.0f, 4.0f, 0.0f, -10.0f, 0.2f);
                DodgeDecision dNoPath = withoutWeight.Decide(sameFrame);

                DodgeSnapshot noGrid = NewSnapshot(options, now);
                noGrid.Player.X = 0.0f;
                noGrid.Player.Y = 0.0f;
                noGrid.Player.SpeedPerSecond = 10.0f;
                noGrid.Player.Moving = true;
                noGrid.Player.IntentValid = true;
                noGrid.Player.IntentRadians = 0.0f;
                noGrid.Grid = default(CollisionWindow);
                AddLiveLine(noGrid, 0.0f, 4.0f, 0.0f, -10.0f, 0.2f);
                DodgeSolver without = NewSolver(options);
                without.Decide(noGrid);
                return ran
                    && withGrid.Path.Reason == PathReason.Found
                    && dWith.Action == DodgeAction.Move
                    && dNoPath.Action == DodgeAction.Move
                    && Math.Abs(dWith.HeadingRadians - dNoPath.HeadingRadians) < 0.02f
                    && dWith.Score > dNoPath.Score + 0.1f
                    && without.Path.Reason == PathReason.NoGrid
                    && without.Path.Stats.NoGridFrames == 1;
            });

            Check("a window from another world generation is not live", () =>
            {
                MapGridSnapshot ok = new MapGridSnapshot();
                ok.Magic = MapGridBlock.MagicValue;
                ok.Present = 1;
                ok.Generation = 3;
                ok.WindowGeneration = 3;
                ok.Width = 8;
                ok.Height = 8;
                ok.Cells = new byte[64];
                MapGridSnapshot stale = new MapGridSnapshot();
                stale.Magic = ok.Magic;
                stale.Present = 1;
                stale.Generation = 4;
                stale.WindowGeneration = 3;
                stale.Width = 8;
                stale.Height = 8;
                stale.Cells = new byte[64];
                MapGridSnapshot absent = new MapGridSnapshot();
                absent.Magic = ok.Magic;
                absent.Present = 0;
                absent.Generation = 3;
                absent.WindowGeneration = 3;
                absent.Width = 8;
                absent.Height = 8;
                absent.Cells = new byte[64];
                return DodgeLoop.GridIsLive(ok)
                    && !DodgeLoop.GridIsLive(stale)
                    && !DodgeLoop.GridIsLive(absent)
                    && !DodgeLoop.GridIsLive(null);
            });

            Console.WriteLine();
            Console.WriteLine("{0}/{1} PASS", _passed, _passed + _failed);
            return _failed == 0 ? 0 : 1;
        }

        /// <summary>
        /// A 128x128 window centred on the player, with a vertical wall at `wallWorldX` spanning
        /// world y=-12..12 except a one-cell gap at y=5. `CollisionWindow` indexing is the game's
        /// truncating `[x,y]` convention, stored row-major `[y][x]`.
        /// </summary>
        private static CollisionWindow WallGrid(float px, float py, int wallWorldX)
        {
            const int size = 128;
            CollisionWindow g = default(CollisionWindow);
            g.Present = true;
            g.OriginX = (int)px - size / 2;
            g.OriginY = (int)py - size / 2;
            g.Width = size;
            g.Height = size;
            g.Cells = new byte[size * size];
            int wallCx = wallWorldX - g.OriginX;
            for (int wy = -12; wy <= 12; wy++)
            {
                if (wy == 5) continue;   // the gap the detour has to find
                int cy = wy - g.OriginY;
                if (cy < 0 || cy >= size) continue;
                g.Cells[(cy * size) + wallCx] = 5;
            }
            return g;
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

        /// <summary>Adds one memory-sourced bullet: observed position, measured velocity, disc.
        /// The sample grid is the live walk's (21 x 30 ms), so the solver sees exactly what a
        /// `ProjMemThreats.Fill` would have given it.</summary>
        private static void AddLiveLine(DodgeSnapshot s, float x, float y,
                                        float vx, float vy, float radius)
        {
            Trajectory t = new Trajectory();
            t.Count = Trajectory.MaxSamples;
            t.StepMs = 30.0f;
            t.Radius = radius;
            t.LiveX = x;
            t.LiveY = y;
            t.HitsPlayer = true;
            t.Projectable = true;
            for (int i = 0; i < t.Count; i++)
            {
                float tt = (i * 30.0f) / 1000.0f;
                t.Xs[i] = x + (vx * tt);
                t.Ys[i] = y + (vy * tt);
                t.Alive[i] = true;
            }
            s.Threats.Add(t);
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

        /// <summary>A `drelayProjMem` snapshot as the walk publishes it, without a mapping.</summary>
        private static ProjMemSnapshot LiveSnapshot(int zone, int mt, int count)
        {
            ProjMemSnapshot s = new ProjMemSnapshot();
            s.Magic = ProjMemBlock.MagicValue;
            s.Version = ProjMemBlock.VersionValue;
            s.State = 2;
            s.Mt = mt;
            s.Zone = zone;
            s.Count = count;
            s.Records = new LiveProj[count < 1 ? 1 : count];
            return s;
        }

        private static LiveProj Live(float x, float y, float vx, float vy, int serial)
        {
            LiveProj r = default(LiveProj);
            r.X = x;
            r.Y = y;
            r.Vx = vx;
            r.Vy = vy;
            r.Serial = serial;
            return r;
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
