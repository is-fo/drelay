# Drive-Live.ps1 -- move the character by calling the client's movement function,
# not by sending keyboard input.
#
# The injected DrelayState probe hooks the movement integrator (RVA 0x45b350 on
# 5.9.0) and exposes two modes through the `drelayState` shared block:
#
#   drive  (cmdSteer=1, cmdAngle=A)  every logic tick the probe writes
#                                    GameInput.MoveAngle/Moving/MoveSpeed just
#                                    before the client's own integrator runs.  No
#                                    key is held and the window may be unfocused.
#   call   (cmdCall=N, cmdAngle=A)   no per-tick write; the frame anchor sets the
#                                    input, *invokes* the integrator N times and
#                                    clears Moving again.  Displacement in that
#                                    window is produced by those calls.
#
# Both are measured against the client's own `Move` (0x4a) packets, which the probe
# decodes -- the same witness the relay sees.
#
#   .\Drive-Live.ps1 -Read
#   .\Drive-Live.ps1 -Drive -Angle 1.5708 -Seconds 2
#   .\Drive-Live.ps1 -Call  -Count 120 -Angle 0
#   .\Drive-Live.ps1 -Cardinals -Seconds 1.5      # all four directions, wall-aware
#   .\Drive-Live.ps1 -Stop
#
# Shared layout (matches StateProbe.cpp `Shared`; offset: field)
#   0 magic, 4 version, 8 pid, 12 discoverState, 16 frames, 24 sendFrames,
#   32 recvFrames, 40 sendBytes, 48 recvBytes, 56 playerX, 60 playerY,
#   64 moveSeq, 72 lastMoveQpc, 80 health, 84 maxHealth, 88 moveAngleAddr,
#   96 movingAddr, 104 candidates, 108 steerAngle, 112 steerWrites,
#   120 steerState, 124 note[64], 188 cmdAngle, 192 cmdSteer,
#   200 worldPtr, 208 gameInputPtr, 216 hookState, 224 hookHits,
#   232 cmdCall, 240 callCount, 248 driveWrites, 256 lastAngle,
#   260 lastMoveSpeed, 264 lastMoving, 268 playerPosOk,
#   272 steerCopies, 276 focus, 280 held (steering diagnostics; the last two
#   describe the discovery/watch key actuator only)
[CmdletBinding()]
param(
    [double] $Angle = 0,
    [double] $Seconds = 2,
    [int]    $Count = 120,
    [switch] $Drive,
    [switch] $Call,
    [switch] $Cardinals,
    [switch] $Stop,
    [switch] $Read,
    [double] $MinMove = 0.5
)

$ErrorActionPreference = 'Stop'
try { [void][System.Reflection.Assembly]::LoadWithPartialName('System.Core') } catch { }

function Open-State {
    $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayState')
    return [pscustomobject]@{ Map = $mmf; View = $mmf.CreateViewAccessor() }
}
function Read-F32 { param($View, [int] $Offset)
    return [BitConverter]::ToSingle([BitConverter]::GetBytes($View.ReadInt32($Offset)), 0) }
function Write-F32 { param($View, [int] $Offset, [double] $Value)
    $View.Write($Offset, [BitConverter]::ToInt32([BitConverter]::GetBytes([single]$Value), 0)) }

function Read-State {
    param($View)
    [pscustomobject]@{
        Pid           = $View.ReadUInt32(8)
        DiscoverState = $View.ReadUInt32(12)
        Frames        = $View.ReadInt64(16)
        PlayerX       = Read-F32 $View 56
        PlayerY       = Read-F32 $View 60
        Health        = $View.ReadUInt32(80)
        MoveAngleAddr = $View.ReadUInt64(88)
        WorldPtr      = $View.ReadUInt64(200)
        GameInputPtr  = $View.ReadUInt64(208)
        HookState     = $View.ReadInt32(216)
        HookHits      = $View.ReadInt64(224)
        CmdCall       = $View.ReadInt64(232)
        CallCount     = $View.ReadInt64(240)
        DriveWrites   = $View.ReadInt64(248)
        LastAngle     = Read-F32 $View 256
        LastMoveSpeed = Read-F32 $View 260
        LastMoving    = $View.ReadInt32(264)
        CmdAngle      = Read-F32 $View 188
        CmdSteer      = $View.ReadInt32(192)
    }
}

function Show-State([int]$Seconds = 2) {
    $s = Open-State
    try {
        $before = Read-State $s.View
        if ($Read) { $before; return }
        Start-Sleep -Seconds $Seconds
        $after = Read-State $s.View
        $dx = $after.PlayerX - $before.PlayerX
        $dy = $after.PlayerY - $before.PlayerY
        [pscustomobject]@{
            HookState = $after.HookState
            HookHits  = $after.HookHits
            World     = ("0x{0:X}" -f $after.WorldPtr)
            GameInput = ("0x{0:X}" -f $after.GameInputPtr)
            DriveWrites = $after.DriveWrites
            Calls     = $after.CallCount
            From      = "({0:N2}, {1:N2})" -f $before.PlayerX, $before.PlayerY
            To        = "({0:N2}, {1:N2})" -f $after.PlayerX, $after.PlayerY
            Moved     = [math]::Round([math]::Sqrt($dx * $dx + $dy * $dy), 3)
            Actual    = if ($dx -ne 0 -or $dy -ne 0) { [math]::Round([math]::Atan2($dy, $dx), 4) } else { $null }
        } | Format-List
    } finally { $s.View.Dispose(); $s.Map.Dispose() }
}

