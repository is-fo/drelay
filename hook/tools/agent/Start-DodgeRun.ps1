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
#   1. writes the probe's ini (live=1, hook=1, capture=1, spawnlog=1, dumpwire=0)
#   2. launches the client, reaches a character in a world, injects DrelayState.dll
#   3. waits until the movement-integrator hook is reported
#   4. stops and tells the operator to walk into a dungeon with enemies
#   5. on Enter, starts Dodge-Live.ps1 for `-Seconds`, and releases on exit
#
# THE OPERATOR'S PART.  While the dodge is running it owns the heading: pressing WASD does
# not steer.  Walk into the dungeon BEFORE pressing Enter.  If it goes wrong, Ctrl+C
# releases; `Dodge-Live.ps1 -Stop` from another shell is the recovery for a killed host.
#
#   .\Start-DodgeRun.ps1 -Seconds 900                  # launch, inject, pause, dodge
#   .\Start-DodgeRun.ps1 -Seconds 900 -ProjDump        # + full-class ownership dumps
#   .\Start-DodgeRun.ps1 -Seconds 900 -ProjFields      # pin the measured disc/damage/owner offsets
#   .\Start-DodgeRun.ps1 -Seconds 900 -DirectionLean 2 # lean on the held direction (see below)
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
    # Air kept around the client's collision disc, world units. This is the one tuning knob
    # the 2026-12-10 run asked for: `--disc-margin 0` is the old "aim at the disc edge"
    # behaviour, and `0.15` is half a 30 ms sample of a 10 u/s bullet.
    [double] $DiscMargin = 0.15,
    # How strongly the dodge prefers the direction the player is holding over its own idea of
    # where to be, as a multiplier on the `intent` and `goal` score terms. 1 is the preset
    # unchanged; higher makes it weave along the held line instead of taking a wide detour
    # among the moves that are already safe; 0 is the safety-only A/B. Admission is untouched
    # either way -- see `--direction-lean` in DodgeHost/HostOptions.cs.
    [double] $DirectionLean = 1.0,
    # `auto` learns the input-frame rotation from the walked course; a number pins it. See
    # docs/hook/aot/HANDOFF-20261210-STEER-FRAME.md -- one dungeon walked half a turn off.
    [string] $Rotation = 'auto',
    # Per-threat decision lines (`--dump-threats`). On by default: the `threat` line is the
    # only record of what the host believed about each bullet, and the `hit` join is what
    # turns "it still gets hit" into a cause. ~25 MB for a 20-minute run.
    [switch] $NoThreatDump,
    # Capture the ownership evidence: the probe dumps the whole Projectile node
    # (0x5c0 bytes, past the old 0x180 cap) for the first wire-explained and the first
    # never-announced bullet in each zone, and logs the discovered ownership offset.
    # It is off by default because the dumps are ~45 log lines each.
    [switch] $ProjDump,
    # Pin the field offsets the live dumps measured (`projhits=0x55e projown=0x561
    # projdmg=0x510 projradius=0x328`) instead of letting the walk discover them.
    # OFF by default: discovery is the safer path (each offset is adopted from evidence and
    # re-validated on every read), and the 2026-12-10 20:06 run that lost the disc was a
    # budget accounting bug, fixed -- see docs/hook/aot/HANDOFF-20261210-DISC-STARVE.md.
    # Use this when a run's log says `radiusoff=0x0` and the disc is what is being judged:
    # a pin is re-validated on every read, so a stale one degrades to the fallback instead
    # of resurrecting the 2026-12-09 failure mode.
    [switch] $ProjFields,
    # The collision-grid A/B. The rebuilt probe publishes `drelayMapGrid` from the client's own
    # MapInfo/Tiles traffic and DodgeHost reads it into the snapshot by default; `-NoGrid` is
    # the pre-grid build's behaviour (`PathPlanner` -> NoGrid). Same binary, same session
    # shape, one flag -- see docs/hook/aot/COLLISION-GRID.md.
    [switch] $NoGrid,
    [switch] $Quiet
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$probe = Join-Path $repo 'hook\tools\native\StateProbe'
$dll = Join-Path $probe 'bin\DrelayState.dll'
$dodge = Join-Path $here 'Dodge-Live.ps1'

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$probeEvidence = Join-Path $repo "hook\obj\native\dodgerun-$Tag-$stamp"
$probeLog = Join-Path $probeEvidence 'state.log'
$game = $null

