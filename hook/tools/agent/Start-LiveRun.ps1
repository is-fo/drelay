# Start-LiveRun.ps1 -- one command for an operator-run live capture.
#
# Why: a *projectile* capture needs a human to walk into a dungeon and let enemies
# shoot at them.  This script does everything around that: it writes a self-
# describing ini, launches through Enter-World.ps1 (which now waits for the client to
# reach a world while you click through the menus), waits until MoveAngle has been
# discovered, and then prints what to do and where the evidence is.
#
#   .\Start-LiveRun.ps1                       # capture "live", waits for Enter
#   .\Start-LiveRun.ps1 -Tag ambush -Seconds 1800
#   .\Start-LiveRun.ps1 -NoWait               # do not block on Read-Host
#   .\Start-LiveRun.ps1 -GamePath "D:\Games\Darza's Dominion"
#
# The client's install is discovered when -GamePath is not given (see Find-GamePath.ps1).
# The probe keeps running until the client exits or `seconds` elapses; there is
# no unload, so the evidence is complete when the game is closed.  The relay's
# own structured log is the ground truth for the same window: `proxy\work\logs\
# events-*.jsonl`.  Nothing here polls the relay; it prints the path.
[CmdletBinding()]
param(
    [string] $Tag = 'live',
    [int] $Seconds = 3600,
    [string] $SteerKey = 'd',
    [string] $GamePath,
    [switch] $NoWait,
    [switch] $NoLaunch,
    [int] $TargetPid = 0
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$probe = Join-Path $repo 'hook\tools\native\StateProbe'
$dll = Join-Path $probe 'bin\DrelayState.dll'
if (-not (Test-Path -LiteralPath $dll)) { throw "the probe DLL is not built: $dll" }

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$evidence = Join-Path $repo "hook\obj\native\$Tag-$stamp"
New-Item -ItemType Directory -Force -Path $evidence | Out-Null
$log = Join-Path $evidence 'state.log'

$ini = @"
log=$log
frameriva=0x6e91a1
window=1
seconds=$Seconds
capture=1
dumpwire=1
dumpwirelimit=200
discover=0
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
projstride=1
"@
Set-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value $ini -Encoding ascii

Write-Host "launching, reaching a world, injecting the probe..."
$enter = @{ DllPath = $dll }
if ($GamePath) { $enter.GamePath = $GamePath }
if ($NoLaunch) { $enter.NoLaunch = $true }
if ($TargetPid -gt 0) { $enter.TargetPid = $TargetPid }
$game = & (Join-Path $here 'Enter-World.ps1') @enter
Write-Host "client pid=$($game.Id); waiting for the movement integrator hook / discovery..."

# Live steering needs the integrator hook (hook=1), not discovery.  Discovery is
# still logged because it names the MoveAngle copies and is what watch mode uses.
$deadline = (Get-Date).AddSeconds(90)
$found = $false
while ((Get-Date) -lt $deadline) {
    if (Test-Path -LiteralPath $log) {
        $text = Get-Content -LiteralPath $log -ErrorAction SilentlyContinue
        if (($text | Select-String -SimpleMatch 'hook: integrator' -Quiet) -or
            ($text | Select-String -SimpleMatch 'discover FOUND' -Quiet)) {
            $found = $true
            break
        }
    }
    Start-Sleep -Seconds 1
}
if (-not $found) {
    throw "neither 'hook: integrator ... hooked' nor 'discover FOUND' within 90 s; read $log"
}

$hookLine = Get-Content -LiteralPath $log -ErrorAction SilentlyContinue |
            Select-String -SimpleMatch 'hook: integrator' | Select-Object -First 1
if ($hookLine) { Write-Host $hookLine.Line -ForegroundColor Green }
$findLine = Get-Content -LiteralPath $log -ErrorAction SilentlyContinue |
            Select-String -SimpleMatch 'discover FOUND' | Select-Object -First 1
if ($findLine) { Write-Host $findLine.Line -ForegroundColor Green }

Write-Host ""
Write-Host "================= LIVE RUN ================="
Write-Host "probe log : $log"
Write-Host "relay log : proxy\work\logs\events-*.jsonl  (the live one is the newest)"
Write-Host ""
Write-Host "What to do now (2-5 minutes; more is better):"
Write-Host "  1. walk through a portal into a dungeon with enemies"
Write-Host "  2. let enemies shoot at you -- take real projectile hits, do not just"
Write-Host "     kite out of range; a few deaths are fine and useful"
Write-Host "  3. if the map allows it, stand still in the open for 20-30 s while a"
Write-Host "     shooter fires, so the walk sees a clean set of live bullets"
Write-Host "  4. CHANGE ZONE at least once (another portal, or die and respawn): the"
Write-Host "     World object is replaced at a transition and the walk must follow it"
Write-Host "  5. finish by returning to the Nexus or closing the client"
Write-Host ""
Write-Host "This run is a MEMORY capture: the probe reads the client's own projectile"
Write-Host "objects every logic tick and logs what it found (projfind / projvote /"
Write-Host "projmem / projlearn lines).  Nothing needs typing into the game; do not run"
Write-Host "other steering scripts during the capture.  When you are done, press Enter"
Write-Host "here so the run is closed out with a summary."
Write-Host "============================================"
Write-Host ""

if (-not $NoWait) {
    Read-Host "Press Enter when the run is done" | Out-Null
}

$wire = @()
if (Test-Path -LiteralPath $log) {
    $wire = Select-String -Path $log -Pattern 'wire (send|recv) frames=' |
            Select-Object -Last 2 | ForEach-Object { $_.Line }
}
$proj = @()
if (Test-Path -LiteralPath $log) {
    $proj = Select-String -Path $log -Pattern 'projlearn|pinned layer|projfind|projmem|projvote|projwalk' |
            Select-Object -First 12 | ForEach-Object { $_.Line }
}
$relayLog = Get-ChildItem -Path (Join-Path $repo 'proxy\work\logs') -Filter 'events-*.jsonl' -ErrorAction SilentlyContinue |
            Where-Object { $_.Length -gt 0 } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1

[pscustomobject]@{
    Pid        = $game.Id
    Evidence   = $evidence
    ProbeLog   = $log
    RelayLog   = if ($relayLog) { $relayLog.FullName } else { $null }
    Wire       = ($wire -join '; ')
    Projectiles = ($proj -join ' | ')
} | Format-List
