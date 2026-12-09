# Enter-World.ps1 -- launch the client, click through to a world, and optionally inject a DLL.
#
# This is the agent's shortest path to the state a native probe needs, distilled from
# the 2026-12-08 sessions: launch directly (cached Steam session), focus, PLAY,
# character row, Play, wait for [Client] Connected, click an empty world spot to make
# sure a chat box is not holding the keyboard, focus again, inject.
#
# Coordinates are relative to the window rect, not the desktop: the client window is
# 1296x759 and can be on either monitor.  The previous session's hard-coded desktop
# coordinates are what made a stale window position look like a hook fault.
#
#   $g = .\Enter-World.ps1 -DllPath ..\native\StateProbe\bin\DrelayState.dll
#   $g = .\Enter-World.ps1 -NoLaunch -Pid 1234 -DllPath ...
#   $g = .\Enter-World.ps1 -GamePath "D:\Games\Darza's Dominion" -DllPath ...
#
# -GamePath is optional and is passed straight to Launch-Game.ps1, which discovers the
# installed client when it is not given.
#
# Returns: Id, Handle, LogTail, Injected
[CmdletBinding()]
param(
    [string] $DllPath,
    [string] $GamePath,
    [switch] $NoLaunch,
    [int] $TargetPid = 0,
    [int] $TimeoutSeconds = 60,
    [int] $SettleSeconds = 10,
    [switch] $KeepMenu
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$log = Join-Path $env:LOCALAPPDATA 'RippleStudio\Darza\logs\darza.log'

function Get-GameProcess {
    param([int] $Id)
    if ($Id -gt 0) {
        return Get-Process -Id $Id -ErrorAction SilentlyContinue | Select-Object -First 1
    }
    return Get-Process DarzasDominionGame -ErrorAction SilentlyContinue |
           Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
}

if (-not $NoLaunch) {
    $launch = @{ KillExisting = $true }
    if ($GamePath) { $launch.GamePath = $GamePath }
    $g = & (Join-Path $here 'Launch-Game.ps1') @launch
    $gamePid = $g.Id
    Start-Sleep -Seconds 7
} else {
    $p = Get-GameProcess -Id $TargetPid
    if (-not $p) { throw "no DarzasDominionGame window to attach to" }
    $gamePid = $p.Id
}

$pilot = Join-Path $here 'GamePilot.ps1'
$inject = Join-Path $here 'Inject-Dll.ps1'

# Click points are CLIENT-area coordinates, measured on 5.9.0 with a 1280x720
# client area (the window is 1304x784 at 175 % scaling on the 2026-12-08 machine).
# Getting this wrong is silent: the click goes to the window behind.  GamePilot is
# DPI-aware, so ClientToScreen is exact and the client rect is asserted first.
function Get-ClientSize {
    # Idempotent for the same reason GamePilot's Add-Type is: a session that runs this
    # script twice must not die on "the type name 'DrelayClientRect' already exists".
    if (-not ('DrelayClientRect' -as [type])) {
    Add-Type @"
using System; using System.Runtime.InteropServices;
public class DrelayClientRect { [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left,Top,Right,Bottom; } }
"@
    }
    $proc = Get-GameProcess -Id $gamePid
    $c = New-Object DrelayClientRect+RECT
    [void][DrelayClientRect]::GetClientRect($proc.MainWindowHandle, [ref]$c)
    return [pscustomobject]@{ Width = $c.Right - $c.Left; Height = $c.Bottom - $c.Top }
}

function Click-Rel {
    param([int] $X, [int] $Y, [int] $DelayMs = 1200)
    & $pilot -Focus -Click -ClickClient -ClickX $X -ClickY $Y | Out-Null
    Start-Sleep -Milliseconds $DelayMs
}

$client = Get-ClientSize
Write-Host "client area: $($client.Width)x$($client.Height)"
if ($client.Width -ne 1280 -or $client.Height -ne 720) {
    Write-Warning "client area is not 1280x720; the click points below were measured at that size"
}

if (-not $KeepMenu) {
    Click-Rel -X 730 -Y 393 -DelayMs 1200      # Voice Chat -> NO (harmless if absent)
    Click-Rel -X 128 -Y 458 -DelayMs 2500      # PLAY
    Click-Rel -X 176 -Y 159 -DelayMs 2000      # first character row (Archer)
    Click-Rel -X 1046 -Y 675 -DelayMs 1500     # Play
}

# Wait for the world: the client logs the connection when GameScene.Begin completes.
$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
$connected = $false
while ((Get-Date) -lt $deadline) {
    if ((Test-Path $log) -and (Get-Content $log -Tail 30 | Select-String -SimpleMatch '[Client] Connected')) {
        $connected = $true
        break
    }
    Start-Sleep -Milliseconds 500
}
if (-not $connected) { throw "the client never logged [Client] Connected within $TimeoutSeconds s" }
Start-Sleep -Seconds $SettleSeconds

# An empty world spot: closes a chat box and leaves the window focused.
Click-Rel -X 680 -Y 220 -DelayMs 500
& $pilot -Focus | Out-Null

$result = [pscustomobject]@{ Id = $gamePid; Handle = (Get-GameProcess -Id $gamePid).MainWindowHandle; Injected = $null }

if ($DllPath) {
    $full = (Resolve-Path $DllPath).Path
    # Inject-Dll.ps1 narrates with Write-Host, so its text is not capturable; the
    # proof that injection worked is the probe's own log, which the caller checks.
    & $inject -TargetPid $gamePid -DllPath $full
    if ($LASTEXITCODE -ne 0) { throw "Inject-Dll.ps1 exited $LASTEXITCODE" }
    $result.Injected = $full
}

$result
