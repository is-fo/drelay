# Start-DodgeRun.ps1 -- one command for a live autododge session.
#
# WHY THIS EXISTS, AND WHY IT DOES NOT RUN A NEXUS DRY RUN FIRST.
#
# The dodge is a reaction to projectiles that are actually flying at the character.  A
# `-DryRun` in the Nexus exercises the decision on projectiles that are not aimed at the
# player, and it never writes `cmdSteer` -- so it cannot answer the only two questions a
# first run has: does the integrator apply the heading, and does the character leave the
# line.  This runner goes straight to a live session, with one pause for the operator to be
# in a fight before the dodge takes the wheel.
#
# WHAT IT DOES
#   0. builds the probe and the host (unless `-NoBuild`)
#   1. writes the probe's ini (live=1, hook=1, capture=1, spawnlog=1, hitlog=1,
#      projmem=1, projfind=1, dumpwire=0)
#   2. launches the client, reaches a character in a world, injects DrelayState.dll
#   3. waits until the movement-integrator hook is reported
#   4. stops and tells the operator to walk into a dungeon with enemies
#   5. on Enter, starts Dodge-Live.ps1 for `-Seconds`, and releases on exit
#
# The host's sensor is `-Sensor auto` by default: the wire model runs until the probe's
# memory walk has learned the projectile class, then every threat is the live position +
# measured velocity from `drelayProjMem`.  `-Sensor live` refuses to fall back; `-Sensor
# ring` is the old wire-only run.  `-Grid open` (default) supplies the local pathfinding
# window, so the old "walk around the projectile" route model runs again; `-Grid none` is
# the pre-path A/B.
#
# THE OPERATOR'S PART.  While the dodge is running it owns the heading: pressing WASD does
# not steer.  Walk into the dungeon BEFORE pressing Enter.  If it goes wrong, Ctrl+C
# releases; `Dodge-Live.ps1 -Stop` from another shell is the recovery for a killed host.
#
#   .\Start-DodgeRun.ps1 -Seconds 900                  # launch, inject, pause, dodge
#   .\Start-DodgeRun.ps1 -NoLaunch -Seconds 900        # attach to an injected client
#   .\Start-DodgeRun.ps1 -NoPause -Seconds 120         # start the dodge immediately
#   .\Start-DodgeRun.ps1 -GamePath "D:\Games\Darza's Dominion"   # skip auto-discovery
#
# The client is left running (the probe's own `seconds` keeps it) so the capture and the
# `ProjHit` join can be read afterwards.
[CmdletBinding()]
param(
    [int] $Seconds = 900,
    [string] $Tag = 'dodge',
    [ValidateSet('balanced', 'assist', 'evasive')]
    [string] $Preset = 'balanced',
    [switch] $NoLaunch,
    [switch] $NoPause,
    [int] $ProbeSeconds = 7200,
    [string] $SteerKey = 'd',
    [string] $GamePath,
    [double] $Speed = 10.0,
    [double] $PlayerRadius = 0.25,
    [double] $BulletRadius = 0.16,
    [int] $MaxThreats = 0,
    [string] $SpeedTable = '',
    [ValidateSet('auto', 'live', 'ring')]
    [string] $Sensor = 'auto',
    [ValidateSet('open', 'none')]
    [string] $Grid = 'open',
    [int] $GridRadius = 64,
    [int] $ListOff = 8,
    [switch] $DumpThreats,
    [switch] $NoBuild,
    [switch] $Quiet
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$probe = Join-Path $repo 'hook\tools\native\StateProbe'
$dll = Join-Path $probe 'bin\DrelayState.dll'
$hostProject = Join-Path $repo 'hook\tools\DodgeHost'
$dodge = Join-Path $here 'Dodge-Live.ps1'

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$probeEvidence = Join-Path $repo "hook\obj\native\dodgerun-$Tag-$stamp"
$probeLog = Join-Path $probeEvidence 'state.log'
$game = $null

# Build both halves by default: the host reads the probe's block layout by offset, so a probe
# and a host from different sessions are a silent wrong read, not a compile error.  `-NoBuild`
# is for a run that has just been built and checked.
if (-not $NoBuild) {
    Write-Host "building the probe..."
    & (Join-Path $probe 'build.ps1')
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $dll)) {
        throw "DrelayState.dll is missing at $dll and the build failed"
    }
    Write-Host "building DodgeHost..."
    $dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
    if (-not $dotnet) { throw "dotnet is not on PATH; DodgeHost cannot be built" }
    Push-Location $hostProject
    try {
        & $dotnet.Source build -c Release --nologo -v q
        if ($LASTEXITCODE -ne 0) { throw "DodgeHost did not build" }
    } finally { Pop-Location }
}

