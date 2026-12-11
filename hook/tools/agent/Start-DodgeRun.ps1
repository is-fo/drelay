# Start-DodgeRun.ps1 -- one command for a live autododge session.
#
# WHAT IT DOES
#   1. writes the probe's ini (live=1, hook=1, capture=1, projmem=1, no discovery walk)
#   2. attaches to the running client, or launches it, and waits for you to reach a world
#   3. injects DrelayState.dll
#   4. waits until the movement-integrator hook has produced a frame
#   5. starts Dodge-Live.ps1, which runs until you stop it
#
# YOU CLICK THROUGH THE MENUS.  This used to automate PLAY -> character -> Play and then
# pause for you to walk into a dungeon.  Both are gone: the dodge is ready as soon as the
# probe is, and the operator owns the menus.  Get into a world; the dodge starts when the
# hook is live and takes the heading only when there is something to dodge.
#
# THE OPERATOR'S PART.  While the dodge is steering it owns the heading: WASD does not
# steer.  Ctrl+C releases the command (the host's own exit path does it too);
# `Dodge-Live.ps1 -Stop` from another shell is the recovery for a killed host.
#
#   .\Start-DodgeRun.ps1                          # the defaults below: launch, inject, dodge
#   .\Start-DodgeRun.ps1 -NoLaunch                # use the client you already have running
#   .\Start-DodgeRun.ps1 -Log:$false              # no probe log, no decision log
#   .\Start-DodgeRun.ps1 -NoLog                   # the same, spelled shorter
#   .\Start-DodgeRun.ps1 -ProjDump                # + full-class ownership dumps
#   .\Start-DodgeRun.ps1 -ProjFields              # pin the measured disc/damage/owner offsets
#   .\Start-DodgeRun.ps1 -NoGrid                  # the pre-grid A/B
#   .\Start-DodgeRun.ps1 -GamePath "D:\Games\Darza's Dominion"   # skip auto-discovery
#
# THE DEFAULTS ARE THE GOOD CONFIG.  Tag=disc20, DirectionLean=2.0 and DiscMargin=0.1 are
# the configuration the 2026-12-10 runs settled on, so the bare command is the run.
#
# NO TIMEOUT.  The dodge host runs until the client exits, the probe dies, or you press
# Ctrl+C.  There is no -Seconds; a timed run is `Dodge-Live.ps1 -Seconds N` when a bounded
# diagnostic is what you actually want.
[CmdletBinding()]
param(
    [string] $Tag = 'disc20',
    [ValidateSet('balanced', 'assist', 'evasive')]
    [string] $Preset = 'balanced',
    [switch] $NoLaunch,
    [string] $GamePath,
    [double] $Speed = 10.0,
    [double] $PlayerRadius = 0.25,
    [double] $BulletRadius = 0.16,
    # Air kept around the client's collision disc, world units. 0 is the old "aim at the
    # disc edge" behaviour; 0.1 is the 2026-12-10 disc20 configuration.
    [double] $DiscMargin = 0.1,
    # Multiplier on the two score terms that point at the held direction, after the preset.
    # 1 is the preset unchanged; 2.0 is the disc20 configuration.
    [double] $DirectionLean = 2.0,
    # `auto` learns the input-frame rotation from the course the character walks; a number
    # pins it. See docs/hook/aot/HANDOFF-20261210-STEER-FRAME.md.
    [string] $Rotation = 'auto',
    # Per-threat decision lines (`--dump-threats`). On by default: the `threat` line is the
    # only record of what the host believed about each bullet. Requires a log.
    [switch] $NoThreatDump,
    # Capture the ownership evidence: the probe dumps the whole Projectile node for the
    # first wire-explained and the first never-announced bullet in each zone.
    [switch] $ProjDump,
    # Pin the field offsets the live dumps measured (`projhits=0x55e projown=0x561
    # projdmg=0x510 projradius=0x328`) instead of letting the walk discover them.
    [switch] $ProjFields,
    # Ignore drelayMapGrid: the pre-grid A/B. Same binary, same session shape, one flag.
    [switch] $NoGrid,
    [switch] $Quiet,
    # Write the probe's state.log and the host's dodge.log. The two are one switch on
    # purpose: a run that keeps half its evidence is harder to read than one that keeps none.
    [bool] $Log = $true,
    # Convenience alias for -Log:$false (a switch is what most callers type).
    [switch] $NoLog
)

