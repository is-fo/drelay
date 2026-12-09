# Steer-Live.ps1 -- drive the injected DrelayState probe through its shared block.
#
# This is the decision-host seam: the probe publishes the player state and reads
# `cmdAngle`/`cmdSteer`; this script writes those two cells and reports where the
# character actually went.  The actuator is the probe's movement-integrator hook:
# the command is written into GameInput on the client's own logic tick, so no key
# is synthesised and the game does not need the foreground.
#
#   .\Steer-Live.ps1 -Angle 0 -Seconds 2        # move along +X
#   .\Steer-Live.ps1 -Angle 1.5708 -Seconds 2   # +Y
#   .\Steer-Live.ps1 -Stop
#   .\Steer-Live.ps1 -Read                      # just print the published state
#
# Shared layout (natural x64 alignment, see StateProbe.cpp `Shared`):
#   0 magic, 4 version, 8 pid, 12 discoverState, 16 frames, 24 sendFrames,
#   32 recvFrames, 40 sendBytes, 48 recvBytes, 56 playerX, 60 playerY,
#   64 moveSeq, 72 lastMoveQpc, 80 health, 84 maxHealth,
#   88 moveAngleAddr, 96 movingAddr, 104 candidates, 108 steerAngle,
#   112 steerWrites, 120 steerState, 124 note[64], 188 cmdAngle, 192 cmdSteer,
#   200 worldPtr, 208 gameInputPtr, 216 hookState, 224 hookHits, 232 cmdCall,
#   240 callCount, 248 driveWrites, 256 lastAngle, 260 lastMoveSpeed,
#   264 lastMoving, 268 playerPosOk, 272 steerCopies, 276 focus, 280 held.
[CmdletBinding()]
param(
    [double] $Angle = 0,
    [double] $Seconds = 2,
    [switch] $Stop,
    [switch] $Read
)

$ErrorActionPreference = 'Stop'
# .NET Framework: MemoryMappedFiles lives in System.Core; PS 5.1 cannot Add-Type it by name.
try { [void][System.Reflection.Assembly]::LoadWithPartialName('System.Core') } catch { }

function Open-State {
    $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayState')
    return [pscustomobject]@{ Map = $mmf; View = $mmf.CreateViewAccessor() }
}

function Read-F32 {
    param($View, [int] $Offset)
    # BitConverter.Int32BitsToSingle is .NET Core 2.0+ and is absent from Windows
    # PowerShell 5.1's .NET Framework; the byte round trip works on both.
    $bytes = [BitConverter]::GetBytes($View.ReadInt32($Offset))
    return [BitConverter]::ToSingle($bytes, 0)
}

function Write-F32 {
    param($View, [int] $Offset, [double] $Value)
    $bits = [BitConverter]::ToInt32([BitConverter]::GetBytes([single]$Value), 0)
    $View.Write($Offset, $bits)
}

function Read-State {
    param($View)
    [pscustomobject]@{
        Pid            = $View.ReadUInt32(8)
        DiscoverState  = $View.ReadUInt32(12)
        Frames         = $View.ReadInt64(16)
        SendFrames     = $View.ReadInt64(24)
        RecvFrames     = $View.ReadInt64(32)
        PlayerX        = Read-F32 $View 56
        PlayerY        = Read-F32 $View 60
        MoveSeq        = $View.ReadUInt32(64)
        Health         = $View.ReadUInt32(80)
        MaxHealth      = $View.ReadUInt32(84)
        MoveAngleAddr  = $View.ReadUInt64(88)
        MovingAddr     = $View.ReadUInt64(96)
        Candidates     = $View.ReadInt32(104)
        SteerAngle     = Read-F32 $View 108
        SteerWrites    = $View.ReadInt64(112)
        SteerState     = $View.ReadInt32(120)
        CmdAngle       = Read-F32 $View 188
        CmdSteer       = $View.ReadInt32(192)
        WorldPtr       = $View.ReadUInt64(200)
        HookState      = $View.ReadInt32(216)
        DriveWrites    = $View.ReadInt64(248)
        SteerCopies    = $View.ReadInt32(272)
        Focus          = $View.ReadInt32(276)
        Held           = $View.ReadInt32(280)
    }
}

try {
    $s = Open-State
} catch {
    throw "no drelayState shared block: is DrelayState.dll injected? ($($_.Exception.Message))"
}

$before = Read-State $s.View

if ($Read) {
    $before
    $s.View.Dispose(); $s.Map.Dispose()
    return
}

if ($Stop) {
    $s.View.Write(192, [int]0)
    $s.View.Dispose(); $s.Map.Dispose()
    Write-Host "cmdSteer=0 (steering stopped)"
    return
}

Write-F32 $s.View 188 $Angle
$s.View.Write(192, [int]1)
if ($before.HookState -ne 1) {
    Write-Warning ("the movement integrator is not hooked (hookState={0}); the command will not move the player -- start the probe with hook=1" -f $before.HookState)
}
Write-Host ("cmdAngle={0:N4} cmdSteer=1 for {1:N1}s (from x={2:N2} y={3:N2})" -f $Angle, $Seconds, $before.PlayerX, $before.PlayerY)
Start-Sleep -Milliseconds ([int]($Seconds * 1000))

$after = Read-State $s.View
$s.View.Write(192, [int]0)
$s.View.Dispose(); $s.Map.Dispose()

$dx = $after.PlayerX - $before.PlayerX
$dy = $after.PlayerY - $before.PlayerY
$dist = [math]::Sqrt($dx * $dx + $dy * $dy)
$actual = [math]::Atan2($dy, $dx)

[pscustomobject]@{
    From      = "({0:N2}, {1:N2})" -f $before.PlayerX, $before.PlayerY
    To        = "({0:N2}, {1:N2})" -f $after.PlayerX, $after.PlayerY
    Moved     = [math]::Round($dist, 3)
    Commanded = [math]::Round($Angle, 4)
    Actual    = if ($dist -gt 0.05) { [math]::Round($actual, 4) } else { $null }
    Residual  = if ($dist -gt 0.05) { [math]::Round(([math]::Atan2([math]::Sin($actual - $Angle), [math]::Cos($actual - $Angle))), 4) } else { $null }
    SteerWrites = $after.SteerWrites
    DriveWrites = $after.DriveWrites
    HookState   = $after.HookState
} | Format-List
