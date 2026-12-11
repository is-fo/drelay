# Dodge-Live.ps1 -- start the autododge host against an injected DrelayState probe.
#
# WHAT THIS IS.  `hook/tools/DodgeHost` is the decision host: it reads the probe's
# `drelayState` (player position), `drelayProjMem` (live projectile positions + measured
# velocities) and `drelayProjectiles`/`drelayHits` (the wire fallback and the hit evidence),
# runs the legacy `DodgeSolver` -- compiled from
# `hook/managed/Drelay.Bootstrap/DodgeSolver.cs`, the same source the offline harness tests
# -- and writes `cmdAngle`/`cmdSteer`.  The probe applies the heading inside the client's own
# movement integrator: no key is synthesised, and the game does not need the foreground.
#
# THE SOURCE.  `-Source auto` (default) uses the live memory set as soon as the walk is
# armed, and the wire's spawn model until then.  `-Source mem` never falls back (it refuses
# to start without `projmem=1`); `-Source ring` forces the old model.  The host's own flag
# is `--source`; `--sensor` is not a thing on this build.
#
# BEFORE IT STARTS, THE PROBE MUST BE CAPTURING.  It needs `live=1`, `hook=1` and `capture=1`
# in `bin\drelay-state.ini`; `Start-LiveRun.ps1` writes all three.  `-Read` shows whether they
# are in force (`hookState 1` on the integrator, a `ring` section with a moving head).
#
# READ THIS BEFORE THE FIRST LIVE RUN.  The dodge *steers the character*.  The normal way in
# is `Start-DodgeRun.ps1`: it attaches/launches, waits for a world, injects the probe, waits
# for a hooked, ticking integrator, and then starts the host without a pause.  While it is
# steering, it owns the heading -- the operator's own hands and the client's keyboard are not
# consulted -- and `cmdSteer` is held until the threat set empties.  The host releases the
# command on Ctrl+C, on the probe dying, and on every exit.
#
# `-DryRun` is a seam-debugging tool, not a stage of the protocol: it never writes `cmdSteer`,
# so it cannot answer whether the movement integrator applies the heading -- which is the only
# question a first live run has.  The write path is exercised offline by
# `hook/tools/DodgeHost/Test-DodgeHost.ps1` (`sim`), and the first real run is live.
#
#   .\Start-DodgeRun.ps1                   # the normal live run (launch, inject, dodge)
#   .\Dodge-Live.ps1 -Read                 # seam + ring + one decision, no writes
#   .\Dodge-Live.ps1 -DryRun               # decide and log, for a seam fault
#   .\Dodge-Live.ps1                       # attach: dodge on an already-injected client
#   .\Dodge-Live.ps1 -NoLog                # the same, with no evidence files
#   .\Dodge-Live.ps1 -Seconds 60           # a bounded diagnostic, not the normal run
#   .\Dodge-Live.ps1 -Stop                 # release cmdSteer from this shell
#
# The decision log lands in `hook\obj\native\dodge-<tag>-<stamp>\dodge.log`; one line per
# decision, with the solver's action, reason, candidate counts and durability.  Compare
# `ProjHit` counts before and after with `hook\tools\native\hit_join.py`.
[CmdletBinding()]
param(
    [int] $Seconds = 0,
    [string] $Tag = 'dodge',
    [ValidateSet('balanced', 'assist', 'evasive')]
    [string] $Preset = 'balanced',
    [switch] $DryRun,
    [double] $Speed = 10.0,
    [double] $PlayerRadius = 0.25,
    [double] $BulletRadius = 0.16,
    [double] $DiscMargin = 0.15,
    # Multiplier on the two score terms that point at the direction the player is HOLDING
    # (`intent` and `goal`), applied after the preset. 1 = the preset unchanged; 2 = twice the
    # pull, still inside the same admissibility test; 0 = safety only (the A/B's off position).
    # This is the "more eager to please the held direction" knob -- see HostOptions.cs.
    [double] $DirectionLean = 1.0,
    # `auto` learns the input-frame rotation from the course the character walks (the 13:14 run
    # walked half a turn off with the old assumed 0); a number pins it, e.g. `-Rotation 3.14159`.
    [string] $Rotation = 'auto',
    [double] $MaxAge = 2.0,
    [int] $MaxThreats = 0,
    [int[]] $IgnoreOwner = @(),
    [string] $SpeedTable = '',
    [ValidateSet('auto', 'mem', 'ring')]
    [string] $Source = 'auto',
    # The collision-grid A/B. The grid is on by default when the rebuilt probe publishes
    # `drelayMapGrid`; `-NoGrid` hands the solver `Grid = default` (PathPlanner -> NoGrid) and is
    # the pre-grid build's behaviour. One binary, one flag: the only honest comparison.
    [switch] $NoGrid,
    [switch] $DumpThreats,
    [switch] $Read,
    [switch] $Stop,
    [switch] $Quiet,
    # Write `dodge.log` (decisions, hits, optional threats). Off = no evidence directory.
    [bool] $Log = $true,
    [switch] $NoLog
)

