// SteerFrame.cs -- the rotation between the input frame the client reads and world space.
//
// WHY THIS EXISTS, AND THE RUN THAT PROVED IT NEEDED TO.
//
// The client computes the world heading it walks in as `world = MoveAngle - WorldRotation`
// (`World.cs:12692`). The host cannot read `WorldRotation` on the AOT build (it is a class
// static, not a field reachable from `World`; see `INPUT-ACTUATION-SPEC.md` §6.3), so it has
// always commanded `MoveAngle = world`, i.e. it has assumed `WorldRotation == 0`.
//
// The 2026-12-10 `projmargin` run says that assumption can be false by half a turn. Measured
// from the dodge log alone (commanded heading against the course the live positions actually
// describe, over the steered move frames):
//
//     run                  circular mean(cmd - course)   within 30 deg
//     projfields 11:42                 -0 deg                 95 %
//     projmargin 13:14               -163 deg                  6 %
//
// and the offset that best explains the second run is a ROTATION of ~165-180 deg (alignment
// 0.41), not a reflection (0.09). So that run steered the character *away* from its own
// heading -- into the bullets -- and no amount of disc or path tuning could have helped. That
// is the "worse" the operator saw, and it is not a property of the solver.
//
// WHAT THIS CLASS DOES. It closes the loop on the only observable that matters: it knows what
// heading it asked for, it can measure the course the character actually took, and the
// difference is the frame error. It needs no offset table and no symbols, and it tracks a
// camera that rotates mid-run (which no per-build constant can).
//
// Two independent measurements feed one circular average of `R` (the input-frame rotation):
//
//   steered  while the dodge is steering and the heading has not changed for a few frames:
//            `R = Offset + (commandedHeading - course)`. The heading in force is stable by
//            construction, so the one-frame lag between "written" and "walked" cannot bias it.
//
//   idle     while the dodge is NOT steering and the operator is walking: the client's own
//            `MoveAngle` produced the course, so `R = inputAngle - course` in a single frame --
//            no lag, no accumulation, the exact answer. This is the fast path: it needs the
//            operator to walk with the dodge idle, which is the normal way into a fight.
//
// The average is circular (`atan2(sum sin, sum cos)`) and exponentially weighted, because a
// bullet-hell frame is full of knockback. The run-2 errors were a clean ~180 deg cluster plus
// two symmetric side clusters at +-90 deg (the perpendicular push): a circular average keeps
// the consistent half-turn and cancels the symmetric noise, where an arithmetic mean would
// report 0.
//
// IT ONLY EVER FEEDS THE WRITE PATH. The solver still reasons in world coordinates end to end;
// the offset is applied to the command (`cmd = world + Offset`) and mirrored on the intent
// read (`intent = inputAngle - Offset`), exactly where the fixed `--rotation` was applied.
// `--rotation N` still forces a constant; the default is auto.

using System;

namespace Drelay.DodgeHost
{
    public sealed class SteerFrame
    {
        /// <summary>Radians added to a world heading before it is written as `MoveAngle`.</summary>
        public double Offset { get; private set; }

        /// <summary>Frames whose measurement was accepted into the average.</summary>
        public long Samples { get; private set; }

        /// <summary>Of those, the ones taken while the dodge was not steering (the exact ones).</summary>
        public long IdleSamples { get; private set; }

        /// <summary>Times the published offset changed by more than two degrees.</summary>
        public long Corrections { get; private set; }

        /// <summary>The most recent measured `R`, radians.</summary>
        public float LastError { get; private set; }

        /// <summary>How concentrated the average is, 0..1 (1 = every sample agrees).</summary>
        public float Confidence { get; private set; }

        /// <summary>True once any measurement has been accepted.</summary>
        public bool HasSignal => Samples > 0;

        // Effective window of the circular average, in accepted samples. 0.97 is ~33 samples:
        // long enough to average the +-90 deg knockback clusters out, short enough that a
        // camera rotation mid-run is followed.
        public const float Decay = 0.97f;

        // Measurements before the offset is trusted. The host behaves exactly as before until
        // then (Offset == 0, or the pinned --rotation).
        public const int MinSamples = 6;

