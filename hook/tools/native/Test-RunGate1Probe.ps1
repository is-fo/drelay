# Test-RunGate1Probe.ps1 -- does the Gate 1 operator command work, without the game?
#
# Run-Gate1Probe.ps1 is the thing an operator types for Gate 1, so it is the thing
# that must not be wrong at 2 a.m.  Every step of it -- copy the harness, write its
# ini, launch, pick the right process, inject, wait exactly as long as the ini says,
# parse the log into a summary, close the process it started, and repeat for a series
# -- is exercised here against `Gate1Host.exe --inject-me`, which runs the same frame
# loop and loads nothing, so only the injector can put the harness in it.
#
# The harness's own mechanism is covered by Gate1Probe\Test-Gate1.ps1; this test is
# about the operator script.  Neither proves anything about the game.
#
#   .\Test-RunGate1Probe.ps1
#
# Exit codes: 0 every check passed, 1 a check failed, 2 a build or prerequisite is missing.
[CmdletBinding()]
param([switch] $NoBuild)

$ErrorActionPreference = 'Stop'
$failed = 0
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))

$probeDir = Join-Path $here 'Gate1Probe'
$dll = Join-Path $probeDir 'bin\DrelayGate1.dll'
$hostExe = Join-Path $probeDir 'bin\Gate1Host.exe'
$injector = Join-Path $root 'hook\obj\native\bin\NativeInject.exe'
$runScript = Join-Path $here 'Run-Gate1Probe.ps1'
$outRoot = Join-Path $root 'hook\obj\native\gate1-selftest'

function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  {0,-58} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

# ------------------------------------------------------------------------ build
if (-not $NoBuild -and ((-not (Test-Path -LiteralPath $dll)) -or (-not (Test-Path -LiteralPath $hostExe)))) {
    & (Join-Path $probeDir 'build.ps1')
    if ($LASTEXITCODE -ne 0) { Write-Host 'the harness did not build' -ForegroundColor Red; exit 2 }
}
if (-not (Test-Path -LiteralPath $dll)) { Write-Host "missing $dll" -ForegroundColor Red; exit 2 }
if (-not (Test-Path -LiteralPath $hostExe)) { Write-Host "missing $hostExe" -ForegroundColor Red; exit 2 }
if (-not (Test-Path -LiteralPath $injector)) {
    Write-Host "missing $injector -- build hook\tools\native\NativeInject first" -ForegroundColor Red
    exit 2
}

# The host's own RVAs.  They are image-relative, so the values printed by one run
# of --print-rvas are the values the injected harness needs in the next run.
$rvaOut = & $hostExe --print-rvas
$frameRva = $null; $collectRva = $null; $countRva = $null
foreach ($l in $rvaOut) {
    if ($l -match '^frame-rva=0x([0-9a-f]+)')   { $frameRva = '0x' + $Matches[1] }
    if ($l -match '^collect-rva=0x([0-9a-f]+)') { $collectRva = '0x' + $Matches[1] }
    if ($l -match '^count-rva=0x([0-9a-f]+)')   { $countRva = '0x' + $Matches[1] }
}
if (-not $frameRva -or -not $collectRva -or -not $countRva) { Write-Host 'the host did not print its RVAs' -ForegroundColor Red; exit 2 }

Get-Process Gate1Host -ErrorAction SilentlyContinue | Stop-Process -Force
if (Test-Path -LiteralPath $outRoot) { Remove-Item -LiteralPath $outRoot -Recurse -Force }

function Invoke-Runner {
    param([string] $Dir, [string[]] $Extra, [string] $InjectedArgs = '--inject-me 90')
    $runArgs = @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $runScript,
        '-FrameRva', $frameRva, '-FrameMode', 'function', '-CollectRva', $collectRva,
        '-Name', 'Gate1Host.exe', '-Launch', $hostExe, '-LaunchArgs', $InjectedArgs,
        '-Settle', '300', '-WaitForProcess', '20', '-NoElevateCheck', '-OutDir', $Dir
    ) + $Extra
    $out = & pwsh @runArgs 2>&1
    return [pscustomobject]@{ Code = $LASTEXITCODE; Text = ($out -join "`n") }
}

# ---------------------------------------------------------------------------
#  Phase 1 -- one forcing run, the shape the operator will use.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase one run (callinframe, 10 s, window 2 s, every 5th frame)'
$dir = Join-Path $outRoot 'one'
$r = Invoke-Runner -Dir $dir -Extra @(
    '-Seconds', '10', '-Window', '2', '-Every', '5',
    '-Predicate', 'callinframe', '-Variant', 'none'
)
Check 'the runner exits 0' ($r.Code -eq 0) ("exit $($r.Code)")
foreach ($f in @('DrelayGate1.dll', 'drelay-gate1.ini', 'gate1.log', 'transcript.txt', 'summary.txt')) {
    Check ("  {0} exists" -f $f) (Test-Path -LiteralPath (Join-Path $dir $f))
}

