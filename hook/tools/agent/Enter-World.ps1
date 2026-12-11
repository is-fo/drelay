# Enter-World.ps1 -- get a running client into a world and optionally inject a DLL.
#
# WHY THIS NO LONGER CLICKS THROUGH THE MENUS.
#
# The old version drove PLAY -> character row -> Play with SendInput.  That is a moving
# target (window size, first-run dialog, character slot) and it is not needed by the two
# things this script exists for: the client is a normal game a human can start, and the
# autododge's actuator does not need the window focused.  So the operator clicks through
# the menus; this script only waits for the client to report a world, then injects.
#
# WHAT IT DOES
#   1. attaches to the running client, or launches it when there is none (-NoLaunch:
#      never launch)
#   2. waits until darza.log reports `[Client] Connected` (the world is up)
#   3. injects the DLL, unless a module with the same file name is already loaded
#
#   $g = .\Enter-World.ps1 -DllPath ..\native\StateProbe\bin\DrelayState.dll
#   $g = .\Enter-World.ps1 -NoLaunch -TargetPid 1234 -DllPath ...
#   $g = .\Enter-World.ps1 -GamePath "D:\Games\Darza's Dominion" -DllPath ...
#
# -GamePath is optional and is passed straight to Launch-Game.ps1, which discovers the
# installed client when it is not given.
#
# Returns: Id, Handle, Injected, AlreadyInjected
[CmdletBinding()]
param(
    [string] $DllPath,
    [string] $GamePath,
    [switch] $NoLaunch,
    [int] $TargetPid = 0,
    [int] $TimeoutSeconds = 300,
    # A breath after `[Client] Connected` before injecting: the scene is still finishing
    # its first update, and a probe loaded mid-load waits for its first logic tick anyway.
    [int] $SettleSeconds = 2
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$log = Join-Path $env:LOCALAPPDATA 'RippleStudio\Darza\logs\darza.log'

function Get-GameProcess {
    param([int] $Id)
    if ($Id -gt 0) {
        return Get-Process -Id $Id -ErrorAction SilentlyContinue | Select-Object -First 1
    }
    return Get-Process DarzasDominionGame -ErrorAction SilentlyContinue |
           Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
}

function Get-LineTime {
    param([string] $Line)
    if ($Line -match '^\[([^\]]+)\]') {
        $raw = $Matches[1]
        $stamp = [datetime]::MinValue
        $styles = [Globalization.DateTimeStyles]::None
        # The client writes MM/dd/yyyy h:mm:ss tt; invariant culture is the reader that
        # does not depend on the operator's regional settings.  CurrentCulture is the
        # fallback for a client that ever localises the line.
        if ([datetime]::TryParse($raw, [Globalization.CultureInfo]::InvariantCulture, $styles, [ref]$stamp) -or
            [datetime]::TryParse($raw, [Globalization.CultureInfo]::CurrentCulture, $styles, [ref]$stamp)) {
            return $stamp
        }
    }
    return $null
}

function Test-ConnectedSince {
    # The client appends `[Client] Connected` when GameScene.Begin completes, and again on
    # every reconnect.  A `Connected` newer than the current process is the world signal;
    # the menu writes none.  The caller supplies the lines so a full-file scan is done once
    # and the wait loop only reads the tail.
    param([string[]] $Lines, [datetime] $Since)
    $hits = @($Lines | Select-String -SimpleMatch '[Client] Connected')
    for ($i = $hits.Count - 1; $i -ge 0; $i--) {
        $stamp = Get-LineTime -Line $hits[$i].Line
        if ($stamp -and $stamp -ge $Since.AddSeconds(-5)) { return $true }
    }
    return $false
}

function Test-DllLoaded {
    param([System.Diagnostics.Process] $Process, [string] $Path)
    $name = Split-Path -Leaf $Path
    try {
        return [bool]($Process.Modules | Where-Object { $_.ModuleName -eq $name } | Select-Object -First 1)
    } catch {
        # A protected/higher-integrity target cannot list modules; let injection report the
        # real error instead of pretending the DLL is not loaded.
        return $false
    }
}

$p = Get-GameProcess -Id $TargetPid
if (-not $p) {
    if ($NoLaunch) { throw "no DarzasDominionGame window to attach to" }
    $launch = @{}
    if ($GamePath) { $launch.GamePath = $GamePath }
    $g = & (Join-Path $here 'Launch-Game.ps1') @launch
    $gamePid = $g.Id
} else {
    $gamePid = $p.Id
    Write-Host "attached to the running client (pid=$gamePid)"
}

$gameStarted = (Get-Process -Id $gamePid -ErrorAction SilentlyContinue).StartTime
if (-not $gameStarted) { $gameStarted = (Get-Date).AddYears(-10) }

# One full scan: the log can be far past a 400-line tail by the time an attached client is
# handed to this script, and `Connected` is what says the world is up.
$worldUp = $false
if (Test-Path -LiteralPath $log) {
    $all = @(Get-Content -LiteralPath $log -ErrorAction SilentlyContinue)
    $worldUp = Test-ConnectedSince -Lines $all -Since $gameStarted
}

if (-not $worldUp) {
    Write-Host "waiting for a world: click PLAY, pick a character and press Play (timeout $TimeoutSeconds s)..."
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        # The wait only has to see new lines; a tail is enough and stays cheap.
        $tail = @(Get-Content -LiteralPath $log -Tail 200 -ErrorAction SilentlyContinue)
        if (Test-ConnectedSince -Lines $tail -Since $gameStarted) { $worldUp = $true; break }
        Start-Sleep -Milliseconds 500
    }
    if (-not $worldUp) {
        throw "the client did not report [Client] Connected within $TimeoutSeconds s; is it past the menus?"
    }
}
Write-Host "world is up ([Client] Connected)"
if ($SettleSeconds -gt 0) { Start-Sleep -Seconds $SettleSeconds }

$proc = Get-GameProcess -Id $gamePid
if (-not $proc) { throw "the client exited before injection" }

$result = [pscustomobject]@{
    Id             = $gamePid
    Handle         = $proc.MainWindowHandle
    Injected       = $null
    AlreadyInjected = $false
}

if ($DllPath) {
    $full = (Resolve-Path -LiteralPath $DllPath).Path
    if (Test-DllLoaded -Process $proc -Path $full) {
        # Re-injecting with LoadLibrary would hit DllMain a second time while the first
        # instance is still running: the probe would either refuse or duplicate its threads.
        # An attach is the common case for a rerun, so say so and use the loaded instance.
        Write-Host "probe already loaded in pid=$gamePid; not injecting again"
        $result.Injected = $full
        $result.AlreadyInjected = $true
    } else {
        # Inject-Dll.ps1 narrates with Write-Host, so its text is not capturable; the proof
        # that injection worked is the probe's shared block or log, which the caller checks.
        & (Join-Path $here 'Inject-Dll.ps1') -TargetPid $gamePid -DllPath $full
        if ($LASTEXITCODE -ne 0) { throw "Inject-Dll.ps1 exited $LASTEXITCODE" }
        $result.Injected = $full
    }
}

$result