        // A heading must have been commanded for this many consecutive decisions before a
        // steered measurement is used, so the "which command produced this step" question has
        // one answer.
        public const int StableFrames = 3;

        // Frames of no steering before an idle measurement is used: the course over the frame
        // that just ended may still be the tail of the last steered step.
        public const int IdleFrames = 2;

        // The band that is the character's own walk rather than a knockback or a dash.
        public const float MinSpeed = 2.5f;
        public const float MaxSpeed = 16.0f;

        private float _heading = float.NaN;
        private int _sameHeading;
        private int _idle;
        private float _sin;
        private float _cos;
        private float _weight;

        public SteerFrame()
        {
            Reset();
        }

        /// <summary>Drops the history: a new zone, a new actuator, or a pinned rotation.</summary>
        public void Reset()
        {
            _heading = float.NaN;
            _sameHeading = 0;
            _idle = 0;
            _sin = 0.0f;
            _cos = 0.0f;
            _weight = 0.0f;
            Offset = 0.0;
            LastError = 0.0f;
            Confidence = 0.0f;
        }

        /// <summary>
        /// One decision's observation, from the frame that just ended. Returns true when the
        /// offset changed.
        ///
        /// `steered` is whether the PREVIOUS decision published a movement command, and
        /// `commandedHeading` the world heading it asked for. `inputAngle`/`inputMoving` are
        /// the client's own `GameInput` values (the player's hands); `courseRadians`/`speed`
        /// the measured live displacement.
        /// </summary>
        public bool Frame(bool steered, float commandedHeading,
                          bool inputValid, bool inputMoving, float inputAngle,
                          bool courseValid, float courseRadians, float speed)
        {
            // --- the command streak, for the steered path ---
            if (steered)
            {
                if (!float.IsNaN(_heading) && Math.Abs(Normalize(commandedHeading - _heading)) < 1e-5f)
                {
                    _sameHeading++;
                }
                else
                {
                    _sameHeading = 1;
                }
                _heading = commandedHeading;
                _idle = 0;
            }
            else
            {
                _sameHeading = 0;
                _heading = float.NaN;
                _idle++;
            }

            if (!courseValid) return false;
            if (speed < MinSpeed || speed > MaxSpeed) return false;
            if (float.IsNaN(courseRadians)) return false;

            bool took = false;
            float sample = 0.0f;

            if (_idle >= IdleFrames && inputValid && inputMoving && !float.IsNaN(inputAngle))
            {
                // THE EXACT ONE. The client's own MoveAngle is what produced this course, and the
                // dodge published nothing, so no command of ours is in the path at all.
                sample = Normalize(inputAngle - courseRadians);
                took = true;
                IdleSamples++;
            }
            else if (steered && _sameHeading >= StableFrames)
            {
                // The heading has not changed for several frames, so the one- to two-frame lag
                // between writing the command and reading the position cannot bias this.
                sample = Normalize((float)Offset + Normalize(commandedHeading - courseRadians));
                took = true;
            }

            if (!took || float.IsNaN(sample)) return false;

            Samples++;
            LastError = sample;
            _sin = (_sin * Decay) + (float)Math.Sin(sample);
            _cos = (_cos * Decay) + (float)Math.Cos(sample);
            _weight = Math.Min(_weight + 1.0f, 1.0f / (1.0f - Decay));
            if (_weight < MinSamples) return false;

            Confidence = (float)Math.Sqrt((_sin * _sin) + (_cos * _cos)) / _weight;
            double next = Math.Atan2(_sin, _cos);
            if (Math.Abs(Normalize((float)(next - Offset))) < 0.035f) return false;
            Offset = next;
            Corrections++;
            return true;
        }

        /// <summary>Folds an angle into [-pi, pi] (the host's own `Normalize`).</summary>
        public static float Normalize(float radians)
        {
            while (radians > Math.PI) radians -= (float)(2.0 * Math.PI);
            while (radians < -Math.PI) radians += (float)(2.0 * Math.PI);
            return radians;
        }
    }
}