if ($Read) { Show-State; return }

# One measured drive window: command the angle, wait, release, report the
# displacement the client's own Move packets show.
function Invoke-Drive([double]$angle, [double]$seconds) {
    $s = Open-State
    try {
        $before = Read-State $s.View
        Write-F32 $s.View 188 $angle
        $s.View.Write(192, [int]1)
        Start-Sleep -Milliseconds ([int]($seconds * 1000))
        $s.View.Write(192, [int]0)
        $after = Read-State $s.View
        $dx = $after.PlayerX - $before.PlayerX
        $dy = $after.PlayerY - $before.PlayerY
        $dist = [math]::Sqrt($dx * $dx + $dy * $dy)
        $actual = if ($dist -gt 0.05) { [math]::Atan2($dy, $dx) } else { $null }
        $residual = if ($null -ne $actual) {
            [math]::Round([math]::Atan2([math]::Sin($actual - $angle), [math]::Cos($actual - $angle)), 4)
        } else { $null }
        [pscustomobject]@{
            Commanded = [math]::Round($angle, 4)
            Moved     = [math]::Round($dist, 3)
            Actual    = if ($null -ne $actual) { [math]::Round($actual, 4) } else { $null }
            Residual  = $residual
            DriveWrites = $after.DriveWrites
            HookHits  = $after.HookHits
            From      = "({0:N2}, {1:N2})" -f $before.PlayerX, $before.PlayerY
            To        = "({0:N2}, {1:N2})" -f $after.PlayerX, $after.PlayerY
        }
    } finally { $s.View.Dispose(); $s.Map.Dispose() }
}

# Explicit calls: the probe invokes the integrator itself, one call per frame.
function Invoke-Call([double]$angle, [int]$calls) {
    $s = Open-State
    try {
        $before = Read-State $s.View
        Write-F32 $s.View 188 $angle
        $s.View.Write(232, [int64]$calls)
        $deadline = (Get-Date).AddSeconds(20)
        $after = $before
        while ((Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 150
            $after = Read-State $s.View
            if ($after.CmdCall -le 0) { break }
        }
        $s.View.Write(232, [int64]0)
        Start-Sleep -Milliseconds 300
        $after = Read-State $s.View
        $dx = $after.PlayerX - $before.PlayerX
        $dy = $after.PlayerY - $before.PlayerY
        $dist = [math]::Sqrt($dx * $dx + $dy * $dy)
        $actual = if ($dist -gt 0.05) { [math]::Atan2($dy, $dx) } else { $null }
        [pscustomobject]@{
            Requested = $calls
            Made      = $after.CallCount - $before.CallCount
            Commanded = [math]::Round($angle, 4)
            Moved     = [math]::Round($dist, 3)
            Actual    = if ($null -ne $actual) { [math]::Round($actual, 4) } else { $null }
            Residual  = if ($null -ne $actual) {
                [math]::Round([math]::Atan2([math]::Sin($actual - $angle), [math]::Cos($actual - $angle)), 4)
            } else { $null }
            HookHits  = $after.HookHits
            From      = "({0:N2}, {1:N2})" -f $before.PlayerX, $before.PlayerY
            To        = "({0:N2}, {1:N2})" -f $after.PlayerX, $after.PlayerY
        }
    } finally { $s.View.Dispose(); $s.Map.Dispose() }
}

if ($Stop) {
    $s = Open-State
    $s.View.Write(192, [int]0); $s.View.Write(232, [int64]0)
    $s.View.Dispose(); $s.Map.Dispose()
    Write-Host 'cmdSteer=0 cmdCall=0'
    return
}

if ($Drive) { Invoke-Drive $Angle $Seconds | Format-List; return }

if ($Call) { Invoke-Call $Angle $Count | Format-List; return }

if ($Cardinals) {
    # The character can be against a wall: a commanded direction then produces no
    # displacement even though the write worked.  Try every cardinal direction, and
    # report each result instead of concluding from the first one.
    $dirs = @(
        @{ Name = 'W (+Y)'; A = [math]::PI / 2 },
        @{ Name = 'D (+X)'; A = 0.0 },
        @{ Name = 'A (-X)'; A = [math]::PI },
        @{ Name = 'S (-Y)'; A = 3 * [math]::PI / 2 }
    )
    $results = foreach ($d in $dirs) {
        $r = Invoke-Drive $d.A $Seconds
        Start-Sleep -Milliseconds 200
        [pscustomobject]@{
            Direction = $d.Name
            Commanded = $r.Commanded
            Moved     = $r.Moved
            Actual    = $r.Actual
            Residual  = $r.Residual
            Blocked   = ($r.Moved -lt $MinMove)
        }
    }
    $results | Format-Table -AutoSize
    $moved = @($results | Where-Object { -not $_.Blocked }).Count
    Write-Host ("{0} of 4 directions moved the character (>= {1} units)" -f $moved, $MinMove)
    if ($moved -eq 0) { Write-Warning 'no direction moved: check hookState/hookHits (probe -Read)' }
    return
}

throw 'give -Read, -Drive, -Call, -Cardinals or -Stop'
