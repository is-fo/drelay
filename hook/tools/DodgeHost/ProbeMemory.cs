// ProbeMemory.cs -- the read side of the native probe's two shared blocks.
//
// THE OFFSETS HERE ARE THE CONTRACT.  `hook/tools/native/StateProbe/StateProbe.cpp`
// pins every field this file reads with a `static_assert` (or an explicit static_assert
// on `sizeof(ProjRec)` / `sizeof(ProjShared)`), and the PowerShell hosts read the same
// numbers by offset.  A field moved in the DLL without this file is a silent wrong
// read, not a compile error -- which is why the numbers are named constants here rather
// than buried in expressions.
//
// The two blocks:
//
//   drelayState        the live state seam: player position, health, the command cells
//                      `cmdAngle` (188) / `cmdSteer` (192), and the actuator's own
//                      diagnostics (`hookState` 216, `driveWrites` 248, ...).
//   drelayProjectiles  a ring of `Projectiles` (0x56) spawn records: header 48 bytes,
//                      then 256 records of 80 bytes.  `head` is the total ever written,
//                      so a consumer keeps a cursor and reads the new entries.
//
// WHY `Stopwatch.GetTimestamp()` IS THE RIGHT CLOCK FOR `ProjRec.qpc`.
// On Windows the probe fills that field from `QueryPerformanceCounter`, and .NET's
// `Stopwatch.GetTimestamp()` is documented to use `QueryPerformanceCounter` under
// Windows with `Stopwatch.Frequency` as the same frequency.  On a monitor with that
// guarantee this is exact; if the guarantee ever stops holding the age is wrong by a
// scale factor, which is visible immediately as a threat set with no ages in range.

using System;
using System.IO.MemoryMappedFiles;

namespace Drelay.DodgeHost
{
    /// <summary>The fields of `drelayState` this host needs, read once per decision.</summary>
    public struct SharedState
    {
        public const uint MagicValue = 0x44525354u;   // "DRST"

        public uint Magic;
        public uint Pid;
        public long Frames;
        public long SendFrames;
        public long RecvFrames;
        public float PlayerX;
        public float PlayerY;
        public uint MoveSeq;
        public uint Health;
        public uint MaxHealth;
        public float CmdAngle;
        public int CmdSteer;
        public int HookState;
        public long HookHits;
        public long DriveWrites;
        public int PlayerPosOk;
        public int SteerCopies;

        public bool Valid => Magic == MagicValue;
    }

    /// <summary>One `ProjRec` from the projectile ring, in the DLL's field order.</summary>
    public struct SpawnRec
    {
        public long Qpc;
        public float X;
        public float Y;
        public float Angle;
        public float AngleGap;
        public int OwnerId;
        public int StartId;
        public int OwnerType;
        public int HomingTargetId;
        public int Damage;
        public uint Flags;
        public byte Index;
        public byte SlotIndex;
        public byte Amount;
        public byte TextureIndex;
        public byte SpriteIndex;

        /// <summary>The QPC value above, converted to seconds once at ingest.</summary>
        public double SpawnSeconds;
    }

    /// <summary>The state seam, abstracted so the offline `sim` mode can drive the same loop.</summary>
    public interface IStateChannel
    {
        SharedState Read();
        void SetCommand(float angleRadians, bool steer);
        void StopSteering();
    }

    /// <summary>The spawn ring, abstracted for the same reason.</summary>
    public interface ISpawnChannel
    {
        uint Magic { get; }
        uint Pid { get; }
        long Head { get; }
        long Spawns { get; }
        long Frames { get; }
        long Rejected { get; }
        bool TryRead(long sequence, out SpawnRec rec);
    }

    /// <summary>`drelayState`, opened by name and read by offset.</summary>
    public sealed class StateBlock : IDisposable, IStateChannel
    {
        public const string Name = "drelayState";

        // The offsets `StateProbe.cpp`'s static_asserts pin and the PowerShell hosts read.
        private const int OffMagic = 0;
        private const int OffPid = 8;
        private const int OffFrames = 16;
        private const int OffSendFrames = 24;
        private const int OffRecvFrames = 32;
        private const int OffPlayerX = 56;
        private const int OffPlayerY = 60;
        private const int OffMoveSeq = 64;
        private const int OffHealth = 80;
        private const int OffMaxHealth = 84;
        private const int OffCmdAngle = 188;
        private const int OffCmdSteer = 192;
        private const int OffHookState = 216;
        private const int OffHookHits = 224;
        private const int OffDriveWrites = 248;
        private const int OffPlayerPosOk = 268;
        private const int OffSteerCopies = 272;

        private MemoryMappedFile _map;
        private MemoryMappedViewAccessor _view;

        private StateBlock(MemoryMappedFile map, MemoryMappedViewAccessor view)
        {
            _map = map;
            _view = view;
        }

