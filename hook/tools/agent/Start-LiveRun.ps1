# Start-LiveRun.ps1 -- one command for an operator-run live capture.
#
# Why: the agent can launch the client, reach a world and inject the probe alone,
# but a *projectile* capture needs a human to walk into a dungeon and let enemies
# shoot at them.  This script does everything around that: it writes a self-
# describing ini, launches through Enter-World.ps1, waits until MoveAngle has
# been discovered, and then prints what to do and where the evidence is.
#
#   .\Start-LiveRun.ps1                       # capture "live", waits for Enter
#   .\Start-LiveRun.ps1 -Tag ambush -Seconds 1800
#   .\Start-LiveRun.ps1 -NoWait               # do not block on Read-Host
#
# The probe keeps running until the client exits or `seconds` elapses; there is
# no unload, so the evidence is complete when the game is closed.  The relay's
# own structured log is the ground truth for the same window: `proxy\work\logs\
# events-*.jsonl`.  Nothing here polls the relay; it prints the path.
[CmdletBinding()]
param(
    [string] $Tag = 'live',
    [int] $Seconds = 3600,
    [string] $SteerKey = 'd',
    [switch] $NoWait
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
frameriva=0x2c60e5
window=1
seconds=$Seconds
capture=1
dumpwire=1
dumpwirelimit=200
discover=1
discoverdelayms=2000
live=1
hook=1
hookrva=0x45b350
steerkey=$SteerKey
focusguard=1
spawnlog=1
"@
Set-Content -LiteralPath (Join-Path $probe 'bin\drelay-state.ini') -Value $ini -Encoding ascii

Write-Host "launching, reaching a world, injecting the probe..."
$game = & (Join-Path $here 'Enter-World.ps1') -DllPath $dll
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
Write-Host "  2. let enemies shoot you -- take real projectile hits, do not just"
Write-Host "     kite out of range; a few deaths are fine and useful"
Write-Host "  3. if the map allows it, stand still in the open for 20-30 s and let"
Write-Host "     a shooter fire at you, so the capture has a clean spawn-and-hit"
Write-Host "  4. finish by returning to the Nexus or closing the client"
Write-Host ""
Write-Host "Nothing needs typing into the game; do not run other steering scripts"
Write-Host "during the capture.  When you are done, press Enter here so the run is"
Write-Host "closed out with a summary."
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
$relayLog = Get-ChildItem -Path (Join-Path $repo 'proxy\work\logs') -Filter 'events-*.jsonl' -ErrorAction SilentlyContinue |
            Where-Object { $_.Length -gt 0 } |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1

[pscustomobject]@{
    Pid        = $game.Id
    Evidence   = $evidence
    ProbeLog   = $log
    RelayLog   = if ($relayLog) { $relayLog.FullName } else { $null }
    Wire       = ($wire -join '; ')
} | Format-List
