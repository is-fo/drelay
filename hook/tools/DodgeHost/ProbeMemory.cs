// ProbeMemory.cs -- the read side of the native probe's shared blocks.
//
// THE OFFSETS HERE ARE THE CONTRACT.  `hook/tools/native/StateProbe/StateProbe.cpp`
// pins every field this file reads with a `static_assert` (or an explicit static_assert
// on `sizeof(ProjRec)` / `sizeof(ProjShared)`), and the PowerShell hosts read the same
// numbers by offset.  A field moved in the DLL without this file is a silent wrong
// read, not a compile error -- which is why the numbers are named constants here rather
// than buried in expressions.
//
// The five blocks:
//
//   drelayState        the live state seam: player position, health, the command cells
//                      `cmdAngle` (188) / `cmdSteer` (192), and the actuator's own
//                      diagnostics (`hookState` 216, `driveWrites` 248, ...).
//   drelayProjectiles  a ring of `Projectiles` (0x56) spawn records: header 48 bytes,
//                      then 256 records of 80 bytes.  `head` is the total ever written,
//                      so a consumer keeps a cursor and reads the new entries.
//   drelayHits         a ring of `ProjHit` (0x66) records: header 48 bytes, then 256
//                      records of 24 bytes.  The wire's only *removal* evidence, used by
//                      the wire model (`--source ring`) to prune a bullet it already
//                      retired and to measure its own prediction at the hit instant.
//   drelayProjMem      a live snapshot of the client's own projectile objects: header
//                      128 bytes, then `count` records of 24 bytes.  Doubly written
//                      under an odd/even `seq`.  This is the *positions*, which the
//                      wire cannot carry after the spawn (PROJECTILE-MEMORY.md).
//   drelayMapGrid      a 128x128 window of the client's own collision array, decoded
//                      from `MapInfo` (0x05) and `Tiles` (0x0A): header 128 bytes,
//                      then row-major cells.  Doubly written under `seq`.
//                      This is the walls, which the
//                      solver's rules 1/2/3 and `PathPlanner` need (COLLISION-GRID.md).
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
        /// <summary>
        /// The wire's health is a *signed* varint (GmHealthUpdate), and the probe publishes it
        /// unchanged: a client that has not received an update yet reports a negative value
        /// (measured: -11 on the first dungeon run, logged as 4294967285 when this was uint).
        /// So it is read as int, and every use clamps a negative to 0 (`DodgeLoop.HealthOf`).
        /// </summary>
        public int Health;
        public int MaxHealth;
        public float CmdAngle;
        public int CmdSteer;
        public int HookState;
        public long HookHits;
        public long DriveWrites;
        public int PlayerPosOk;
        public int SteerCopies;

        /// <summary>
        /// The player's own movement input, as the probe read it at the integrator entry
        /// before it wrote anything: `GameInput.MoveAngle` (radians, input frame),
        /// `Moving`, `MoveSpeed`, and whether that read resolved (`InputValid`).
        ///
        /// THIS IS THE AOT REPLACEMENT FOR `DodgeAdapter`'s REFLECTION READ. The managed
        /// build filled `DodgeSnapshot.Player.IntentRadians` from the same three fields and
        /// converted with `World.WorldRotation`; the AOT build has no reflection, and the
        /// rotation is a class static this probe cannot reach (measured 0.0 on every logged
        /// frame of the JIT runs — `INPUT-ACTUATION-SPEC.md` §6.3), so the host converts with
        /// a configurable `--rotation` whose default is that measurement.
        /// </summary>
        public float InputAngle;
        public int InputMoving;
        public float InputSpeed;
        public float CmdScale;
        public int InputValid;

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

    /// <summary>One `HitRec` from the hit ring, in the DLL's field order.</summary>
    public struct HitRec
    {
        public long Qpc;
        public int ProjectileId;
        public int ObjectId;

        /// <summary>`Projectile.PlayerOwned`: 1 when the local player fired the shot.  An
        /// own-projectile hit can never join an enemy spawn (client-local ids start at 0),
        /// so it is counted separately instead of as an unmatched model measurement.</summary>
        public int PlayerProj;

        /// <summary>The QPC value above, converted to seconds once at ingest.</summary>
        public double HitSeconds;
    }

    /// <summary>The state seam, abstracted so the offline `sim` mode can drive the same loop.</summary>
    public interface IStateChannel
    {
        SharedState Read();

        /// <summary>Writes a world heading and the solver's speed multiplier (`MoveSpeed`).</summary>
        void SetCommand(float angleRadians, bool steer, float speedScale);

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

    /// <summary>The hit ring, abstracted for the same reason.</summary>
    public interface IHitChannel
    {
        uint Magic { get; }
        uint Pid { get; }
        long Head { get; }
        long Hits { get; }
        long Frames { get; }
        long Rejected { get; }
        bool TryRead(long sequence, out HitRec rec);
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
        private const int OffInputAngle = 320;
        private const int OffInputMoving = 324;
        private const int OffInputSpeed = 328;
        private const int OffCmdScale = 332;
        private const int OffInputValid = 336;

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
            s.Health = _view.ReadInt32(OffHealth);
            s.MaxHealth = _view.ReadInt32(OffMaxHealth);
            s.CmdAngle = ReadF32(_view, OffCmdAngle);
            s.CmdSteer = _view.ReadInt32(OffCmdSteer);
            s.HookState = _view.ReadInt32(OffHookState);
            s.HookHits = _view.ReadInt64(OffHookHits);
            s.DriveWrites = _view.ReadInt64(OffDriveWrites);
            s.PlayerPosOk = _view.ReadInt32(OffPlayerPosOk);
            s.SteerCopies = _view.ReadInt32(OffSteerCopies);
            s.InputAngle = ReadF32(_view, OffInputAngle);
            s.InputMoving = _view.ReadInt32(OffInputMoving);
            s.InputSpeed = ReadF32(_view, OffInputSpeed);
            s.CmdScale = ReadF32(_view, OffCmdScale);
            s.InputValid = _view.ReadInt32(OffInputValid);
            return s;
        }

        /// <summary>
        /// The host's command: a world heading, the flag that makes the pair a command, and
        /// the speed multiplier the solver asked for.  The scale is written BEFORE the flag
        /// for the same reason the angle is: the probe reads the payload after the flag.
        /// </summary>
        public void SetCommand(float angleRadians, bool steer, float speedScale)
        {
            WriteF32(_view, OffCmdAngle, angleRadians);
            WriteF32(_view, OffCmdScale, speedScale);
            _view.Write(OffCmdSteer, steer ? 1 : 0);
        }

        public void SetCommand(float angleRadians, bool steer)
        {
            SetCommand(angleRadians, steer, 1.0f);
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

    /// <summary>`drelayHits`, the hit ring: one record per `ProjHit` (0x66) frame.</summary>
    public sealed class HitRing : IDisposable, IHitChannel
    {
        public const string Name = "drelayHits";
        public const uint MagicValue = 0x44524854u;   // "DRHT"
        public const int HeaderBytes = 48;
        public const int RecordBytes = 24;
        public const int Capacity = 256;

        private const int OffMagic = 0;
        private const int OffPid = 8;
        private const int OffHead = 16;
        private const int OffHits = 24;
        private const int OffFrames = 32;
        private const int OffRejected = 40;

        private MemoryMappedFile _map;
        private MemoryMappedViewAccessor _view;

        private HitRing(MemoryMappedFile map, MemoryMappedViewAccessor view)
        {
            _map = map;
            _view = view;
        }

        public static HitRing Open()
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
                        return new HitRing(map, view);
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
            throw new UnauthorizedAccessException("drelayHits could not be opened." + attempts);
        }

        public uint Magic => _view.ReadUInt32(OffMagic);
        public uint Pid => _view.ReadUInt32(OffPid);
        public long Head => _view.ReadInt64(OffHead);
        public long Hits => _view.ReadInt64(OffHits);
        public long Frames => _view.ReadInt64(OffFrames);
        public long Rejected => _view.ReadInt64(OffRejected);

        /// <summary>Reads record `sequence` (a value the ring's `head` has already passed).</summary>
        public bool TryRead(long sequence, out HitRec rec)
        {
            rec = default(HitRec);
            if (sequence < 0) return false;
            int index = (int)(sequence % Capacity);
            long o = HeaderBytes + (long)index * RecordBytes;
            if (o + RecordBytes > _view.Capacity) return false;

            rec.Qpc = _view.ReadInt64(o + 0);
            rec.ProjectileId = _view.ReadInt32(o + 8);
            rec.ObjectId = _view.ReadInt32(o + 12);
            rec.PlayerProj = _view.ReadInt32(o + 16);
            return true;
        }

        public void Dispose()
        {
            if (_view != null) { _view.Dispose(); _view = null; }
            if (_map != null) { _map.Dispose(); _map = null; }
        }
    }

    /// <summary>
    /// One live record from `drelayProjMem`, in the DLL's field order (`PmRec`).
    /// `Vx`/`Vy` are measured from two consecutive walks, so they are zero on a bullet's
    /// first frame and on a jump the walk refuses to call motion.
    /// </summary>
    public struct LiveProj
    {
        public float X;
        public float Y;
        public float Vx;
        public float Vy;
        public int Mt;

        /// <summary>The node's zone-scoped serial (`+0xD0`): stable for a node's life,
        /// unique at one tick, and repeated across a zone transition -- pair it with
        /// <see cref="ProjMemSnapshot.Zone"/>, which is what says the zone changed.</summary>
        public int Serial;

        /// <summary>The bullet's collision disc: `Projectile.Radius`, which the client
        /// computes as `Desc.Size * 0.2 * Affix.ProjectileSize * QualitySize`
        /// (Projectile.cs:1864-1873). 0 means the field read did not fire, and the
        /// consumer must fall back to `--bullet-radius`.</summary>
        public float Radius;

        /// <summary>`Radius / 0.2`, the sprite extent the disc derives from (diagnostic).</summary>
        public float Size;

        /// <summary>Reserved: the `ProjDesc` is not locatable on the live AOT layout, so
        /// no speed is published.  Always 0.</summary>
        public float Speed;

        /// <summary>Reserved, always 0; the host's `--lifetime` covers the horizon.</summary>
        public float Lifetime;

        /// <summary>`Projectile.Damage`: the rolled shot damage the client received with
        /// the spawn (Projectile.cs:113). 0 = unknown.</summary>
        public int Damage;

        /// <summary>Field/ownership bits: bit0 HitsPlayer, bit1 PlayerOwned,
        /// bit2 IsAbility, bit3 LocalSeedDerived (not read), bit4 the radius/damage read is
        /// valid, bit5 the ownership PAIR itself was read and passed its
        /// `HitsPlayer XOR PlayerOwned` check.  Bit5 is deliberately independent of bit4:
        /// a bullet whose disc could not be read must still be able to exclude own
        /// shots.</summary>
        public uint Owner;

        public bool OwnerKnown => (Owner & 32u) != 0;
        public bool FieldValid => (Owner & 16u) != 0;
        public bool HitsPlayer => (Owner & 1u) != 0;
        public bool PlayerOwned => (Owner & 2u) != 0;
        public bool IsAbility => (Owner & 4u) != 0;
        public bool LocalSeedDerived => (Owner & 8u) != 0;
    }

    /// <summary>A consistent read of `drelayProjMem` (header + the records `count` names).</summary>
    public sealed class ProjMemSnapshot
    {
        public uint Magic;
        public uint Version;
        public uint Pid;
        public long Seq;
        public long Frames;
        public int Count;
        public int State;          // 0 off, 1 discovering, 2 armed, 3 failed
        public int Mt;             // learned Projectile MethodTable, low 32 bits
        public int Nodes;
        public int LayerOff;
        public int ListOff;
        public int ListMode;
        public long CostUs;
        public long MaxCostUs;
        public long SpawnsSeen;
        public long Votes;
        public float PlayerX;
        public float PlayerY;

        /// <summary>
        /// The zone generation: it rises when the client replaces the World OR the layer the
        /// walk reads (runs 6 and 10 changed zone with the same `World` pointer).  The record
        /// serial is unique only within a zone, so a key built from it must carry this.
        /// </summary>
        public int Zone;

        /// <summary>
        /// Whether `PlayerX`/`PlayerY` are the LIVE player position.  They are read from the
        /// player object on every walk (~52 Hz), unlike `drelayState.playerX`, which is the
        /// wire `Move` position and updates at ~5 Hz.  The host must prefer these: run
        /// projmem11 (2026-12-09) measured zero displacement on 7 430 of 7 570 host frames
        /// when the dodge steered on the wire position, with 2-8 unit jumps on the rest.
        /// A failed read publishes `(0,0)` with this flag 0.
        /// </summary>
        public int PlayerOk;

        /// <summary>The node offsets the probe discovered (version 2).  Each one is
        /// discovered (and re-validated) on its own evidence -- the live AOT layout does
        /// not reproduce the C# declaration order, so they do not follow from each other:
        /// `HitsOff` is `Projectile.HitsPlayer`, `OwnOff` is `PlayerOwned`,
        /// `DamageOff` is the rolled `int Damage`, `RadiusOff` is the `float Radius` the
        /// client's own hit test uses.  All zero on a version-1 producer, which is what
        /// "the field read did not fire" looks like.</summary>
        public int HitsOff;
        public int OwnOff;
        public int DamageOff;
        public int RadiusOff;

        public LiveProj[] Records = Array.Empty<LiveProj>();

        public bool Valid => Magic == ProjMemBlock.MagicValue;
        public bool Writing => (Seq & 1) != 0;
    }

    /// <summary>
    /// `drelayProjMem`, the live projectile snapshot, opened by name.
    ///
    /// The producer increments `seq` (odd while writing), fills the records and the fields
    /// that describe them, then increments it again.  A consumer therefore reads `seq`, the
    /// payload and `seq` again and accepts the value only when both reads are equal and
    /// even; a torn snapshot is retried, never half-used.
    /// </summary>
    public sealed class ProjMemBlock : IDisposable
    {
        public const string Name = "drelayProjMem";
        public const uint MagicValue = 0x4D525044u;   // "DRPM"
        public const uint VersionValue = 2u;
        public const uint VersionDescriptor = 2u;     // first version with the field half (records 48 bytes)
        public const int HeaderBytes = 128;
        public const int RecordBytesV1 = 24;          // x,y,vx,vy,mt,serial
        public const int RecordBytes = 48;            // + radius,size,speed,lifetime,damage,owner
        public const int Capacity = 512;

        private const int OffMagic = 0;
        private const int OffVersion = 4;
        private const int OffPid = 8;
        private const int OffSeq = 16;
        private const int OffFrames = 24;
        private const int OffCount = 32;
        private const int OffState = 36;
        private const int OffMt = 40;
        private const int OffNodes = 44;
        private const int OffLayerOff = 48;
        private const int OffListOff = 52;
        private const int OffListMode = 56;
        private const int OffCostUs = 64;
        private const int OffMaxCostUs = 72;
        private const int OffSpawnsSeen = 80;
        private const int OffVotes = 88;
        private const int OffPlayerX = 96;
        private const int OffPlayerY = 100;
        private const int OffZone = 104;
        private const int OffPlayerOk = 108;
        private const int OffHitsOff = 112;
        private const int OffOwnOff = 116;    // was DescOff: the node offset of PlayerOwned
        private const int OffDamageOff = 120;
        private const int OffRadiusOff = 124; // was SizeOff: the node offset of Radius

        private MemoryMappedFile _map;
        private MemoryMappedViewAccessor _view;

        private ProjMemBlock(MemoryMappedFile map, MemoryMappedViewAccessor view)
        {
            _map = map;
            _view = view;
        }

        public static ProjMemBlock Open()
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
                        return new ProjMemBlock(map, view);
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
            throw new UnauthorizedAccessException("drelayProjMem could not be opened." + attempts);
        }

        /// <summary>
        /// Reads one consistent snapshot.  A block whose magic is not `DRPM`, whose records
        /// run past the view, or whose `seq` never settles is rejected rather than reported
        /// as zero bullets -- "the probe is not armed" and "there are no bullets" must not
        /// look the same to the caller (the same rule as the ring's magic check).
        /// </summary>
        public bool TryRead(out ProjMemSnapshot snapshot, out string error)
        {
            snapshot = null;
            error = null;
            for (int attempt = 0; attempt < 8; attempt++)
            {
                long before = _view.ReadInt64(OffSeq);
                if ((before & 1) != 0) continue;

                uint magic = _view.ReadUInt32(OffMagic);
                if (magic != MagicValue)
                {
                    error = string.Format("not the probe's block (magic 0x{0:X8})", magic);
                    return false;
                }
                int count = _view.ReadInt32(OffCount);
                if (count < 0 || count > Capacity)
                {
                    error = "count " + count + " is outside 0.." + Capacity;
                    return false;
                }
                // The record stride is the block's version: a version-1 producer writes
                // 24-byte records (position/velocity/MT/serial), a version-2 producer adds
                // the field half and writes 48.  Reading a v1 block with a v2 stride
                // would walk off the end on the first record.
                uint version = _view.ReadUInt32(OffVersion);
                if (version > VersionValue)
                {
                    // A future producer's record stride is unknown; decoding it as v2
                    // would silently misread every field.  Refuse, and let the caller
                    // fall back to the wire model.
                    error = "unsupported block version " + version
                            + " (this host reads 1.." + VersionValue + ")";
                    return false;
                }
                int recordBytes = version >= VersionDescriptor ? RecordBytes : RecordBytesV1;
                long need = HeaderBytes + (long)count * recordBytes;
                if (need > _view.Capacity)
                {
                    error = "the view is " + _view.Capacity + " bytes, " + need + " needed for "
                            + count + " records (version " + version + ")";
                    return false;
                }

                ProjMemSnapshot s = new ProjMemSnapshot();
                s.Magic = magic;
                s.Version = version;
                s.Pid = _view.ReadUInt32(OffPid);
                s.Frames = _view.ReadInt64(OffFrames);
                s.State = _view.ReadInt32(OffState);
                s.Mt = _view.ReadInt32(OffMt);
                s.Nodes = _view.ReadInt32(OffNodes);
                s.LayerOff = _view.ReadInt32(OffLayerOff);
                s.ListOff = _view.ReadInt32(OffListOff);
                s.ListMode = _view.ReadInt32(OffListMode);
                s.CostUs = _view.ReadInt64(OffCostUs);
                s.MaxCostUs = _view.ReadInt64(OffMaxCostUs);
                s.SpawnsSeen = _view.ReadInt64(OffSpawnsSeen);
                s.Votes = _view.ReadInt64(OffVotes);
                s.PlayerX = StateBlock.ReadF32(_view, OffPlayerX);
                s.PlayerY = StateBlock.ReadF32(_view, OffPlayerY);
                s.Zone = _view.ReadInt32(OffZone);
                s.PlayerOk = _view.ReadInt32(OffPlayerOk);
                if (version >= VersionDescriptor)
                {
                    s.HitsOff = _view.ReadInt32(OffHitsOff);
                    s.OwnOff = _view.ReadInt32(OffOwnOff);
                    s.DamageOff = _view.ReadInt32(OffDamageOff);
                    s.RadiusOff = _view.ReadInt32(OffRadiusOff);
                }

                LiveProj[] recs = new LiveProj[count];
                for (int i = 0; i < count; i++)
                {
                    int o = HeaderBytes + i * recordBytes;
                    recs[i].X = StateBlock.ReadF32(_view, o + 0);
                    recs[i].Y = StateBlock.ReadF32(_view, o + 4);
                    recs[i].Vx = StateBlock.ReadF32(_view, o + 8);
                    recs[i].Vy = StateBlock.ReadF32(_view, o + 12);
                    if (version >= VersionDescriptor)
                    {
                        // PmRec v2: radius @16, speed @20, lifetime @24, damage @28,
                        // mt @32, serial @36, owner @40, size @44.
                        recs[i].Radius = StateBlock.ReadF32(_view, o + 16);
                        recs[i].Speed = StateBlock.ReadF32(_view, o + 20);
                        recs[i].Lifetime = StateBlock.ReadF32(_view, o + 24);
                        recs[i].Damage = _view.ReadInt32(o + 28);
                        recs[i].Mt = _view.ReadInt32(o + 32);
                        recs[i].Serial = _view.ReadInt32(o + 36);
                        recs[i].Owner = _view.ReadUInt32(o + 40);
                        recs[i].Size = StateBlock.ReadF32(_view, o + 44);
                    }
                    else
                    {
                        recs[i].Mt = _view.ReadInt32(o + 16);
                        recs[i].Serial = _view.ReadInt32(o + 20);
                    }
                }

                long after = _view.ReadInt64(OffSeq);
                if (after != before) continue;      // a frame was written during the read
                s.Seq = before;
                s.Count = count;
                s.Records = recs;
                snapshot = s;
                return true;
            }
            error = "seq never settled (the probe writes every tick)";
            return false;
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

    /// <summary>
    /// One consistent read of `drelayMapGrid`, the client's collision grid windowed on the
    /// player.
    ///
    /// WHY A WINDOW AND NOT THE GRID.  The client's real grid is `byte[MapInfo.Width,
    /// MapInfo.Height]` and some maps are huge (the Dominion capture is 2698x2634 = 7.1 MB),
    /// while a decision only ever touches the few units around the player.  The probe keeps
    /// the whole grid and publishes the 128x128 window the managed adapter used
    /// (`DodgeAdapter.GridRadius = 64`), which is also comfortably inside `PathPlanner`'s
    /// 192x192 fixed buffers.  `OriginX/OriginY` are the truncated world cell of the window's
    /// [0,0], so the host copies the cells into `CollisionWindow` without re-deriving them.
    /// </summary>
    public sealed class MapGridSnapshot
    {
        public uint Magic;
        public uint Version;
        public uint Pid;
        public long Seq;
        public long Frames;
        public int Present;          // 1 = a MapInfo has been seen and the cells are current
        public int Width;
        public int Height;
        public int OriginX;
        public int OriginY;
        public int MapWidth;
        public int MapHeight;
        public uint Generation;      // rises on every MapInfo; identity of the world
        public uint WindowGeneration;// the generation the cells belong to
        public long MapInfoFrames;
        public long TileFrames;
        public long TileRejected;
        public long CollisionCells;  // nonzero cells in the FULL grid (diagnostic)
        public long LastTileQpc;
        public int WindowChanges;
        public int TilesBeforeMap;
        public int LastReject;
        public byte[] Cells = Array.Empty<byte>();

        public bool Valid => Magic == MapGridBlock.MagicValue;
        public bool Writing => (Seq & 1) != 0;
    }

    /// <summary>
    /// `drelayMapGrid`, opened by name.  The producer double-writes `seq` (odd while a
    /// window is being copied), so a torn read is retried, never half-used -- the same
    /// contract as `drelayProjMem`.
    ///
    /// AN OLD PROBE SIMPLY HAS NO BLOCK, and that is not an error: the host keeps reading
    /// `Grid = default`, the planner says `NoGrid`, and the wire dodge behaves exactly as
    /// before this feature.  "The block is absent" and "the map is unwalled" are therefore
    /// different states, which is the whole point.
    /// </summary>
    public sealed class MapGridBlock : IDisposable
    {
        public const string Name = "drelayMapGrid";
        public const uint MagicValue = 0x474D5244u;   // "DRMG"
        public const uint VersionValue = 1u;
        public const int HeaderBytes = 128;
        public const int Window = 128;
        public const int CellBytes = Window * Window;

        private const int OffMagic = 0;
        private const int OffVersion = 4;
        private const int OffPid = 8;
        private const int OffSeq = 16;
        private const int OffFrames = 24;
        private const int OffPresent = 32;
        private const int OffWidth = 36;
        private const int OffHeight = 40;
        private const int OffOriginX = 44;
        private const int OffOriginY = 48;
        private const int OffMapWidth = 52;
        private const int OffMapHeight = 56;
        private const int OffGeneration = 60;
        private const int OffWindowGeneration = 64;
        private const int OffMapInfoFrames = 72;
        private const int OffTileFrames = 80;
        private const int OffTileRejected = 88;
        private const int OffCollisionCells = 96;
        private const int OffLastTileQpc = 104;
        private const int OffWindowChanges = 112;
        private const int OffTilesBeforeMap = 116;
        private const int OffLastReject = 120;
        private const int OffCells = 128;

        private MemoryMappedFile _map;
        private MemoryMappedViewAccessor _view;
        // A published window changes only when the producer has new cells (a Tiles/MapInfo
        // event or a cell-boundary crossing), so re-decoding the same `seq` every 20 ms is
        // waste. The cached snapshot is immutable after construction, which is why the host
        // can keep the previous frame's `_gridSnap` safely.
        private MapGridSnapshot _cached;
        private long _cachedSeq = long.MinValue;

        private MapGridBlock(MemoryMappedFile map, MemoryMappedViewAccessor view)
        {
            _map = map;
            _view = view;
        }

        public uint Magic => _view.ReadUInt32(OffMagic);
        public uint Version => _view.ReadUInt32(OffVersion);
        public uint Pid => _view.ReadUInt32(OffPid);

        public static MapGridBlock Open()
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
                        return new MapGridBlock(map, view);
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
            throw new UnauthorizedAccessException("drelayMapGrid could not be opened." + attempts);
        }

        /// <summary>
        /// Reads one consistent window.  A block that is not the probe's, is from a future
        /// version, or whose dimensions exceed what `PathPlanner` can search is refused with
        /// an error; the caller turns that into `NoGrid` (never into "no walls").
        /// </summary>
        public bool TryRead(out MapGridSnapshot snapshot, out string error)
        {
            snapshot = null;
            error = null;
            for (int attempt = 0; attempt < 8; attempt++)
            {
                long before = _view.ReadInt64(OffSeq);
                if ((before & 1) != 0) continue;
                if (before == _cachedSeq && _cached != null)
                {
                    // `MapInfo` invalidates a world by writing `present`/`generation`
                    // without touching the cells (so a consumer cannot read old cells under
                    // a new generation). Those two fields must therefore be re-read before
                    // the cached window is trusted, not only `seq`.
                    int cachedPresent = _view.ReadInt32(OffPresent);
                    uint cachedGeneration = _view.ReadUInt32(OffGeneration);
                    if (cachedPresent == _cached.Present && cachedGeneration == _cached.Generation)
                    {
                        snapshot = _cached;
                        return true;
                    }
                }

                uint magic = _view.ReadUInt32(OffMagic);
                if (magic != MagicValue)
                {
                    error = string.Format("not the probe's block (magic 0x{0:X8})", magic);
                    return false;
                }
                uint version = _view.ReadUInt32(OffVersion);
                if (version > VersionValue)
                {
                    error = "unsupported block version " + version
                            + " (this host reads 1.." + VersionValue + ")";
                    return false;
                }
                int width = _view.ReadInt32(OffWidth);
                int height = _view.ReadInt32(OffHeight);
                // The planner's buffers are 192x192.  A larger window is a producer bug, and
                // truncating it silently would search a different window than the probe
                // published, so refuse.
                if (width < 0 || height < 0 || width > 192 || height > 192
                    || (long)width * height > CellBytes)
                {
                    error = "window " + width + "x" + height + " is outside 0..192";
                    return false;
                }
                int cells = width * height;
                long need = HeaderBytes + cells;
                if (need > _view.Capacity)
                {
                    error = "the view is " + _view.Capacity + " bytes, " + need + " needed";
                    return false;
                }

                MapGridSnapshot s = new MapGridSnapshot();
                s.Magic = magic;
                s.Version = version;
                s.Pid = _view.ReadUInt32(OffPid);
                s.Frames = _view.ReadInt64(OffFrames);
                s.Present = _view.ReadInt32(OffPresent);
                s.Width = width;
                s.Height = height;
                s.OriginX = _view.ReadInt32(OffOriginX);
                s.OriginY = _view.ReadInt32(OffOriginY);
                s.MapWidth = _view.ReadInt32(OffMapWidth);
                s.MapHeight = _view.ReadInt32(OffMapHeight);
                s.Generation = _view.ReadUInt32(OffGeneration);
                s.WindowGeneration = _view.ReadUInt32(OffWindowGeneration);
                s.MapInfoFrames = _view.ReadInt64(OffMapInfoFrames);
                s.TileFrames = _view.ReadInt64(OffTileFrames);
                s.TileRejected = _view.ReadInt64(OffTileRejected);
                s.CollisionCells = _view.ReadInt64(OffCollisionCells);
                s.LastTileQpc = _view.ReadInt64(OffLastTileQpc);
                s.WindowChanges = _view.ReadInt32(OffWindowChanges);
                s.TilesBeforeMap = _view.ReadInt32(OffTilesBeforeMap);
                s.LastReject = _view.ReadInt32(OffLastReject);

                byte[] bytes = new byte[cells];
                if (cells > 0) _view.ReadArray(OffCells, bytes, 0, cells);

                long after = _view.ReadInt64(OffSeq);
                if (after != before) continue;      // a window was written during the read
                s.Seq = before;
                s.Cells = bytes;
                _cached = s;
                _cachedSeq = before;
                snapshot = s;
                return true;
            }
            error = "seq never settled (the probe writes every tick)";
            return false;
        }

        public void Dispose()
        {
            if (_view != null) { _view.Dispose(); _view = null; }
            if (_map != null) { _map.Dispose(); _map = null; }
        }
    }
}