        /// <summary>
        /// Opens the block.  `writable` is true for a live run: the host must be able to write
        /// `cmdSteer`, and silently running against a read-only view would decide correctly and
        /// do nothing -- the failure mode this project keeps naming.  A dry run may open
        /// read-only, which is also what lets the offline test read a synthetic block.
        /// </summary>
        public static StateBlock Open(bool writable)
        {
            string attempts = "";
            foreach (MemoryMappedFileRights rights in new[]
                     {
                         MemoryMappedFileRights.ReadWrite,
                         MemoryMappedFileRights.FullControl,
                         MemoryMappedFileRights.Read,
                     })
            {
                try
                {
                    MemoryMappedFile map = MemoryMappedFile.OpenExisting(Name, rights);
                    try
                    {
                        MemoryMappedViewAccessor view = rights == MemoryMappedFileRights.Read
                            ? map.CreateViewAccessor(0, 0, MemoryMappedFileAccess.Read)
                            : map.CreateViewAccessor();
                        if (writable && !view.CanWrite)
                        {
                            view.Dispose();
                            map.Dispose();
                            attempts += " [" + rights + ": view is read-only]";
                            continue;
                        }
                        return new StateBlock(map, view);
                    }
                    catch
                    {
                        map.Dispose();
                        throw;
                    }
                }
                catch (Exception ex)
                {
                    attempts += " [" + rights + ": " + ex.GetType().Name + "]";
                }
            }
            throw new UnauthorizedAccessException("drelayState could not be opened." + attempts);
        }

        public SharedState Read()
        {
            SharedState s = default(SharedState);
            s.Magic = _view.ReadUInt32(OffMagic);
            s.Pid = _view.ReadUInt32(OffPid);
            s.Frames = _view.ReadInt64(OffFrames);
            s.SendFrames = _view.ReadInt64(OffSendFrames);
            s.RecvFrames = _view.ReadInt64(OffRecvFrames);
            s.PlayerX = ReadF32(_view, OffPlayerX);
            s.PlayerY = ReadF32(_view, OffPlayerY);
            s.MoveSeq = _view.ReadUInt32(OffMoveSeq);
            s.Health = _view.ReadUInt32(OffHealth);
            s.MaxHealth = _view.ReadUInt32(OffMaxHealth);
            s.CmdAngle = ReadF32(_view, OffCmdAngle);
            s.CmdSteer = _view.ReadInt32(OffCmdSteer);
            s.HookState = _view.ReadInt32(OffHookState);
            s.HookHits = _view.ReadInt64(OffHookHits);
            s.DriveWrites = _view.ReadInt64(OffDriveWrites);
            s.PlayerPosOk = _view.ReadInt32(OffPlayerPosOk);
            s.SteerCopies = _view.ReadInt32(OffSteerCopies);
            return s;
        }

        /// <summary>
        /// The host's only write.  Angle first, then the flag: the probe's detour reads
        /// `cmdSteer` and then `cmdAngle`, and the flag is what makes the pair a command,
        /// so a value written after the flag would be consumed one tick late.
        /// </summary>
        public void SetCommand(float angleRadians, bool steer)
        {
            WriteF32(_view, OffCmdAngle, angleRadians);
            _view.Write(OffCmdSteer, steer ? 1 : 0);
        }

        public void StopSteering()
        {
            _view.Write(OffCmdSteer, 0);
        }

        public void Dispose()
        {
            if (_view != null) { _view.Dispose(); _view = null; }
            if (_map != null) { _map.Dispose(); _map = null; }
        }

        internal static float ReadF32(MemoryMappedViewAccessor view, int offset)
        {
            // `BitConverter.Int32BitsToSingle` is fine on net8.0, but the byte round trip
            // is the same expression the PowerShell hosts use and has no version floor.
            byte[] bytes = BitConverter.GetBytes(view.ReadInt32(offset));
            return BitConverter.ToSingle(bytes, 0);
        }

        internal static void WriteF32(MemoryMappedViewAccessor view, int offset, float value)
        {
            view.Write(offset, BitConverter.ToInt32(BitConverter.GetBytes(value), 0));
        }
    }

    /// <summary>`drelayProjectiles`, the spawn ring, opened by name.</summary>
    public sealed class ProjectileRing : IDisposable, ISpawnChannel
    {
        public const string Name = "drelayProjectiles";
        public const uint MagicValue = 0x44525052u;   // "DRPR"
        public const int HeaderBytes = 48;
        public const int RecordBytes = 80;
        public const int Capacity = 256;

        private const int OffMagic = 0;
        private const int OffPid = 8;
        private const int OffHead = 16;
        private const int OffSpawns = 24;
        private const int OffFrames = 32;
        private const int OffRejected = 40;

        private MemoryMappedFile _map;
        private MemoryMappedViewAccessor _view;

        private ProjectileRing(MemoryMappedFile map, MemoryMappedViewAccessor view)
        {
            _map = map;
            _view = view;
        }

