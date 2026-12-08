# Test-RunN1Probe.ps1 -- does the operator run script work, without the game?
#
# Run-N1Probe.ps1 is the thing an operator types, so it is the thing that must not be
# wrong at 2 a.m.  Every step of it -- copy the probe, write its ini, launch, pick the
# right process, inject, wait exactly as long as the ini says, report, clean up -- can
# be exercised against the synthetic host in `--inject-me` mode, which runs the same
# frame loop and loads nothing.
#
# `-KeepGame` is NOT passed, so the run also proves the script closes what it started.
#
#   .\Test-RunN1Probe.ps1
#
# Exit codes: 0 every check passed, 1 a check failed, 2 the build is missing.
[CmdletBinding()]
param([switch] $NoBuild)

$ErrorActionPreference = 'Stop'
$failed = 0
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))

$probeDir = Join-Path $root 'hook\tools\native\N1Probe'
$hostExe = Join-Path $probeDir 'bin\ProbeHost.exe'
$probeDll = Join-Path $probeDir 'bin\DrelayNativeProbe.dll'
$injector = Join-Path $root 'hook\obj\native\bin\NativeInject.exe'
$runScript = Join-Path $here 'Run-N1Probe.ps1'
$runDir = Join-Path $root 'hook\obj\native\n1-selftest'
$seconds = 8

function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  {0,-58} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

# ------------------------------------------------------------------------ build
if (-not $NoBuild -and ((-not (Test-Path -LiteralPath $hostExe)) -or (-not (Test-Path -LiteralPath $probeDll)))) {
    & (Join-Path $probeDir 'build.ps1')
    if ($LASTEXITCODE -ne 0) { Write-Host 'the probe did not build' -ForegroundColor Red; exit 2 }
}
if (-not (Test-Path -LiteralPath $hostExe)) { Write-Host "missing $hostExe" -ForegroundColor Red; exit 2 }
if (-not (Test-Path -LiteralPath $injector)) {
    Write-Host "missing $injector -- build hook\tools\native\NativeInject first" -ForegroundColor Red
    exit 2
}

# ------------------------------------------------------------------- the run
Get-Process ProbeHost -ErrorAction SilentlyContinue | Stop-Process -Force
if (Test-Path -LiteralPath $runDir) { Remove-Item -LiteralPath $runDir -Recurse -Force }

# The operator's shell is pwsh on this machine, and the two shells disagree about
# how a pre-quoted argument reaches a native command (7.6 keeps the quotes, 5.1
# strips them).  The first version of this test used Windows PowerShell, so it
# could not see the quoting bug that made two live attempts on 2026-11-10 fail.
$shell = if (Get-Command pwsh -ErrorAction SilentlyContinue) { 'pwsh' } else { 'powershell' }

Write-Host ''
Write-Host "running Run-N1Probe.ps1 under $shell against $hostExe ($seconds s)"
$out = & $shell -NoProfile -ExecutionPolicy Bypass -File $runScript `
    -Name ProbeHost.exe -Launch $hostExe -LaunchArgs "--inject-me 40" `
    -Seconds $seconds -Settle 300 -WaitForProcess 20 -NoElevateCheck -OutDir $runDir 2>&1
$code = $LASTEXITCODE
$text = ($out -join "`n")

Write-Host ''
Check 'the run script exits 0' ($code -eq 0) ("exit $code")
Check 'it made a run directory' (Test-Path -LiteralPath $runDir)
$log = Join-Path $runDir 'probe.log'
$reportTxt = Join-Path $runDir 'report.txt'
$reportJson = Join-Path $runDir 'report.json'
$transcript = Join-Path $runDir 'transcript.txt'
$ini = Join-Path $runDir 'drelay-probe.ini'
foreach ($f in @($log, $reportTxt, $reportJson, $transcript, $ini)) {
    Check ("  " + (Split-Path -Leaf $f) + ' exists') (Test-Path -LiteralPath $f)
}
if (-not (Test-Path -LiteralPath $log)) {
    Write-Host ''
    Write-Host 'nothing else can be checked without the probe log' -ForegroundColor Red
    Write-Host $text
    exit 1
}

$logText = Get-Content -LiteralPath $log -Raw
$report = Get-Content -LiteralPath $reportTxt -Raw
$trans = Get-Content -LiteralPath $transcript -Raw

Check 'it injected (the injector said PASS)'     ($trans -match 'result: PASS')
Check 'the injector got an unquoted DLL path'     ($trans -notmatch '"')
Check 'the probe wrote its own log'             ($logText -match 'drelay native probe')
Check 'the probe ran in the injected process'   ($logText -match 'pid=\d+')
Check 'the ini decided when it stopped'         ($logText -match "limit $seconds s")
Check 'it stopped itself rather than being cut' ($logText -match 'probe finished')
Check 'it restored every slot'                  ($logText -match 'every slot restored')
Check 'the report parsed the log'               ($report -match 'snapshots\s+\d+ over')
Check 'the report saw the send payloads'        ($report -match 'PAYLOADS\s+[1-9]')
Check 'the report saw WSASend'                  ($report -notmatch 'wsasend\s+WS2_32\.dll!WSASend\s+0\.0')

$frames = 0
if ($logText -match 'qpc\s+.*rate=([0-9.]+)/s') { $frames = [double]$Matches[1] }
Check 'the QPC rate is non-zero' ($frames -gt 0) ("$frames/s")

$json = Get-Content -LiteralPath $reportJson -Raw | ConvertFrom-Json
Check 'the report json names the frame verdict' ($null -ne $json.PSObject.Properties['frame_hz'] -or $null -ne $json.windows) `
    ("windows=$($json.windows)")

Check 'the script closed the process it launched' (-not (Get-Process ProbeHost -ErrorAction SilentlyContinue))

Write-Host ''
if ($failed -eq 0) {
    Write-Host ("PASS  0 failed; the run directory is {0}" -f $runDir) -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed failed" -ForegroundColor Red
Write-Host $text
exit 1