$ErrorActionPreference = 'Stop'
try { [void][System.Reflection.Assembly]::LoadWithPartialName('System.Core') } catch { }
$logging = $Log -and -not $NoLog

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$project = Join-Path $repo 'hook\tools\DodgeHost'
$dll = Join-Path $project 'bin\Release\DodgeHost.dll'
$exe = Join-Path $project 'bin\Release\DodgeHost.exe'


# ------------------------------------------------------------------------- -Stop
if ($Stop) {
    try {
        $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayState')
        $v = $mmf.CreateViewAccessor()
    } catch {
        throw "no drelayState shared block: is DrelayState.dll injected? ($($_.Exception.Message))"
    }
    $v.Write(192, [int]0)
    $v.Dispose(); $mmf.Dispose()
    Write-Host "cmdSteer=0 (dodge released)"
    return
}

# ------------------------------------------------------------------------- build if needed
$dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
if (-not (Test-Path -LiteralPath $dll)) {
    if (-not $dotnet) {
        throw "DodgeHost is not built ($dll) and dotnet is not on PATH; build it with: dotnet build -c Release $project"
    }
    Write-Host "building DodgeHost..."
    Push-Location $project
    try {
        & $dotnet.Source build -c Release --nologo -v q
        if ($LASTEXITCODE -ne 0) { throw "DodgeHost did not build" }
    } finally { Pop-Location }
}

# `dotnet DodgeHost.dll` is preferred over the apphost: it is the same code, and it works from
# every shell including an agent harness that launches workspace executables with a token that
# cannot open the probe's shared block for write.  The apphost remains for a machine without
# the SDK.
if ($dotnet) {
    $program = $dotnet.Source
    $prefix = @($dll)
} else {
    $program = $exe
    $prefix = @()
}

$culture = [System.Globalization.CultureInfo]::InvariantCulture
$num = {
    param([double] $v)
    return $v.ToString('0.0####', $culture)
}

# ------------------------------------------------------------------------- -Read
if ($Read) {
    & $program @prefix read
    exit $LASTEXITCODE
}

# ------------------------------------------------------------------------- live
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$evidence = $null
$logPath = $null
if ($logging) {
    $evidence = Join-Path $repo "hook\obj\native\$Tag-$stamp"
    New-Item -ItemType Directory -Force -Path $evidence | Out-Null
    $logPath = Join-Path $evidence 'dodge.log'
}