        public static ProjectileRing Open()
        {
            string attempts = "";
            foreach (MemoryMappedFileRights rights in new[]
                     {
                         MemoryMappedFileRights.ReadWrite,
                         MemoryMappedFileRights.FullControl,
                         MemoryMappedFileRights.Read,
                     })
            {
                try
                {
                    MemoryMappedFile map = MemoryMappedFile.OpenExisting(Name, rights);
                    try
                    {
                        MemoryMappedViewAccessor view = rights == MemoryMappedFileRights.Read
                            ? map.CreateViewAccessor(0, 0, MemoryMappedFileAccess.Read)
                            : map.CreateViewAccessor();
                        return new ProjectileRing(map, view);
                    }
                    catch
                    {
                        map.Dispose();
                        throw;
                    }
                }
                catch (Exception ex)
                {
                    attempts += " [" + rights + ": " + ex.GetType().Name + "]";
                }
            }
            throw new UnauthorizedAccessException("drelayProjectiles could not be opened." + attempts);
        }

        public uint Magic => _view.ReadUInt32(OffMagic);
        public uint Pid => _view.ReadUInt32(OffPid);
        public long Head => _view.ReadInt64(OffHead);
        public long Spawns => _view.ReadInt64(OffSpawns);
        public long Frames => _view.ReadInt64(OffFrames);
        public long Rejected => _view.ReadInt64(OffRejected);

        /// <summary>
        /// Reads record `sequence` (a value the ring's `head` has already passed).  False
        /// when the block is not the ring or the offset is outside the mapped view.
        /// </summary>
        public bool TryRead(long sequence, out SpawnRec rec)
        {
            rec = default(SpawnRec);
            if (sequence < 0) return false;
            int index = (int)(sequence % Capacity);
            long o = HeaderBytes + (long)index * RecordBytes;
            if (o + RecordBytes > _view.Capacity) return false;

            rec.Qpc = _view.ReadInt64(o + 0);
            rec.X = StateBlock.ReadF32(_view, (int)o + 8);
            rec.Y = StateBlock.ReadF32(_view, (int)o + 12);
            rec.Angle = StateBlock.ReadF32(_view, (int)o + 16);
            rec.AngleGap = StateBlock.ReadF32(_view, (int)o + 20);
            rec.OwnerId = _view.ReadInt32(o + 40);
            rec.StartId = _view.ReadInt32(o + 44);
            rec.OwnerType = _view.ReadInt32(o + 48);
            rec.HomingTargetId = _view.ReadInt32(o + 52);
            rec.Damage = _view.ReadInt32(o + 56);
            rec.Flags = _view.ReadUInt32(o + 68);
            rec.Index = _view.ReadByte(o + 72);
            rec.SlotIndex = _view.ReadByte(o + 73);
            rec.Amount = _view.ReadByte(o + 74);
            rec.TextureIndex = _view.ReadByte(o + 75);
            rec.SpriteIndex = _view.ReadByte(o + 76);
            return true;
        }

        public void Dispose()
        {
            if (_view != null) { _view.Dispose(); _view = null; }
            if (_map != null) { _map.Dispose(); _map = null; }
        }
    }

    /// <summary>
    /// The spawn ring's cursor, split out so offline tests can exercise the wrap and the
    /// overflow without a memory map.
    ///
    /// The ring has no per-record sequence number; `head` is a total, so a consumer's cursor
    /// is an absolute count.  A producer that has advanced more than `Capacity` since the
    /// last read has overwritten records the consumer never saw, and that is a fact worth
    /// counting rather than hiding: a dodge that silently misses a volley is exactly the
    /// failure this host exists to prevent.
    /// </summary>
    public struct RingCursor
    {
        public long Next;       // the first sequence this consumer has not read
        public long Dropped;    // records overwritten before they could be read
        public bool Primed;

        /// <summary>Point the cursor at the ring's current head without reading history.</summary>
        public void Prime(long head)
        {
            Next = head;
            Dropped = 0;
            Primed = true;
        }

        /// <summary>
        /// Returns the sequence range to read this pass.  `first + count == head` always; a
        /// jump larger than `capacity` starts at `head - capacity` and counts the rest as
        /// dropped.  A `head` below `Next` means the probe restarted (a new mapping has a
        /// zeroed ring), so the cursor re-primes rather than reading impossible sequences.
        /// </summary>
        public void Advance(long head, int capacity, out long first, out int count)
        {
            if (!Primed) Prime(head);
            if (head < Next)
            {
                long lost = Next - head;
                if (lost < 0) lost = 0;
                Dropped += lost;
                Next = head;
            }
            long pending = head - Next;
            if (pending <= 0)
            {
                first = head;
                count = 0;
                return;
            }
            if (pending > capacity)
            {
                long drop = pending - capacity;
                Dropped += drop;
                Next += drop;
                pending = capacity;
            }
            first = Next;
            count = (int)pending;
            Next = head;
        }
    }
}
