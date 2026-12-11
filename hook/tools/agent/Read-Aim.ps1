# Read-Aim.ps1 -- read the probe's auto-aim / attack-actuator state from drelayState.
#
# The probe writes `Player.AimAssist` (so the client's own cone is a full circle) and
# holds `GameInput.Shooting` (so the client's attack path fires on an unfocused
# window).  Both writes happen on the client's own logic tick, in the movement
# integrator's entry; this script only reports them -- it writes nothing.
#
#   .\Read-Aim.ps1                 # one reading
#   .\Read-Aim.ps1 -Watch          # a line a second until Ctrl+C
#
# What the numbers mean:
#   aimState   0 = off, 1 = writing (the field holds `aimValue`), 2 = refused
#              (the readback was not a plausible AimAssist, so nothing was written)
#   aimValue   the value the probe asserts; the client's cone is min(v*pi/20, pi),
#              so v >= 20 is a full circle
#   readback   the field's value BEFORE the last write; a gear change that resets
#              `RecalculateAimAssist` shows up here as a non-`aimValue` number
#   aimTarget  the client's own `AimbotSystem` current Enemy* -- NON-ZERO is the
#              witness that the shipped selection chose a target
#   fireState  0 = off, 1 = holding `GameInput.Shooting`
#   shootingIn `Shooting` as the client left it before the write (0 on an unfocused
#              frame -- the client's own poll clears it there)
#   attacking  `Player.Attacking` after the client's own call: 1 means the attack
#              path ran with the held input
#
# Shared layout: the aim/fire fields are appended after `inputValid` (336), pinned
# by static_assert in StateProbe.cpp: aimState 340, aimAssistOff 344, aimValue 352,
# aimReadback 356, aimWrites 360, aimTarget 368, fireState 376, shootingOff 384,
# shootingIn 392, attackingOut 396, fireWrites 400, playerPtr 408.
[CmdletBinding()]
param(
    [switch] $Watch,
    [int] $IntervalSeconds = 1
)

$ErrorActionPreference = 'Stop'
try { [void][System.Reflection.Assembly]::LoadWithPartialName('System.Core') } catch { }

function Read-F32 {
    param($View, [int] $Offset)
    $bytes = [BitConverter]::GetBytes($View.ReadInt32($Offset))
    return [BitConverter]::ToSingle($bytes, 0)
}

try {
    $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayState')
} catch {
    Write-Host "no drelayState block: is the probe injected? ($_)" -ForegroundColor Red
    exit 1
}
$view = $mmf.CreateViewAccessor()

function Show-Once {
    $magic = $view.ReadUInt32(0)
    if ($magic -ne 0x44525354) { Write-Host "wrong magic 0x$($magic.ToString('X')) -- not this probe" -ForegroundColor Red; return }
    $aimState = $view.ReadInt32(340)
    $aimOff   = $view.ReadUInt64(344)
    $aimValue = Read-F32 $view 352
    $readback = Read-F32 $view 356
    $aimWr    = $view.ReadInt64(360)
    $target   = $view.ReadUInt64(368)
    $fireSt   = $view.ReadInt32(376)
    $shOff    = $view.ReadUInt64(384)
    $shIn     = $view.ReadInt32(392)
    $attack   = $view.ReadInt32(396)
    $fireWr   = $view.ReadInt64(400)
    $player   = $view.ReadUInt64(408)
    $frames   = $view.ReadInt64(16)
    $hook     = $view.ReadInt32(216)
    $world    = $view.ReadUInt64(200)
    $px       = Read-F32 $view 56
    $py       = Read-F32 $view 60

    $inv = [Globalization.CultureInfo]::InvariantCulture
    $aimWord = switch ($aimState) { 0 { 'off' } 1 { 'writing' } 2 { 'REFUSED' } default { "state=$aimState" } }
    $fireWord = if ($fireSt -eq 1) { 'holding' } else { 'off' }
    Write-Host ([string]::Format($inv,
        "t={0}  frames={1} hook={2} world=0x{3:X} player=0x{4:X} pos=({5:0.00},{6:0.00})",
        (Get-Date -Format HH:mm:ss), $frames, $hook, $world, $player, $px, $py))
    Write-Host ([string]::Format($inv,
        "aim  {0,-8} off=+0x{1:X} value={2:0.##} readback={3:0.####} writes={4} target=0x{5:X}",
        $aimWord, $aimOff, $aimValue, $readback, $aimWr, $target)) `
               -ForegroundColor $(if ($target -ne 0) { 'Green' } elseif ($aimState -eq 2) { 'Red' } else { 'Gray' })
    Write-Host ([string]::Format($inv,
        "fire {0,-8} off=+0x{1:X} writes={2} shootingIn={3} attacking={4}",
        $fireWord, $shOff, $fireWr, $shIn, $attack)) `
               -ForegroundColor $(if ($attack -eq 1) { 'Green' } else { 'Gray' })
    if ($target -ne 0) { Write-Host "     the client's own AimbotSystem selected a target: the shipped aimbot is running with the widened cone" -ForegroundColor Green }
}

if (-not $Watch) { Show-Once; exit 0 }
while ($true) { Show-Once; Start-Sleep -Seconds $IntervalSeconds }
