# Read-Projectiles.ps1 -- read the probe's `drelayProjectiles` spawn ring.
#
# The probe publishes one record per `Projectiles` (0x56) spawn; this is the
# read side of the event queue, so a decision host does not have to parse the
# state log.  The layout is pinned by static_assert in StateProbe.cpp:
#
#   header   0 magic, 4 version, 8 pid, 16 head, 24 count, 32 frames, 40 rejected
#   record  48 + i*80, ring of 256:
#              0 qpc(u64), 8 x(f32), 12 y, 16 angle, 20 angleGap,
#              24 criticalDamage, 28 damageHealthPct, 32 damageManaPct,
#              36 damageBarrierPct, 40 ownerId(i32), 44 startId, 48 ownerType,
#              52 homingTargetId, 56 damage, 60 manaDamage, 64 barrierDamage,
#              68 flags(u32: 1 proc, 2 ricochet, 4 targetPos, 8 homing, 16 crit),
#              72 index, 73 slotIndex, 74 amount, 75 textureIndex, 76 spriteIndex
#
#   .\Read-Projectiles.ps1              # the last 8 spawns
#   .\Read-Projectiles.ps1 -Last 0      # counters only
[CmdletBinding()]
param([int] $Last = 8)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.MemoryMappedFiles

try {
    $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayProjectiles')
    $v = $mmf.CreateViewAccessor()
} catch {
    throw "no drelayProjectiles block: is DrelayState.dll injected, and did it load with capture=1? ($($_.Exception.Message))"
}

$magic = $v.ReadUInt32(0)
if ($magic -ne 0x44525052) {
    $v.Dispose(); $mmf.Dispose()
    throw ("unexpected magic 0x{0:X8}; this is not the projectile ring" -f $magic)
}

$header = [pscustomobject]@{
    Pid      = $v.ReadUInt32(8)
    Spawns   = $v.ReadInt64(24)
    Frames   = $v.ReadInt64(32)
    Rejected = $v.ReadInt64(40)
    Head     = $v.ReadInt64(16)
}
$header | Format-List

function Read-F32 {
    param($View, [int] $Offset)
    # Windows PowerShell 5.1 has no BitConverter.Int32BitsToSingle.
    $bytes = [BitConverter]::GetBytes($View.ReadInt32($Offset))
    return [BitConverter]::ToSingle($bytes, 0)
}

$head = $header.Head
$shown = 0
for ($i = 1; $i -le $Last -and $i -le $head -and $i -le 256; $i++) {
    $idx = [int](($head - $i) % 256)
    $o = 48 + $idx * 80
    $x = Read-F32 $v ($o + 8)
    $y = Read-F32 $v ($o + 12)
    $angle = Read-F32 $v ($o + 16)
    $gap = Read-F32 $v ($o + 20)
    [pscustomobject]@{
        Seq     = $head - $i
        Pos     = "({0:N2}, {1:N2})" -f $x, $y
        Angle   = [Math]::Round($angle, 3)
        Gap     = if ($v.ReadByte($o + 74) -gt 1) { [Math]::Round($gap, 3) } else { $null }
        Owner   = $v.ReadInt32($o + 40)
        Start   = $v.ReadInt32($o + 44)
        OwnerT  = $v.ReadInt32($o + 48)
        Index   = $v.ReadByte($o + 72)
        Amount  = $v.ReadByte($o + 74)
        Damage  = $v.ReadInt32($o + 56)
        Flags   = $v.ReadUInt32($o + 68)
    }
    $shown++
}
$v.Dispose(); $mmf.Dispose()
if ($shown -eq 0 -and $Last -gt 0) { Write-Host "no spawns recorded yet" }