if (-not $NoLaunch) {
    New-Item -ItemType Directory -Force -Path $probeEvidence | Out-Null

    # `dumpwire=0`: the dodge needs `capture=1` for the recv hook that parses 0x56, but not
    # the hex dumps of every frame.  `spawnlog=1` keeps the durable spawn lines, which are
    # the after-run evidence for what the host was reacting to.  `hitlog=1` keeps one line
    # per `ProjHit` (0x66): the hit is the only removal evidence the wire carries, and the
    # line is what `hit_join.py`/`hit_angle.py` can run on without a relay.
    #
    # `projmem=1` is the point of this build: the probe reads the client's own projectile
    # objects and publishes live positions + measured velocities to `drelayProjMem`, which
    # the host uses instead of extrapolating every spawn from the wire.  The pinned layer
    # offsets are verified on the first walk, so this costs one frame, not a scan.
    $ini = @"
log=$probeLog
frameriva=0x2c60e5
window=1
seconds=$ProbeSeconds
capture=1
dumpwire=0
discover=1
discoverdelayms=2000
live=1
hook=1
hookrva=0x45b350
steerkey=$SteerKey
focusguard=1
spawnlog=1
hitlog=1
projmem=1
projfind=1
projdump=1
layeroff=0x728
listoff=$ListOff
listmode=0
"@
    Set-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value $ini -Encoding ascii

    Write-Host "launching, reaching a world, injecting the probe..."
    $enter = @{ DllPath = $dll }
    if ($GamePath) { $enter.GamePath = $GamePath }
    $game = & (Join-Path $here 'Enter-World.ps1') @enter
    Write-Host "client pid=$($game.Id); waiting for the movement-integrator hook..."

    $deadline = (Get-Date).AddSeconds(90)
    $found = $false
    while ((Get-Date) -lt $deadline) {
        if (Test-Path -LiteralPath $probeLog) {
            $text = Get-Content -LiteralPath $probeLog -ErrorAction SilentlyContinue
            if (($text | Select-String -SimpleMatch 'hook: integrator' -Quiet) -or
                ($text | Select-String -SimpleMatch 'discover FOUND' -Quiet)) {
                $found = $true
                break
            }
        }
        Start-Sleep -Seconds 1
    }
    if (-not $found) {
        throw "the probe never reported the integrator hook or a discovery within 90 s; read $probeLog"
    }
    $hookLine = Get-Content -LiteralPath $probeLog -ErrorAction SilentlyContinue |
                Select-String -SimpleMatch 'hook: integrator' | Select-Object -First 1
    if ($hookLine) { Write-Host $hookLine.Line -ForegroundColor Green }

    # The memory sensor needs the layer to resolve (the pin is verified, or the scan finds it).
    # This is a short wait, not a gate: the host's `auto` sensor uses the wire model until the
    # live set is armed, so a reader that is slow to learn only costs accuracy, not the run.
    $pmDeadline = (Get-Date).AddSeconds(20)
    $pmFound = $false
    while ((Get-Date) -lt $pmDeadline) {
        $text = Get-Content -LiteralPath $probeLog -ErrorAction SilentlyContinue
        if (($text | Select-String -SimpleMatch 'projmem pinned layer verified' -Quiet) -or
            ($text | Select-String -SimpleMatch 'projfind FOUND' -Quiet)) {
            $pmFound = $true
            break
        }
        Start-Sleep -Milliseconds 500
    }
    if ($pmFound) {
        Get-Content -LiteralPath $probeLog -ErrorAction SilentlyContinue |
            Select-String -SimpleMatch 'projmem pinned layer verified', 'projfind FOUND' |
            Select-Object -First 1 | ForEach-Object { Write-Host $_.Line -ForegroundColor Green }
    } else {
        Write-Host "warning: the memory sensor has not resolved the layer yet; " -ForegroundColor Yellow -NoNewline
        Write-Host "the host will use the wire ring until it does (watch the state.log)."
    }
} else {
    Write-Host "attaching to an already-injected client (no launch, no new ini)"
}

Write-Host ""
Write-Host "================= DODGE RUN ================="
Write-Host "probe log : $probeLog"
Write-Host "preset    : $Preset"
Write-Host "sensor    : $Sensor"
Write-Host "path grid : $Grid (radius $GridRadius)"
Write-Host "duration  : $Seconds s"
Write-Host ""
Write-Host "Now: walk through a portal into a dungeon with enemies. Stand in the open"
Write-Host "where shooters can see you. The dodge will take the heading when it starts,"
Write-Host "so be where you want to be BEFORE pressing Enter."
Write-Host ""
Write-Host "While it runs: the dodge owns the heading (WASD will not steer). The relay's"
Write-Host "auto-nexus can still extract you on low HP -- that is the relay, not a fault."
Write-Host "============================================"
Write-Host ""

if (-not $NoPause) {
    Read-Host "Press Enter to START the dodge (Ctrl+C to cancel)" | Out-Null
}

$dodgeArgs = @{
    Seconds      = $Seconds
    Tag          = $Tag
    Preset       = $Preset
    Speed        = $Speed
    PlayerRadius = $PlayerRadius
    BulletRadius = $BulletRadius
    Sensor       = $Sensor
    Grid         = $Grid
    GridRadius   = $GridRadius
}
if ($Quiet) { $dodgeArgs['Quiet'] = $true }
if ($MaxThreats -gt 0) { $dodgeArgs['MaxThreats'] = $MaxThreats }
if ($SpeedTable) { $dodgeArgs['SpeedTable'] = $SpeedTable }
if ($DumpThreats) { $dodgeArgs['DumpThreats'] = $true }

& $dodge @dodgeArgs
$code = $LASTEXITCODE

Write-Host ""
Write-Host "dodge host exit: $code"
Write-Host "probe log      : $probeLog"
if ($game) { Write-Host "client pid     : $($game.Id)  (left running)" }
exit $code
