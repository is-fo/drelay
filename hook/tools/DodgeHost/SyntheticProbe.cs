// SyntheticProbe.cs -- the `sim` mode's probe: two blocks' worth of behaviour, in process.
//
// WHY A SYNTHETIC PROBE IS A LEGITIMATE TEST RATHER THAN A MOCK.
//
// It reproduces the only things the live loop is allowed to assume about the probe: a state
// reading whose `frames` advances, a `hookState` of 1, and a ring whose `head` moves when a
// spawn is added.  Everything above that boundary -- the memory-mapped offsets, the age
// conversion, the solver, the publish and release transitions -- is the production code.
// What it does NOT prove is cross-process access to the real blocks; `read` against the real
// probe and the operator's live run are what prove that.
//
// The script is deliberately the handoff's own first scenario: one head-on spawn five units
// east, in the slow measured family (type 1136, 4.8 u/s), so the host has a little over a
// second to see it and move.  A dodge host that stands still for that is not a dodge.

using System;
using System.Collections.Generic;
using System.Diagnostics;

namespace Drelay.DodgeHost
{
    public sealed class SyntheticProbe : IStateChannel, ISpawnChannel
    {
        private readonly List<SpawnRec> _records = new List<SpawnRec>();
        private double _start;
        private bool _spawned;

        public SyntheticProbe(HostOptions options)
        {
            Options = options;
        }

        public HostOptions Options { get; }

        public long StateFrames { get; private set; }

        public bool SteerEver { get; private set; }

        public bool SteerAtEnd { get; private set; }

        public float LastAngle { get; private set; }

        /// <summary>The last `MoveSpeed` multiplier the host asked the actuator for.</summary>
        public float LastScale { get; private set; }

        public long Commands { get; private set; }

        private double Now => Stopwatch.GetTimestamp() / (double)Stopwatch.Frequency;

        public SharedState Read()
        {
            double now = Now;
            if (_start == 0.0) _start = now;
            StateFrames++;
            if (!_spawned && (now - _start) >= 0.15)
            {
                AddHeadOn(now);
                _spawned = true;
            }

            SharedState s = default(SharedState);
            s.Magic = SharedState.MagicValue;
            s.Pid = 0;
            s.Frames = StateFrames;
            s.PlayerX = 0.0f;
            s.PlayerY = 0.0f;
            s.MoveSeq = (uint)StateFrames;
            s.Health = 500;
            s.MaxHealth = 500;
            s.CmdAngle = LastAngle;
            s.CmdSteer = SteerAtEnd ? 1 : 0;
            s.HookState = 1;
            s.PlayerPosOk = 1;
            return s;
        }

        private void AddHeadOn(double now)
        {
            SpawnRec rec = default(SpawnRec);
            rec.X = 5.0f;
            rec.Y = 0.0f;
            rec.Angle = (float)Math.PI;     // travelling west, straight at the player
            rec.Amount = 1;
            rec.Index = 0;
            rec.SlotIndex = 0;
            rec.OwnerId = 4242;
            rec.StartId = 9000;
            rec.OwnerType = Options.SlowOwnerType;
            rec.Damage = 25;
            rec.SpawnSeconds = now;
            rec.Qpc = (long)(now * Stopwatch.Frequency);
            _records.Add(rec);
        }

        public void SetCommand(float angleRadians, bool steer, float speedScale)
        {
            Commands++;
            LastAngle = angleRadians;
            LastScale = speedScale;
            SteerAtEnd = steer;
            if (steer) SteerEver = true;
        }

        public void StopSteering()
        {
            SteerAtEnd = false;
        }

        // --- ISpawnChannel -----------------------------------------------------------

        public uint Magic => ProjectileRing.MagicValue;

        public uint Pid => 0;

        public long Head => _records.Count;

        public long Spawns => _records.Count;

        public long Frames => 0;          // 0x56 frames walked; not meaningful for the script

        public long Rejected => 0;

        public bool TryRead(long sequence, out SpawnRec rec)
        {
            if (sequence < 0 || sequence >= _records.Count)
            {
                rec = default(SpawnRec);
                return false;
            }
            rec = _records[(int)sequence];
            return true;
        }
    }
}