$log = Join-Path $dir 'gate1.log'
$summary = Join-Path $dir 'summary.txt'
$transcript = Join-Path $dir 'transcript.txt'
if (-not (Test-Path -LiteralPath $log)) {
    Write-Host ''
    Write-Host 'nothing else can be checked without the harness log' -ForegroundColor Red
    Write-Host $r.Text
    exit 1
}
$logText = Get-Content -LiteralPath $log -Raw
$summaryText = Get-Content -LiteralPath $summary -Raw
$transText = Get-Content -LiteralPath $transcript -Raw
$iniText = Get-Content -LiteralPath (Join-Path $dir 'drelay-gate1.ini') -Raw

Check 'it injected (the injector said PASS)'        ($transText -match 'result: PASS')
Check 'the injector got an unquoted DLL path'       ($transText -notmatch '"')
Check 'the ini carries the measured frame site'     ($iniText -match ('frameriva\s*=\s*' + [regex]::Escape($frameRva)))
Check 'the ini carries the mode and interval'       ($iniText -match 'predicate\s*=\s*callinframe' -and $iniText -match 'callinframe_every\s*=\s*5')
Check 'the harness says it hooked QPC'              ($logText -match 'qpc hooked=yes')
Check 'the harness ran in the injected process'     ($logText -match 'pid=\d+')
Check 'the ini decided when it stopped'             ($logText -match 'limit=10s')
Check 'the log names callinframe and its interval'  ($logText -match 'predicate=callinframe' -and $logText -match 'callinframe_every=5')
Check 'it stopped itself and restored the slots'    ($logText -match 'harness finished, every slot restored')

$calls = 0; $collections = 0; $inflight = 0
foreach ($m in [regex]::Matches($logText, 'calls=(\d+) callsWithCollectionInFlight=(\d+) collections=(\d+)')) {
    $calls += [int64]$m.Groups[1].Value
    $inflight += [int64]$m.Groups[2].Value
    $collections += [int64]$m.Groups[3].Value
}
Check 'the frame detour fired'                      ($calls -gt 0) ("$calls calls")
Check 'it forced collections on the frame thread'   ($collections -gt 0) ("$collections collections")
Check 'a call was seen with a collection in flight' ($inflight -gt 0) ("$inflight in flight")
Check 'no in-frame collect faulted'                 (($logText -match 'faults=0') -and ($logText -notmatch 'FAULT in-frame'))

Check 'the summary names collections and the target' ($summaryText -match 'collections\s*:\s*\d+' -and $summaryText -match 'target 650')
Check 'the summary verdict is PASS'                  ($summaryText -match 'RESULT\s*:\s*PASS')
Check 'the summary prints the gap invariantly'       ($summaryText -match 'gap max\s*:\s*\d+\.\d{3} ms')
Check 'the runner closed the process it launched'    (-not (Get-Process Gate1Host -ErrorAction SilentlyContinue))

# ---------------------------------------------------------------------------
#  Phase 1b -- observation by reading the collector's own count.  The host's
#  emitter thread bumps an exported 32-bit counter; the harness must report it as
#  `collections` from the load alone, and the ini must carry the RVA it read.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase collectioncount (10 s, window 2 s, host emits fake collections)'
$ccDir = Join-Path $outRoot 'collectioncount'
$rcc = Invoke-Runner -Dir $ccDir -InjectedArgs '--inject-me 90 --emit-collections' -Extra @(
    '-Seconds', '10', '-Window', '2', '-Predicate', 'collectioncount',
    '-CountRva', $countRva, '-Variant', 'none'
)
Check 'the collectioncount runner exits 0' ($rcc.Code -eq 0) ("exit $($rcc.Code)")
$ccIni = Join-Path $ccDir 'drelay-gate1.ini'
$ccLog = Join-Path $ccDir 'gate1.log'
$ccSummary = Join-Path $ccDir 'summary.txt'
Check 'the ini carries the count RVA' ((Test-Path -LiteralPath $ccIni) -and ((Get-Content -LiteralPath $ccIni -Raw) -match ('countrva\s*=\s*' + [regex]::Escape($countRva))))
Check 'the ini selects collectioncount' ((Test-Path -LiteralPath $ccIni) -and ((Get-Content -LiteralPath $ccIni -Raw) -match 'predicate\s*=\s*collectioncount'))
if (Test-Path -LiteralPath $ccLog) {
    $ccText = Get-Content -LiteralPath $ccLog -Raw
    $ccCollections = [int64]0
    foreach ($m in [regex]::Matches($ccText, 'calls=(\d+) callsWithCollectionInFlight=(\d+) collections=(\d+)')) {
        $ccCollections += [int64]$m.Groups[3].Value
    }
    Check 'the log reads the counter and never calls the GC' ($ccText -match 'predicate=collectioncount' -and $ccText -match 'no call into the GC' -and $ccText -match 'attempted=0')
    Check 'the counter delta is reported as collections' ($ccCollections -gt 0) ("$ccCollections collections")
    Check 'it counts through the load, with the frame detour live' ($ccText -match 'qpc hooked=yes' -and $ccText -match 'calls=[1-9]\d*' -and $ccText -match 'every slot restored')
}
Check 'the collectioncount summary is PASS' ((Test-Path -LiteralPath $ccSummary) -and ((Get-Content -LiteralPath $ccSummary -Raw) -match 'RESULT\s*:\s*PASS'))
Check 'the runner closed the collectioncount process' (-not (Get-Process Gate1Host -ErrorAction SilentlyContinue))