$ErrorActionPreference = 'Stop'
try { [void][System.Reflection.Assembly]::LoadWithPartialName('System.Core') } catch { }

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$probe = Join-Path $repo 'hook\tools\native\StateProbe'
$dll = Join-Path $probe 'bin\DrelayState.dll'
$dodge = Join-Path $here 'Dodge-Live.ps1'
$logging = $Log -and -not $NoLog

if ($NoLaunch -and -not (Test-Path -LiteralPath $dll)) {
    throw "DrelayState.dll is missing at $dll; build it with: .\hook\tools\native\StateProbe\build.ps1"
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$probeEvidence = $null
$probeLog = $null

if ($logging) {
    $probeEvidence = Join-Path $repo "hook\obj\native\dodgerun-$Tag-$stamp"
    $probeLog = Join-Path $probeEvidence 'state.log'
}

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
}

if ($logging) {
    New-Item -ItemType Directory -Force -Path $probeEvidence | Out-Null
} elseif ($ProjDump) {
    Write-Warning "-ProjDump writes the class dumps to the probe log; -NoLog discards them"
}

# `discover=0` IS DELIBERATE.  Live steering uses the integrator detour at `hookrva`; it does
# not need the behavioural W/A/S/D scan, and that scan makes the character walk at startup.
# `projmem=1` is the point of the run: the host uses the memory walk as soon as it is armed.
# `hitlog=1` keeps the durable `hit` line (ProjHit 0x66), the wire's only removal evidence.
$probeTarget = if ($logging) { $probeLog } else { 'NUL' }
$spawnLog = if ($logging) { 1 } else { 0 }
$hitLog = if ($logging) { 1 } else { 0 }
$mapGridLog = if ($logging) { 1 } else { 0 }
$ini = @"
log=$probeTarget
frameriva=0x2c60e5
window=1
seconds=0
capture=1
dumpwire=0
discover=0
live=1
hook=1
hookrva=0x45b350
focusguard=1
spawnlog=$spawnLog
hitlog=$hitLog
projmem=1
projfind=1
mapgridlog=$mapGridLog
"@
Set-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value $ini -Encoding ascii
if ($ProjDump) {
    Add-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value 'projdump=1' -Encoding ascii
}
if ($ProjFields) {
    Add-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Encoding ascii -Value @(
        'projhits=0x55e', 'projown=0x561', 'projdmg=0x510', 'projradius=0x328')
}

function Read-ProbeState {
    # `drelayState` is the probe's live seam.  `hookState` (216) is 1 once the integrator
    # detour is installed; `hookHits` (224) only advances when the detour actually runs, so
    # it is the difference between "loaded" and "in a world and ticking".
    $map = $null
    $view = $null
    try {
        try {
            $map = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting(
                'drelayState', [System.IO.MemoryMappedFiles.MemoryMappedFileRights]::Read)
        } catch {
            $map = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayState')
        }
        $view = $map.CreateViewAccessor(0, 0, [System.IO.MemoryMappedFiles.MemoryMappedFileAccess]::Read)
        return [pscustomobject]@{
            HookState = $view.ReadInt32(216)
            HookHits  = $view.ReadInt64(224)
        }
    } catch {
        return $null
    } finally {
        if ($view) { $view.Dispose() }
        if ($map) { $map.Dispose() }
    }
}

$enter = @{ DllPath = $dll }
if ($GamePath) { $enter.GamePath = $GamePath }
if ($NoLaunch) { $enter.NoLaunch = $true }
$game = & (Join-Path $here 'Enter-World.ps1') @enter
Write-Host "client pid=$($game.Id); waiting for the movement-integrator hook..."
if ($game.AlreadyInjected) {
    Write-Host "note: the probe was already loaded; its ini from that injection stays in force" -ForegroundColor Yellow
    if (-not $logging) {
        Write-Host "      -NoLog cannot silence an already-running probe; restart the client for that" -ForegroundColor Yellow
    }
}

