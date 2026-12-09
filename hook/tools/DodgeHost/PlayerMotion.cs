// PlayerMotion.cs -- the player's own speed and course, MEASURED from the positions the
// probe publishes, because the solver's every candidate is a distance this player can
// actually walk in one frame.
//
// PORTED FROM `hook/managed/Drelay.Bootstrap/DodgeAdapter.cs` (`UpdateSpeed`, lines
// 1579-1638, and its constants at 297-329). The managed build got the speed from the
// displacement between two frames divided by that frame's `dt` and by the `MoveSpeed`
// multiplier the pilot had written, then clamped it -- and kept the previous estimate
// through a blocked frame rather than reading zero, because a character wedged against
// terrain is not a character that cannot move.
//
// WHY THE HOST MUST NOT USE A CONSTANT. `DodgeSolver.Decide` computes
// `budget = player.SpeedPerSecond * frameSeconds` and refuses every candidate whose
// first step is longer than that (`DodgeSolver.cs:1104`). With the host's old fixed
// `--speed 10`, a slowed character (a chill, a slow effect, terrain) was credited with
// twice the reach it had, so the solver could choose a step the client would not take --
// and the dodge would stand still where it believed it had moved. The measurement costs
// one subtraction and one square root per decision.
//
// THE COURSE IS THE WORLD-FRAME FACT THE GOAL IS BUILT FROM. `PlayerView.CourseValid`
// lets the solver keep walking in the direction the character is actually travelling
// (`DodgeSolver.cs:1013`), which is the "keeps its course" answer the operator asked
// for; it outlives a blocked frame by `CourseHoldFrames` so a pinned frame does not make
// the goal vanish and reappear.

using System;

namespace Drelay.DodgeHost
{
    public sealed class PlayerMotion
    {
        /// <summary>The old adapter's starting estimate, u/s (`NominalSpeed`). It is what
        /// the solver sees until the first measured step.</summary>
        public const float NominalSpeed = 8.2f;

        /// <summary>Steps outside this band are not a walk: too small to divide noise by,
        /// too large to be one frame's movement (`MinStepForSpeed`/`MaxStepForSpeed`).</summary>
        public const float MinStepForSpeed = 0.02f;
        public const float MaxStepForSpeed = 5.0f;

        /// <summary>The speed law's own floor and ceiling, u/s.</summary>
        public const float MinSpeed = 0.5f;
        public const float MaxSpeed = 40.0f;

        /// <summary>Frames a stopped character keeps its last course (a tenth of a second).</summary>
        public const int CourseHoldFrames = 6;

        /// <summary>The speed the solver budgets with, u/s.</summary>
        public float Speed = NominalSpeed;

        /// <summary>The heading the character was last seen moving along, radians.</summary>
        public float CourseRadians;

        /// <summary>True while the course is fresh enough to build a goal from.</summary>
        public bool CourseValid;

        public long ObservedFrames;
        public long BlockedFrames;    // moved <= MinStepForSpeed: pinned, hitching, or refused
        public long JumpFrames;       // moved >= MaxStepForSpeed: a teleport or a bad read

        private float _lastX;
        private float _lastY;
        private bool _hasLast;
        private int _courseStaleFrames = CourseHoldFrames + 1;

        /// <summary>Drops the history, e.g. after a zone change moves the player.</summary>
        public void Reset()
        {
            _hasLast = false;
            _courseStaleFrames = CourseHoldFrames + 1;
            CourseValid = false;
            Speed = NominalSpeed;
        }

        /// <summary>
        /// One measurement of the frame that just ended. `lastWrittenScale` is the
        /// multiplier the actuator last wrote into `MoveSpeed`, so the displacement is
        /// divided by it and the estimate is the player's real speed rather than the
        /// commanded fraction of it.
        /// </summary>
        public void Update(float px, float py, float dt, float lastWrittenScale)
        {
            if (_hasLast && dt > 0.0001f)
            {
                float dx = px - _lastX;
                float dy = py - _lastY;
                float moved = (float)Math.Sqrt((dx * dx) + (dy * dy));
                bool measured = moved > MinStepForSpeed && moved < MaxStepForSpeed;

                if (measured)
                {
                    // THE DIVISOR IS FLOORED, AND THE FLOOR IS NOT COSMETIC. `SpeedScale` is one
                    // of `{0.35, 0.7, 1.0}` by construction, so dividing by the exact value
                    // recovers the real speed; dividing a noisy small displacement by an even
                    // smaller scale is how a speed estimate runs away, and a runaway speed is a
                    // candidate set the player cannot reach.
                    float divisor = lastWrittenScale > 0.34f ? lastWrittenScale : 1.0f;
                    float estimate = moved / dt / divisor;
                    if (estimate < MinSpeed) estimate = MinSpeed;
                    if (estimate > MaxSpeed) estimate = MaxSpeed;
                    Speed = estimate;
                    ObservedFrames++;

                    CourseRadians = (float)Math.Atan2(dy, dx);
                    CourseValid = true;
                    _courseStaleFrames = 0;
                }
                else
                {
                    if (moved <= MinStepForSpeed)
                    {
                        // A pinned frame, a hitching frame, or a frame the client refused. The
                        // previous estimate stands: reading zero here would make the solver
                        // report `Immobile` and stop dodging exactly when the player is wedged
                        // against terrain.
                        BlockedFrames++;
                    }
                    else
                    {
                        JumpFrames++;   // not one frame's walk: no speed and a stale course
                    }
                    _courseStaleFrames++;
                    if (_courseStaleFrames > CourseHoldFrames)
                    {
                        CourseValid = false;
                    }
                }
            }
            _lastX = px;
            _lastY = py;
            _hasLast = true;
        }
    }
}
