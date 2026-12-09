// Liveness.cs -- "is the probe still publishing?", which is not the same question as
// "is `Shared.frames` changing?".
//
// THE BUG THIS FILE EXISTS TO PREVENT, MEASURED ON THE FIRST LIVE DODGE (2026-12-09).
//
// `StateProbe.cpp`'s writer resets its per-window frame counter inside `Snapshot()` and THEN
// calls `Publish()`, which copies that counter into `Shared.frames`.  So a healthy probe
// publishes `frames = 0` on every window, forever.  The first host used `frames` as its
// liveness signal and, two seconds into a live run, declared a perfectly healthy client dead:
// 200 `Degraded` decisions and exit 5 while the probe was still logging 59 frames/s.
//
// The monotonic counters are `moveSeq` (incremented by every client `Move`, ~5 Hz) and the
// wire frame totals `sendFrames`/`recvFrames` (incremented per frame, never reset).  Any one
// of them advancing is proof of life; all three frozen is the only honest stale signal.
//
// It is a separate class so the exact pattern -- one counter frozen, another advancing -- can
// be asserted offline, which is what makes the next version's regression visible.

namespace Drelay.DodgeHost
{
    public enum LivenessState
    {
        Alive = 0,
        Stale = 1,
        Abort = 2,
    }

    public sealed class Liveness
    {
        /// <summary>Seconds without any counter moving before the snapshot is degraded.</summary>
        public double StaleSeconds = 2.0;

        /// <summary>Seconds without any counter moving before the host gives up and releases.</summary>
        public double AbortSeconds = 6.0;

        private long _moveSeq;
        private long _sendFrames;
        private long _recvFrames;
        private long _projFrames;
        private double _lastChange;
        private bool _primed;

        public void Prime(double now, long moveSeq, long sendFrames, long recvFrames)
        {
            Prime(now, moveSeq, sendFrames, recvFrames, 0);
        }

        /// <summary>
        /// `projFrames` is the memory walk's own counter (`drelayProjMem.frames`, ~52 Hz on the
        /// client's logic tick), passed as 0 when the block is absent. IT IS THE WITNESS A QUIET
        /// SECOND NEEDS: `moveSeq`, `sendFrames` and `recvFrames` all freeze when the character
        /// stands still and nothing is on the wire, which is exactly when a dodge must still
        /// decide -- run projmem11 spent 199 of its frames `Degraded` for that reason. The walk
        /// publishes on every logic tick whether or not anything moves.
        /// </summary>
        public void Prime(double now, long moveSeq, long sendFrames, long recvFrames, long projFrames)
        {
            _moveSeq = moveSeq;
            _sendFrames = sendFrames;
            _recvFrames = recvFrames;
            _projFrames = projFrames;
            _lastChange = now;
            _primed = true;
        }

        public LivenessState Update(double now, long moveSeq, long sendFrames, long recvFrames)
        {
            return Update(now, moveSeq, sendFrames, recvFrames, 0);
        }

        public LivenessState Update(double now, long moveSeq, long sendFrames, long recvFrames, long projFrames)
        {
            if (!_primed) Prime(now, moveSeq, sendFrames, recvFrames, projFrames);
            // A `projFrames` of 0 means "no block", not "a frozen counter": a host without the
            // memory walk must not be kept alive by a constant it always passes.
            bool projMoved = projFrames != 0 && projFrames != _projFrames;
            if (moveSeq != _moveSeq || sendFrames != _sendFrames || recvFrames != _recvFrames || projMoved)
            {
                _moveSeq = moveSeq;
                _sendFrames = sendFrames;
                _recvFrames = recvFrames;
                if (projFrames != 0) _projFrames = projFrames;
                _lastChange = now;
                return LivenessState.Alive;
            }
            double age = now - _lastChange;
            if (age > AbortSeconds) return LivenessState.Abort;
            if (age > StaleSeconds) return LivenessState.Stale;
            return LivenessState.Alive;
        }
    }
}