# ---------------------------------------------------------------------------
#  Phase 2 -- a series, so -Runs and the aggregate table are exercised.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase series (-Runs 2, 8 s each)'
$seriesDir = Join-Path $outRoot 'series'
$r2 = Invoke-Runner -Dir $seriesDir -Extra @(
    '-Seconds', '8', '-Window', '2', '-Every', '5',
    '-Predicate', 'callinframe', '-Variant', 'none', '-Runs', '2'
)
Check 'the series runner exits 0' ($r2.Code -eq 0) ("exit $($r2.Code)")
Check 'the series wrote run1 and run2' ((Test-Path -LiteralPath (Join-Path $seriesDir 'run1\summary.txt')) -and (Test-Path -LiteralPath (Join-Path $seriesDir 'run2\summary.txt')))
$torture = Join-Path $seriesDir 'torture.txt'
Check 'the series wrote torture.txt' (Test-Path -LiteralPath $torture)
if (Test-Path -LiteralPath $torture) {
    $tor = Get-Content -LiteralPath $torture -Raw
    Check 'the series table has two PASS rows' (@([regex]::Matches($tor, '(?m)^\d+\s+PASS')).Count -eq 2)
    Check 'the series verdict is PASS'          ($tor -match 'verdict: PASS')
    Check 'the series totals are non-zero'      ($tor -match 'collections=[1-9]\d*')
}
Check 'the series closed every process' (-not (Get-Process Gate1Host -ErrorAction SilentlyContinue))

# ---------------------------------------------------------------------------
#  Phase 3 -- attach to a game that is already open (-NoLaunch), the other half
#  of the operator's options.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase attach (-NoLaunch, 6 s)'
$attachDir = Join-Path $outRoot 'attach'
Get-Process Gate1Host -ErrorAction SilentlyContinue | Stop-Process -Force
# -NoNewWindow: a console app started from a console-less agent shell otherwise blocks
# Start-Process while the child tries to own a new console.  (An operator's own shell is
# not affected; the runner launches the game through Steam, which is tested above.)
Start-Process -FilePath $hostExe -ArgumentList '--inject-me 90' -NoNewWindow | Out-Null
Start-Sleep -Milliseconds 900
$r3 = Invoke-Runner -Dir $attachDir -Extra @(
    '-Seconds', '6', '-Window', '2', '-Every', '5',
    '-Predicate', 'callinframe', '-Variant', 'none', '-NoLaunch'
)
Check 'the attach runner exits 0' ($r3.Code -eq 0) ("exit $($r3.Code)")
$attachSummary = Join-Path $attachDir 'summary.txt'
Check 'the attach run produced a PASS summary' ((Test-Path -LiteralPath $attachSummary) -and ((Get-Content -LiteralPath $attachSummary -Raw) -match 'RESULT\s*:\s*PASS'))
Check 'the runner closed the process it attached to' (-not (Get-Process Gate1Host -ErrorAction SilentlyContinue))

# ---------------------------------------------------------------------------
#  Phase 4 -- the refusals that are easy to get wrong.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase refusals'
$bad = & pwsh -NoProfile -ExecutionPolicy Bypass -File $runScript -Runs 2 -KeepGame -FrameRva $frameRva -NoElevateCheck -OutDir (Join-Path $outRoot 'refused') 2>&1
$badCode = $LASTEXITCODE
Check 'series + -KeepGame is refused' ($badCode -eq 2 -and (($bad -join "`n") -match 'refused: -KeepGame'))

# The frame site is a live measurement on 5.8.4, so a run without one must stop rather
# than hook a stale address from an earlier build.
$noframe = & pwsh -NoProfile -ExecutionPolicy Bypass -File $runScript -NoElevateCheck -OutDir (Join-Path $outRoot 'refused2') 2>&1
$noframeCode = $LASTEXITCODE
Check 'a run without -FrameRva is refused' ($noframeCode -eq 2 -and (($noframe -join "`n") -match 'no frame site was given'))

Write-Host ''
if ($failed -eq 0) {
    Write-Host ("PASS  0 failed; the run directories are {0}" -f $outRoot) -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed failed" -ForegroundColor Red
Write-Host $r.Text
exit 1