$hostArgs = @(
    'live',
    '--hz', '50',
    '--preset', $Preset,
    '--speed', (& $num $Speed),
    '--player-radius', (& $num $PlayerRadius),
    '--disc-margin', (& $num $DiscMargin),
    '--direction-lean', (& $num $DirectionLean),
    '--rotation', $Rotation,
    '--bullet-radius', (& $num $BulletRadius),
    '--max-age', (& $num $MaxAge),
    '--source', $Source
)
# 0 (the default) is the host's "until Ctrl+C"; only a positive value is a bound.
if ($Seconds -gt 0) { $hostArgs += @('--seconds', "$Seconds") }
if ($logging) { $hostArgs += @('--log', $logPath) }
if ($DryRun) { $hostArgs += '--dry-run' }
if ($NoGrid) { $hostArgs += '--no-grid' }
if ($Quiet) { $hostArgs += '--quiet' }
if ($DumpThreats) {
    if ($logging) { $hostArgs += '--dump-threats' }
    else { Write-Warning "-DumpThreats needs a log and -NoLog was given; continuing without it" }
}
if ($SpeedTable) { $hostArgs += @('--speed-table', $SpeedTable) }
if ($MaxThreats -gt 0) { $hostArgs += @('--max-threats', "$MaxThreats") }
foreach ($owner in $IgnoreOwner) { $hostArgs += @('--ignore-owner', "$owner") }

Write-Host ""
Write-Host "autododge host"
Write-Host "  preset     : $Preset"
Write-Host "  lean       : $DirectionLean (held-direction terms x this; 1 = preset)"
Write-Host "  source     : $Source"
Write-Host "  grid       : $(if ($NoGrid) { 'OFF (--no-grid A/B)' } else { 'on when drelayMapGrid is published' })"
Write-Host "  dry run    : $([bool]$DryRun)"
Write-Host "  disc       : player $PlayerRadius + margin $DiscMargin (tests against $($PlayerRadius + $DiscMargin))"
Write-Host "  rotation   : $Rotation (auto learns it from the walked course)"
Write-Host "  duration   : $(if ($Seconds -gt 0) { "$Seconds s" } else { 'until Ctrl+C / the probe stops' })"
Write-Host "  evidence   : $(if ($evidence) { $evidence } else { 'OFF (-NoLog)' })"
Write-Host ""
Write-Host "The dodge steers the character; while cmdSteer is set the host owns the heading."
Write-Host "Ctrl+C releases the command, and so does the host on every exit path."
Write-Host ""

& $program @prefix @hostArgs
$code = $LASTEXITCODE

# ------------------------------------------------------------------------- summary
$lines = @()
if ($logPath -and (Test-Path -LiteralPath $logPath)) {
    $lines = Get-Content -LiteralPath $logPath -ErrorAction SilentlyContinue
}
$actions = @{}
foreach ($line in $lines) {
    if ($line -match ' action=(\w+)') {
        $a = $Matches[1]
        if ($actions.ContainsKey($a)) { $actions[$a]++ } else { $actions[$a] = 1 }
    }
}
$reasons = @{}
foreach ($line in $lines) {
    if ($line -match ' reason=(\w+)') {
        $r = $Matches[1]
        if ($reasons.ContainsKey($r)) { $reasons[$r]++ } else { $reasons[$r] = 1 }
    }
}
$moves = if ($actions.ContainsKey('Move')) { $actions['Move'] } else { 0 }
$logLabel = if ($logPath) { $logPath } else { '(none)' }

Write-Host ""
[pscustomobject]@{
    Exit      = $code
    Decisions = $lines.Count
    Moves     = $moves
    Actions   = (($actions.GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Key)=$($_.Value)" }) -join ' ')
    Reasons   = (($reasons.GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Key)=$($_.Value)" }) -join ' ')
    Log       = $logLabel
} | Format-List

switch ($code) {
    0 { break }
    2 { Write-Warning "the probe's shared blocks were not found; inject DrelayState.dll first (Start-LiveRun.ps1)" }
    3 { Write-Warning "the movement integrator is not hooked; the probe needs hook=1 (Start-LiveRun.ps1 writes it)" }
    4 { Write-Warning "drelayState was not the probe's block, or the probe died mid-run" }
    5 { Write-Warning "the probe stopped publishing frames mid-run" }
    default { Write-Warning "DodgeHost exited $code" }
}
exit $code
