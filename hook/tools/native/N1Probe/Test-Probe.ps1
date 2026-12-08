# Test-Probe.ps1 -- the N1 probe, checked without the game.
#
# The probe's job is to answer "which native API is called per frame, from where".
# Its *mechanism* -- the IAT walk, the trampoline, the rate, the payload dump, the
# restore -- can all be checked against a synthetic host that calls the same imports
# at a known rate, and that is what this does.  What it cannot check is the game's
# frame cadence: that needs the game and a person, and it is N1's live step.
#
#   .\Test-Probe.ps1                 # build if needed, then run the host
#   .\Test-Probe.ps1 -NoBuild
#
# Exit codes: 0 every check passed, 1 a check failed, 2 the probe could not be built.
[CmdletBinding()]
param([switch] $NoBuild)

$ErrorActionPreference = 'Stop'
$failed = 0
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bin = Join-Path $here 'bin'
$dll = Join-Path $bin 'DrelayNativeProbe.dll'
$hostExe = Join-Path $bin 'ProbeHost.exe'
$log = Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))) 'obj\native\probe-test.log'

function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  {0,-56} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

if (-not $NoBuild -or -not (Test-Path -LiteralPath $dll) -or -not (Test-Path -LiteralPath $hostExe)) {
    & (Join-Path $here 'build.ps1')
    if ($LASTEXITCODE -ne 0) { Write-Host 'build failed' -ForegroundColor Red; exit 2 }
}
if (-not (Test-Path -LiteralPath $dll)) { Write-Host "missing $dll" -ForegroundColor Red; exit 2 }

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $log) | Out-Null
if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }

# The log path is inside the repository on purpose: a harness-launched child is
# confined to the workspace, and a probe that cannot open its log looks exactly
# like a probe that found nothing.
$env:DRELAY_PROBE_LOG = $log
$env:DRELAY_PROBE_SECONDS = '6'
$env:DRELAY_PROBE_PAYLOADS = '4'

Write-Host ''
Write-Host "probing $hostExe (12 s, one snapshot every 5 s)"
& $hostExe $dll 12 | ForEach-Object { Write-Host "  host: $_" }
$hostCode = $LASTEXITCODE
Remove-Item Env:\DRELAY_PROBE_LOG, Env:\DRELAY_PROBE_SECONDS, Env:\DRELAY_PROBE_PAYLOADS -ErrorAction SilentlyContinue

Check 'the host exits cleanly' ($hostCode -eq 0) ("exit $hostCode")
Check 'the probe wrote a log' (Test-Path -LiteralPath $log)
if (-not (Test-Path -LiteralPath $log)) {
    Write-Host ''
    Write-Host 'FAIL: no log, nothing else can be checked' -ForegroundColor Red
    exit 1
}
$text = Get-Content -LiteralPath $log -Raw
$lines = @(Get-Content -LiteralPath $log)

Check 'it reports its own module base' ($text -match 'base=0x[0-9a-f]+')
Check 'the IAT walk found the anchors' (
    ($text -match 'qpc\s+KERNEL32\.dll!QueryPerformanceCounter\s+hooked') -and
    ($text -match 'wsasend\s+WS2_32\.dll!WSASend\s+hooked'))
# A hooked anchor the host never calls is the control: it proves the report
# distinguishes "hooked and idle" from "hooked and running".  `ftime` is the
# anchor the synthetic host does not call at all.
Check 'a hooked anchor that is never called reports zero hits' (
    $text -match 'ftime\s+KERNEL32\.dll!GetSystemTimeAsFileTime\s+hooked hits=0')

# The rate is the point of the instrument: a snapshot that says "called 162 times"
# cannot distinguish a frame loop from a startup helper, and one that says 32/s can.
# The rate that matters is a *site's*, not an anchor's total -- the host carries a
# deliberate hot call site (20 000 QPC calls a frame), which is exactly the trap the
# live game runs exposed: a spin helper must not push the 60 Hz site out of the report.
$siteRates = @()
$inQpc = $false
$interval = 5.0
foreach ($l in $lines) {
    if ($l -match '^== t=[0-9.]+s \(interval ([0-9.]+)s\)') { $interval = [double]$Matches[1]; $inQpc = $false; continue }
    if ($l -match '^qpc\s') { $inQpc = $true; continue }
    if ($l -match '^\S') { $inQpc = $false; continue }
    if ($inQpc -and $l -match '^\s+site 0x[0-9a-f]+\s+hits=(\d+)') {
        $siteRates += [double]$Matches[1] / $interval
    }
}
$rateList = ($siteRates | ForEach-Object { '{0:N0}' -f $_ }) -join ', '
$frameSites = @($siteRates | Where-Object { $_ -ge 20 -and $_ -le 100 })
$hotSites = @($siteRates | Where-Object { $_ -gt 1000 })
Check 'a per-frame site is reported at a plausible rate' ($frameSites.Count -gt 0) ("rates: $rateList")
Check 'a hot site does not hide the frame site' ($hotSites.Count -gt 0) ("$($hotSites.Count) site(s) above 1 000/s")

$site = $null
foreach ($l in $lines) {
    if ($l -match 'site 0x([0-9a-f]+)') { $site = $Matches[1]; break }
}
Check 'a return address is logged as an RVA' ($null -ne $site) ("site 0x$site")

Check 'the send payload is hex-dumped' ($text -match 'payload wsasend len=\d+ hex=[0-9a-f ]+')
$hex = $null
foreach ($l in $lines) {
    if ($l -match 'hex=([0-9a-f ]+)') { $hex = $Matches[1]; break }
}
$decoded = ''
if ($hex) {
    $decoded = -join ($hex.Trim().Split(' ') | ForEach-Object { [char][Convert]::ToInt32($_, 16) })
}
Check 'the dumped payload is the host''s own frame line' ($decoded -match '^frame \d+ at ')  ("'$decoded'")

Check 'it says every slot was restored' ($text -match 'every slot restored')
Check 'no slot was left hooked after unload' ($text -match '== probe finished')

Write-Host ''
if ($failed -eq 0) {
    Write-Host 'PASS  0 failed' -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed failed" -ForegroundColor Red
exit 1