# Wait for the detour to have RUN, not just to have been installed: a probe loaded while
# the client is still on a menu reports hookState=1 while publishing no frames, and the host
# would abort 6 s later.  hookState=2 is a real failure and is named immediately; otherwise
# wait for a world frame (10 minutes is enough for a slow login, and Ctrl+C still works).
$deadline = (Get-Date).AddMinutes(10)
$ready = $false
$lastHint = Get-Date
while ((Get-Date) -lt $deadline) {
    $st = Read-ProbeState
    if ($st -and $st.HookState -eq 2) {
        $where = if ($probeLog) { "read $probeLog" } else { "rerun with -Log:`$true for details" }
        throw "the probe could not install the movement-integrator hook (hookState=2); $where"
    }
    if ($st -and $st.HookState -eq 1 -and $st.HookHits -gt 0) {
        $ready = $true
        break
    }
    if (((Get-Date) - $lastHint).TotalSeconds -ge 20) {
        $lastHint = Get-Date
        if ($st -and $st.HookState -eq 1) {
            Write-Host "  hook is installed; waiting for the client to reach a world..."
        } else {
            Write-Host "  waiting for the probe's integrator hook..."
        }
    }
    Start-Sleep -Seconds 1
}
if (-not $ready) {
    $where = if ($probeLog) { "read $probeLog" } else { "the probe log was disabled; rerun with -Log:`$true for details" }
    throw "the probe never reported a hooked, ticking integrator within 10 minutes; $where"
}
if ($probeLog -and (Test-Path -LiteralPath $probeLog)) {
    $hookLine = Get-Content -LiteralPath $probeLog -ErrorAction SilentlyContinue |
                Select-String -SimpleMatch 'hook: integrator' | Select-Object -First 1
    if ($hookLine) { Write-Host $hookLine.Line -ForegroundColor Green }
}

Write-Host ""
Write-Host "================= DODGE RUN ================="
Write-Host "probe log : $(if ($probeLog) { $probeLog } else { 'OFF (-NoLog)' })"
Write-Host "preset    : $Preset"
Write-Host "lean      : $DirectionLean"
Write-Host "disc      : margin $DiscMargin (tests against $($PlayerRadius + $DiscMargin) + bullet radius)"
Write-Host "grid      : $(if ($NoGrid) { 'OFF (--no-grid A/B)' } else { 'on when drelayMapGrid is published' })"
Write-Host "rotation  : $Rotation (auto learns it from the walked course)"
Write-Host "duration  : until the client exits or Ctrl+C"
Write-Host ""
Write-Host "The dodge now owns the heading whenever it has something to dodge. Ctrl+C"
Write-Host "releases the command. The relay's auto-nexus can still extract you on low"
Write-Host "HP -- that is the relay, not a fault."
Write-Host "============================================"
Write-Host ""

$dodgeArgs = @{
    Tag           = $Tag
    Preset        = $Preset
    Speed         = $Speed
    PlayerRadius  = $PlayerRadius
    BulletRadius  = $BulletRadius
    DiscMargin    = $DiscMargin
    DirectionLean = $DirectionLean
    Rotation      = $Rotation
}
if ($NoGrid) { $dodgeArgs['NoGrid'] = $true }
if (-not $NoThreatDump -and $logging) { $dodgeArgs['DumpThreats'] = $true }
if ($Quiet) { $dodgeArgs['Quiet'] = $true }
if (-not $logging) { $dodgeArgs['NoLog'] = $true }

& $dodge @dodgeArgs
$code = $LASTEXITCODE

Write-Host ""
Write-Host "dodge host exit: $code"
if ($probeLog) { Write-Host "probe log      : $probeLog" }
if ($game) { Write-Host "client pid     : $($game.Id)  (left running)" }
exit $code