if (-not $NoLaunch) {
    # A STALE DLL IS THE SILENT failure this feature would otherwise ship: `drelayMapGrid` is
    # in the probe, so an old `DrelayState.dll` still injects and still dodges -- with no walls
    # and a one-line warning from the host. Rebuild when the source is newer, not only when the
    # binary is missing.
    $probeSources = @(
        (Join-Path $probe 'StateProbe.cpp'),
        (Join-Path $probe 'StateHost.c'),
        (Join-Path $probe 'build.ps1')
    )
    $needsBuild = -not (Test-Path -LiteralPath $dll)
    if (-not $needsBuild) {
        $dllTime = (Get-Item -LiteralPath $dll).LastWriteTimeUtc
        foreach ($src in $probeSources) {
            if ((Test-Path -LiteralPath $src) -and
                (Get-Item -LiteralPath $src).LastWriteTimeUtc -gt $dllTime) {
                $needsBuild = $true
                break
            }
        }
    }
    if ($needsBuild) {
        Write-Host "the probe needs a build (missing or older than its source); building it..."
        & (Join-Path $probe 'build.ps1')
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $dll)) {
            throw "DrelayState.dll is missing at $dll and the build failed"
        }
    }

    New-Item -ItemType Directory -Force -Path $probeEvidence | Out-Null

    # `dumpwire=0`: the dodge needs `capture=1` for the recv hook that parses 0x56, but not
    # the hex dumps of every frame.  `spawnlog=1` keeps the durable spawn lines, which are
    # the after-run evidence for what the host was reacting to.
    #
    # `projmem=1` IS THE POINT OF THIS RUN. The host's default source is `auto`, which uses
    # the memory walk the moment it is armed and only falls back to the wire ring before
    # that. Without this line there is no `drelayProjMem`, every frame reads `src=ring`, and
    # the run would prove nothing about the live bullets (HANDOFF-20261209-PROJMEM-CONSUMER).
    # `hitlog=1` writes the durable `hit` line (ProjHit 0x66): the wire's only removal
    # evidence, and the measurement the hit report reads.  It is separate from `spawnlog`
    # because hits are rare and worth keeping even when the spawn lines are not wanted.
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
mapgridlog=1
"@
    Set-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value $ini -Encoding ascii
    if ($ProjDump) {
        Add-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value 'projdump=1' -Encoding ascii
    }
    if ($ProjFields) {
        # The MEASURED layout (six live dumps plus every run that adopted it): the disc at
        # +0x328, damage at +0x510, HitsPlayer/PlayerOwned at +0x55e/+0x561.  A pin is still
        # validated on every read, so this can only ever degrade to the fallback.
        Add-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Encoding ascii -Value @(
            'projhits=0x55e', 'projown=0x561', 'projdmg=0x510', 'projradius=0x328')
    }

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
} else {
    Write-Host "attaching to an already-injected client (no launch, no new ini)"
}

Write-Host ""
Write-Host "================= DODGE RUN ================="
Write-Host "probe log : $probeLog"
Write-Host "preset    : $Preset"
Write-Host "lean      : $DirectionLean"
Write-Host "grid      : $(if ($NoGrid) { 'OFF (--no-grid A/B)' } else { 'on when drelayMapGrid is published' })"
Write-Host "disc      : $(if ($ProjFields) { 'PINNED (projradius=0x328)' } else { 'discovered from the live node' })"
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
    DiscMargin   = $DiscMargin
    DirectionLean = $DirectionLean
    Rotation     = $Rotation
}
if ($NoGrid) { $dodgeArgs['NoGrid'] = $true }
if (-not $NoThreatDump) { $dodgeArgs['DumpThreats'] = $true }
if ($Quiet) { $dodgeArgs['Quiet'] = $true }

& $dodge @dodgeArgs
$code = $LASTEXITCODE

Write-Host ""
Write-Host "dodge host exit: $code"
Write-Host "probe log      : $probeLog"
if ($game) { Write-Host "client pid     : $($game.Id)  (left running)" }
exit $code
