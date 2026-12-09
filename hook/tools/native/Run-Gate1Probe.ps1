# Run-Gate1Probe.ps1 -- one operator command for a Spike N1 / Gate 1 torture run.
#
# WHAT IT DOES, IN ORDER
# ----------------------
#   1. makes a run directory under hook\obj\native\gate1-<timestamp>\ (one subdirectory
#      per run when -Runs is above 1);
#   2. copies `DrelayGate1.dll` there and writes `drelay-gate1.ini` beside it, so the
#      game -- which Steam starts, and which therefore inherits none of this shell's
#      environment -- reads exactly this run's configuration;
#   3. launches the game through Steam (or waits for it, with -NoLaunch / -Pid), waits
#      past the launcher stage, and injects the harness from an elevated injector;
#   4. records for -Seconds, waits for the harness to write its own end marker, and
#      closes the game it started unless -KeepGame;
#   5. parses the log into `summary.txt` (calls, counted collections, calls with a
#      collection in flight, faults, max gap) and prints a per-run verdict;
#   6. with -Runs N, repeats the whole thing N times and writes one `torture.txt`.
#
# THE DEFAULTS ARE THE 5.9.0 RE-DERIVATION (2026-12-08)
# ------------------------------------------------------
#   predicate  = collectioncount  read the collector's own gen0 count from memory.
#                                  Route B (calling RhpCollect in-frame) hung the game on
#                                  every attempt (F12/F13); the getter is a load, so the
#                                  counter is observed without entering the GC.
#   countptrrva = 0x5ce7080       SERVER GC: the static slot holding g_heaps.  The client is
#   countderefs = 1               built with System.GC.Server=true, so the workstation
#   countoffset = 0x628           `dynamic_data_table` (a flat cell at 0x5ce2fc8) is never
#                                  written and reads 0 -- that was F15's "no collections".
#                                  The real gen0 count is g_heaps[0] + gen*0xA8 + 0x628
#                                  (GATE1 F16).  Passing -CountRva explicitly selects the
#                                  old flat read, which only the offline host uses.
#   collectrva = 0x18383a0        RhpCollect for 5.9.0 (only used by callinframe).
#   callbackrva = 0x184a6e0       the six-instruction QPC P/Invoke wrapper in 5.9.0 (nmap.py qpc-wrapper)
#   frameriva  = 0x0              NOT pinned: the frame site is a live measurement, and the
#                                 5.9.0 image moved it.  Run Run-N1Probe.ps1 first and pass
#                                  the measured return address it reports; this script refuses
#                                  to hook a guess.
#
#   The 650 is Gate 1's *collection count*, not an interval.  It is also self-limiting:
#   every forced collection pauses the frame thread (~35 ms measured, F9), so the frame
#   count in a run is lower than the idle tick, and the collection count obeys
#       N = T * f / (E + f * C)     f = 57.4 frames/s (measured on 5.8.4),
#                                   C = 0.035 s per collection
#   With T = 120 s that is ~838 collections at -Every 6, but only ~557 at -Every 10 --
#   the earlier "10" ignored the feedback and would have reported BELOW 650.  Hence the
#   default of 6, and the estimate printed at start uses the same formula.
#
# USAGE
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured>            # one observation run, 120 s, via Steam
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured> -Seconds 180        # the calibration length (F14)
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured> -Runs 8    # the torture series (8 x 120 s)
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured> -Variant alloc      # the two plan variants:
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured> -Variant callback   #   alloc, then callback
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured> -Predicate suspend  # the blind second channel
#   .\Run-Gate1Probe.ps1 -FrameRva 0x<measured> -Predicate callinframe  # forcing; dead (F13), history
#   .\Run-Gate1Probe.ps1 -NoLaunch            # game already open, just attach
#   .\Run-Gate1Probe.ps1 -KeepGame            # leave the game open afterwards
#   .\Run-Gate1Probe.ps1 -NoElevate           # this shell is already elevated
#
#   -FrameRva is required because the frame site is a live measurement: run
#   `.\hook\tools\native\Run-N1Probe.ps1 -Seconds 120` first and use the 56 Hz site its
#   report calls FRAME.
#
#   -StartAfter skips that many matching frames before the first forced collection.  It
#   exists because the first two live runs (2026-11-10) collected on frame 6, seconds
#   into startup, and the collection never returned (GATE1 §F12).  Forcing after the
#   game is in its menu gives it a chance to be a collection and not a startup deadlock.
#
# EXIT CODES: 0 every run met its verdict; 1 at least one run did not; 2 a
# prerequisite is missing (harness, injector, or elevation and -NoElevate was given).
[CmdletBinding()]
param(
    [int] $Seconds = 120,
    [int] $Window = 5,
    [ValidateRange(1, 1000000)]
    [int] $Every = 6,
    [int] $StartAfter = 0,
    [ValidateSet('callinframe', 'collectioncount', 'suspend', 'call', 'none')]
    [string] $Predicate = 'collectioncount',
    [ValidateSet('none', 'alloc', 'callback')]
    [string] $Variant = 'none',
    [string] $CollectRva = '0x18383a0',
    [string] $CallbackRva = '0x184a6e0',
    [string] $CountRva = '0x0',
    [string] $CountPtrRva = '0x5ce7080',
    [string] $CountOffset = '0x628',
    [int] $CountDerefs = 1,
    [string] $FrameRva = '0x0',
    [string] $FrameRva2 = '0x0',
    [ValidateSet('exact', 'function')]
    [string] $FrameMode = 'exact',
    [string] $FrameFnSize = '0x40',
    [int] $Runs = 1,
    [string] $Name = 'DarzasDominionGame.exe',
    [Alias('Pid')]
    [int] $TargetPid = 0,
    [string] $Launch = 'steam://rungameid/1895130',
    [string] $LaunchArgs = '',
    [switch] $NoLaunch,
    [int] $Settle = 2000,
    [int] $WaitForProcess = 90,
    [string] $OutDir = '',
    [string] $GamePath,
    [switch] $KeepGame,
    [switch] $NoElevate,
    [switch] $Elevated,
    [switch] $NoElevateCheck,
    # ps  = LoadLibraryW from THIS shell (works under DSH; the game is medium integrity
    #       when launched directly).  exe = NativeInject.exe (needs an elevated shell,
    #       and a spawned helper EXE is denied OpenProcess under DSH).
    [ValidateSet('ps', 'exe')]
    [string] $Injector = 'ps'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)))
. (Join-Path (Split-Path -Parent $PSScriptRoot) 'Find-GamePath.ps1')
try {
    $game = Resolve-DarzaGamePath -GamePath $GamePath
} catch {
    Write-Host $_.Exception.Message -ForegroundColor Red
    exit 2
}
$GamePath = $game.Path
$gateSrc = Join-Path $root 'hook\tools\native\Gate1Probe\bin\DrelayGate1.dll'
$injectorExe = Join-Path $root 'hook\obj\native\bin\NativeInject.exe'
# The log writes "25.072 ms"; a Swedish shell would print that back as "25,072" and
# a reader (or a later parser) would have to guess.  Numbers in evidence are invariant.
$inv = [Globalization.CultureInfo]::InvariantCulture

function Fail([string] $Message, [int] $Code = 2) {
    Write-Host "refused: $Message" -ForegroundColor Red
    exit $Code
}

function Test-Elevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# ------------------------------------------------------------------ prerequisites
if (-not (Test-Path -LiteralPath $gateSrc)) { Fail "the Gate 1 harness is not built: $gateSrc  (run hook\tools\native\Gate1Probe\build.ps1)" }
if ($Injector -eq 'exe' -and -not (Test-Path -LiteralPath $injectorExe)) { Fail "the injector is not built: $injectorExe  (run hook\tools\native\NativeInject\build.ps1, or pass -Injector ps)" }
$frameValue = [uint64]0
try { $frameValue = [Convert]::ToUInt64(($FrameRva -replace '^0x', ''), 16) } catch { Fail "-FrameRva is not a hexadecimal RVA: $FrameRva" }
if ($frameValue -eq 0) {
    Fail "no frame site was given (-FrameRva 0x0). The 5.9.0 image moved the frame site, so it has to be measured, not assumed: run ``.\hook\tools\native\Run-N1Probe.ps1 -Seconds 120`` and pass the measured return address from the FRAME section of its report.txt."
}
if ($Predicate -eq 'collectioncount') {
    $countValue = [uint64]0
    try {
        $countValue = [Convert]::ToUInt64(($CountRva -replace '^0x', ''), 16)
        $countPtrValue = [Convert]::ToUInt64(($CountPtrRva -replace '^0x', ''), 16)
    } catch { Fail "-CountRva/-CountPtrRva is not a hexadecimal RVA: $CountRva / $CountPtrRva" }
    # A caller that names a flat -CountRva is asking for the direct read; the
    # server-GC pointer path is the default only when no flat RVA was given.
    if ($countValue -ne 0) { $CountPtrRva = '0x0' }
    if ($countValue -eq 0 -and $countPtrValue -eq 0) {
        Fail ("predicate=collectioncount needs the collector's gen0 counter: either a flat " +
              "-CountRva, or the server-GC path -CountPtrRva (5.9.0: 0x5ce7080) with " +
              "-CountOffset (0x628) and -CountDerefs (1).  See docs/hook/aot/NATIVE-OPERATOR-RUNS.md.")
    }
}
if ($Runs -lt 1) { Fail "-Runs must be at least 1" }
if ($Runs -gt 1 -and ($NoLaunch -or $TargetPid)) { Fail "-Runs above 1 launches the game itself each time; it cannot reuse an attached process" }
if ($Runs -gt 1 -and $KeepGame) { Fail "-KeepGame leaves one game running; it cannot be combined with -Runs above 1" }

$isElevated = (Test-Elevated) -or [bool]$NoElevateCheck -or ($Injector -eq 'ps')
if (-not $isElevated) {
    if ($NoElevate) {
        Fail "this shell is not elevated and -NoElevate was given. The game runs elevated on this machine, so injection needs an elevated shell."
    }
    if ($Elevated) {
        Fail "the elevated relaunch came back unelevated -- refusing to run a half-configured injection."
    }
    Write-Host "not elevated -- relaunching this script elevated (a UAC prompt is expected)" -ForegroundColor Yellow
    $argList = @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $PSCommandPath + '"'),
        '-Seconds', $Seconds, '-Window', $Window, '-Every', $Every, '-StartAfter', $StartAfter,
        '-Predicate', $Predicate, '-Variant', $Variant,
        '-CollectRva', $CollectRva, '-CallbackRva', $CallbackRva,
        '-CountRva', $CountRva, '-CountPtrRva', $CountPtrRva,
        '-CountOffset', $CountOffset, '-CountDerefs', $CountDerefs,
        '-FrameRva', $FrameRva, '-FrameRva2', $FrameRva2,
        '-FrameMode', $FrameMode, '-FrameFnSize', $FrameFnSize,
        '-Runs', $Runs, '-Name', $Name, '-Settle', $Settle,
        '-WaitForProcess', $WaitForProcess, '-GamePath', ('"' + $GamePath + '"'), '-Elevated',
        '-Injector', $Injector
    )
    if ($TargetPid) { $argList += @('-Pid', $TargetPid) }
    if ($NoLaunch) { $argList += '-NoLaunch' }
    else {
        $argList += @('-Launch', ('"' + $Launch + '"'))
        if ($LaunchArgs) { $argList += @('-LaunchArgs', ('"' + $LaunchArgs + '"')) }
    }
    if ($OutDir)   { $argList += @('-OutDir', ('"' + $OutDir + '"')) }
    if ($KeepGame) { $argList += '-KeepGame' }
    $child = Start-Process -FilePath 'pwsh' -ArgumentList $argList -Verb RunAs -Wait -PassThru
    exit $child.ExitCode
}

# --------------------------------------------------------------------- one run
# Returns a result object; never throws for a run that merely failed -- the evidence
# (a frozen process, a missing end marker) is the point of the exercise.
function Invoke-Gate1Run {
    param([int] $Index, [string] $RunDir)

    New-Item -ItemType Directory -Force -Path $RunDir | Out-Null
    $dll = Join-Path $RunDir 'DrelayGate1.dll'
    $log = Join-Path $RunDir 'gate1.log'
    $ini = Join-Path $RunDir 'drelay-gate1.ini'
    $transcript = Join-Path $RunDir 'transcript.txt'

    Copy-Item -LiteralPath $gateSrc -Destination $dll -Force
    @(
        '# written by Run-Gate1Probe.ps1 for this run; the game is started by Steam and',
        '# cannot inherit this shell''s environment, so the ini is the only channel that does.',
        "log                = $log",
        "seconds            = $Seconds",
        "window             = $Window",
        "frameriva          = $FrameRva",
        "frameriva2         = $FrameRva2",
        "framemode          = $FrameMode",
        "framefnsize        = $FrameFnSize",
        "predicate          = $Predicate",
        "collectrva         = $CollectRva",
        "countrva           = $CountRva",
        "countptrrva        = $CountPtrRva",
        "countoffset        = $CountOffset",
        "countderefs        = $CountDerefs",
        "callinframe_every  = $Every",
        "callinframe_start  = $StartAfter",
        "variant            = $Variant",
        "callbackrva        = $CallbackRva"
    ) | Set-Content -LiteralPath $ini -Encoding ASCII

    Write-Host ''
    Write-Host ("run {0} of {1}" -f $Index, $Runs) -ForegroundColor Cyan
    Write-Host "  directory : $RunDir"
    Write-Host "  recipe    : predicate=$Predicate variant=$Variant frame=$FrameRva every=$Every startAfter=$StartAfter collect=$CollectRva count=$CountRva"
    Write-Host "  duration  : $Seconds s, window $Window s"

    # ---------------------------------------------------------------- target
    $target = $null
    if ($TargetPid) {
        $target = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
        if (-not $target) { return [pscustomobject]@{ Index = $Index; Dir = $RunDir; Ok = $false; Kind = 'no-target'; Detail = "no process with pid $TargetPid" } }
    }
    else {
        if (-not $NoLaunch) {
            # -NoNewWindow for an exe: a console app started from a console-less shell
            # (an agent session, a scheduled task) otherwise blocks Start-Process while
            # the child tries to own a new console.  A Steam URI is handed to the shell
            # instead, where the parameter does not apply.
            $isUri = $Launch -match '^[a-z]+://'
            if ($LaunchArgs) {
                Write-Host "  launching : $Launch $LaunchArgs"
                if ($isUri) { Start-Process -FilePath $Launch -ArgumentList $LaunchArgs | Out-Null }
                else { Start-Process -FilePath $Launch -ArgumentList $LaunchArgs -NoNewWindow | Out-Null }
            } else {
                Write-Host "  launching : $Launch"
                if ($isUri) { Start-Process $Launch | Out-Null }
                else { Start-Process -FilePath $Launch -NoNewWindow | Out-Null }
            }
        } else {
            Write-Host "  waiting   : $Name (already running)"
        }
        $since = $null
        if (-not $NoLaunch) { $since = (Get-Date).AddSeconds(-1) }
        $deadline = (Get-Date).AddSeconds($WaitForProcess)
        $processName = [IO.Path]::GetFileNameWithoutExtension($Name)
        while ((Get-Date) -lt $deadline) {
            $candidates = @(Get-Process -Name $processName -ErrorAction SilentlyContinue)
            if ($since) { $candidates = @($candidates | Where-Object { $_.StartTime -ge $since }) }
            if ($candidates.Count) {
                $candidates = @($candidates | Sort-Object StartTime -Descending)
                foreach ($c in $candidates) {
                    $ageMs = ((Get-Date) - $c.StartTime).TotalMilliseconds
                    if ($ageMs -ge $Settle) { $target = $c; break }
                }
                if ($target) { break }
            }
            Start-Sleep -Milliseconds 250
        }
        if (-not $target) {
            return [pscustomobject]@{ Index = $Index; Dir = $RunDir; Ok = $false; Kind = 'no-target'; Detail = "no '$Name' process older than $Settle ms appeared within $WaitForProcess s" }
        }
        Write-Host ("  target    : pid {0}, alive {1} ms" -f $target.Id, [int](((Get-Date) - $target.StartTime).TotalMilliseconds))
    }

    # ------------------------------------------------------------- injection
    # One contract for both injectors: a `result: PASS` line in the transcript, and a
    # failure that names the Win32 error instead of "injection failed".
    if ($Injector -eq 'ps') {
        Import-Module (Join-Path $root 'hook\tools\agent\Drelay.Inject.psm1') -Force
        $injectResult = Invoke-DllInjection -TargetPid $target.Id -DllPath $dll
        $injectOut = @($injectResult.Lines)
        $injectOut | Tee-Object -FilePath $transcript -Append | ForEach-Object { Write-Host "  $_" }
        $injectCode = if ($injectResult.Ok) { 0 } else { 1 }
    } else {
        # Bare path, no embedded quotes: PowerShell 7.3+ passes quote characters through
        # to a native command line literally (the 2026-11-10 defect in Run-N1Probe).
        $injectArgs = @('--pid', $target.Id, '--dll', $dll, '--keep')
        $injectOut = & $injectorExe @injectArgs 2>&1
        $injectCode = $LASTEXITCODE
        $injectOut | Tee-Object -FilePath $transcript -Append | ForEach-Object { Write-Host "  $_" }
    }
    if ($injectCode -ne 0 -or ($injectOut -join "`n") -notmatch 'result: PASS') {
        $alive = [bool](Get-Process -Id $target.Id -ErrorAction SilentlyContinue)
        if ($alive -and -not $KeepGame) { try { Stop-Process -Id $target.Id -Force } catch { } }
        return [pscustomobject]@{ Index = $Index; Dir = $RunDir; Ok = $false; Kind = 'inject-failed'; Detail = "injection exit $injectCode; see $transcript" }
    }

    # ------------------------------------------------------------- recording
    # The harness's own `seconds` ends the window and writes its end marker.  Wait
    # for the marker, not for a fixed sleep, so a longer -Seconds is not truncated
    # and a short one does not idle.
    Write-Host "  recording : up to $($Seconds + 45) s"
    $giveUp = (Get-Date).AddSeconds($Seconds + 45)
    $finished = $false
    $died = $false
    while ((Get-Date) -lt $giveUp) {
        Start-Sleep -Milliseconds 500
        if (-not (Get-Process -Id $target.Id -ErrorAction SilentlyContinue)) { $died = $true; break }
        if (Test-Path -LiteralPath $log) {
            $tail = Get-Content -LiteralPath $log -Tail 4 -ErrorAction SilentlyContinue
            if ($tail -and (($tail -join "`n") -match 'harness finished')) { $finished = $true; break }
        }
    }
    $frozen = (-not $finished) -and (-not $died)

    if (-not $KeepGame) {
        Write-Host "  closing   : pid $($target.Id)"
        $proc = Get-Process -Id $target.Id -ErrorAction SilentlyContinue
        if ($proc) {
            try { $proc.CloseMainWindow() | Out-Null } catch { }
            Start-Sleep -Seconds 3
            $still = Get-Process -Id $target.Id -ErrorAction SilentlyContinue
            if ($still) { try { $still | Stop-Process -Force } catch { } }
        }
    }

    # --------------------------------------------------------------- summary
    $text = ''
    if (Test-Path -LiteralPath $log) { $text = Get-Content -LiteralPath $log -Raw }

    $calls = [int64]0; $inflight = [int64]0; $collections = [int64]0; $windows = 0
    foreach ($m in [regex]::Matches($text, 'calls=(\d+) callsWithCollectionInFlight=(\d+) collections=(\d+)')) {
        $windows++
        $calls += [int64]$m.Groups[1].Value
        $inflight += [int64]$m.Groups[2].Value
        $collections += [int64]$m.Groups[3].Value
    }
    $inframeCalls = [int64]0; $attempted = [int64]0; $faults = [int64]0; $skipped = [int64]0
    $infMatches = [regex]::Matches($text, 'inframe calls=(\d+) every=(\d+) attempted=(\d+) faults=(\d+) skipped=(\d+)')
    if ($infMatches.Count) {
        $last = $infMatches[$infMatches.Count - 1]
        $inframeCalls = [int64]$last.Groups[1].Value
        $attempted = [int64]$last.Groups[3].Value
        $faults = [int64]$last.Groups[4].Value
        $skipped = [int64]$last.Groups[5].Value
    }
    $gapMs = 0.0
    foreach ($m in [regex]::Matches($text, 'gap max=\d+ ticks \(([0-9.]+) ms\)')) {
        $v = [double]::Parse($m.Groups[1].Value, $inv)
        if ($v -gt $gapMs) { $gapMs = $v }
    }
    $qpcHooked = $text -match 'qpc hooked=yes'
    $predUnavailable = $text -match 'predicate=suspend unavailable'
    $countUnavailable = $text -match 'predicate=collectioncount unavailable'
    $faultLine = $text -match 'FAULT in-frame collect call at 0x([0-9a-f]+) code=0x([0-9a-f]+)'
# The harness dumps the parked frame thread's stack when a collect is outstanding >2 s.
$stallDump = $text -match 'stall: forced collect outstanding'
$stallStack = @([regex]::Matches($text, '(?m)^\s+#\d+\s+rva=0x[0-9a-f]+') | ForEach-Object { $_.Value.Trim() })
    $faultAddr = ''; $faultCode = ''
    if ($faultLine) { $faultAddr = $Matches[1]; $faultCode = $Matches[2] }
    $restored = $text -match 'every slot restored'
    $targetCount = 650

    $problems = @()
    if (-not $text)                  { $problems += 'no log was written' }
    elseif (-not $qpcHooked)         { $problems += 'QPC was not hooked (not imported, or the run never loaded)' }
    if ($text -and -not $restored)   { $problems += 'the harness never wrote "every slot restored"' }
    if ($died)                       { $problems += 'the game died during the window' }
    if ($frozen)                     { $problems += 'the harness stopped writing before finishing (a frozen frame thread is the F8 signature)' }
if ($stallDump)                  { $problems += ("the frame thread was parked inside a forced collect; {0} stack frame(s) are in gate1.log (RVAs)" -f $stallStack.Count) }
    if ($faults -gt 0)               { $problems += ("$faults in-frame collect fault(s) at 0x{0} code=0x{1}" -f $faultAddr, $faultCode) }
    if ($collections -le 0)          { $problems += 'no collection was counted' }
    if ($calls -le 0)                { $problems += 'the frame detour never fired' }
    if ($Predicate -eq 'suspend' -and $predUnavailable) { $problems += 'SuspendThread is not imported, so the predicate fell back to none' }
    if ($Predicate -eq 'collectioncount' -and $countUnavailable) { $problems += "the collector's count at countrva $CountRva could not be read (wrong RVA for this build?)" }

    $ok = ($problems.Count -eq 0)
    $met = ($collections -ge $targetCount)

    $summary = @(
        ("run          : {0} of {1}" -f $Index, $Runs),
        ("directory    : {0}" -f $RunDir),
        ("recipe       : predicate={0} variant={1} frame={2} framemode={3} every={4} startAfter={5} collect={6} count={7}" -f $Predicate, $Variant, $FrameRva, $FrameMode, $Every, $StartAfter, $CollectRva, $CountRva),
        ("image        : {0}" -f $script:imageLine),
        ("duration     : {0} s, window {1} s, {2} snapshot(s)" -f $Seconds, $Window, $windows),
        ("qpc hooked   : {0}" -f $(if ($qpcHooked) { 'yes' } else { 'NO' })),
        ("calls        : {0}  (in-frame frames seen {1})" -f $calls, $inframeCalls),
        ("collections  : {0}  (target {1}: {2})" -f $collections, $targetCount, $(if ($met) { 'met' } else { 'BELOW' })),
        ("in flight    : {0} calls with a collection in flight" -f $inflight),
        ("collect calls: attempted {0}, faults {1}, skipped {2}" -f $attempted, $faults, $skipped),
        ("gap max      : {0} ms" -f $gapMs.ToString('0.000', $inv)),
        ("restored     : {0}" -f $(if ($restored) { 'every slot' } else { 'NO' })),
        ("process      : {0}" -f $(if ($died) { 'died during the window' } elseif ($frozen) { 'still alive but the harness stalled' } elseif ($KeepGame) { 'left running' } else { 'closed' })),
        ("RESULT       : {0}" -f $(if ($ok) { 'PASS' } else { 'FAIL' }))
    )
    if (-not $ok) { foreach ($p in $problems) { $summary += ("               - " + $p) } }
if ($stallDump) { $summary += 'stall stack (game RVAs, from gate1.log):'; $summary += $stallStack }
    $summary | Set-Content -LiteralPath (Join-Path $RunDir 'summary.txt') -Encoding UTF8

    Write-Host ''
    foreach ($line in $summary) { Write-Host "  $line" }
    if ($ok) { Write-Host ("  run {0}: PASS" -f $Index) -ForegroundColor Green }
    else     { Write-Host ("  run {0}: FAIL" -f $Index) -ForegroundColor Red }

    return [pscustomobject]@{
        Index = $Index; Dir = $RunDir; Ok = $ok; Met = $met
        Calls = $calls; Collections = $collections; InFlight = $inflight
        Attempted = $attempted; Faults = $faults; GapMs = $gapMs
        Died = $died; Frozen = $frozen; Restored = $restored
        Problems = ($problems -join '; ')
    }
}

# ------------------------------------------------------------------- the series
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
if (-not $OutDir) {
    $OutDir = Join-Path $root ('hook\obj\native\gate1-' + $stamp)
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# The evidence names the exact image.  A run whose summary does not say which build the
# RVAs belong to is a run that cannot be re-checked after the next update.
$imagePath = Join-Path $GamePath 'DarzasDominionGame.exe'
$script:imageLine = 'not found at ' + $imagePath
if (Test-Path -LiteralPath $imagePath) {
    $sha = (Get-FileHash -LiteralPath $imagePath -Algorithm SHA256).Hash.ToLowerInvariant()
    $script:imageLine = '{0}  sha256 {1}' -f $imagePath, $sha
}

Write-Host ''
Write-Host "gate 1 torture run"
Write-Host "  output root : $OutDir"
Write-Host "  image       : $script:imageLine"
Write-Host "  runs        : $Runs"
if ($Predicate -eq 'callinframe') {
    # Same feedback formula as the header, minus the frames spent before the start gate.
    $budget = [math]::Max(0, $Seconds * 55.5 - $StartAfter)
    $est = [math]::Floor($budget / ($Every + 55.5 * 0.035))
    Write-Host ("  expected    : about {0} forced collections per run ({1} s at 55.5 Hz, every {2}, first after {3} frames)" -f $est, $Seconds, $Every, $StartAfter) -ForegroundColor Yellow
}
elseif ($Predicate -eq 'collectioncount') {
    if ($CountPtrRva -ne '0x0') {
        Write-Host ("  counting    : the SERVER GC's gen0 count: g_heaps pointer at RVA {0}, {1} deref(s), offset {2} (no call into the GC)" -f $CountPtrRva, $CountDerefs, $CountOffset) -ForegroundColor Yellow
    } else {
        Write-Host ("  counting    : the collector's own gen0 count, loaded from RVA {0} (no call into the GC)" -f $CountRva) -ForegroundColor Yellow
    }
    Write-Host "                collections = the counter's delta over the run; the 650 is a count, not an interval" -ForegroundColor Yellow
    Write-Host "                zero over 3 min means the client allocated less than one gen0 budget (F15): be in a world" -ForegroundColor Yellow
}
Write-Host ''
if ($Predicate -eq 'collectioncount') {
    Write-Host "  while it runs: be logged in and standing in a WORLD -- the collector's count only" -ForegroundColor Yellow
    Write-Host "                 moves when the client allocates; a menu may collect nothing (F14)." -ForegroundColor Yellow
}
else {
    Write-Host "  while it runs: leave the client in the menu. For the wire anchors it has to" -ForegroundColor Yellow
    Write-Host "                 be logged in and standing in a world; Gate 1 only needs the tick." -ForegroundColor Yellow
}

$results = @()
for ($i = 1; $i -le $Runs; $i++) {
    $runDir = if ($Runs -eq 1) { $OutDir } else { Join-Path $OutDir ("run{0}" -f $i) }
    $r = Invoke-Gate1Run -Index $i -RunDir $runDir
    $results += $r
    if (-not $r.Ok -and $r.Kind -in @('no-target', 'inject-failed')) {
        Write-Host "  aborting the series: $($r.Detail)" -ForegroundColor Red
        break
    }
    if ($i -lt $Runs) { Start-Sleep -Seconds 3 }
}

# ------------------------------------------------------------------- verdict
$total = @{ Calls = [int64]0; Collections = [int64]0; InFlight = [int64]0; Faults = [int64]0 }
foreach ($r in $results) {
    if ($null -ne $r.Calls) {
        $total.Calls += $r.Calls; $total.Collections += $r.Collections
        $total.InFlight += $r.InFlight; $total.Faults += $r.Faults
    }
}

$lines = @(
    "gate 1 torture series  $stamp",
    ("recipe : predicate={0} variant={1} frame={2} every={3} startAfter={4} collect={5} count={6}, {7}s x {8} run(s)" -f $Predicate, $Variant, $FrameRva, $Every, $StartAfter, $CollectRva, $CountRva, $Seconds, $Runs),
    ("image  : {0}" -f $script:imageLine),
    '',
    ("{0,-4} {1,-6} {2,10} {3,12} {4,10} {5,9} {6}" -f 'run', 'result', 'calls', 'collections', 'in-flight', 'gap ms', 'notes')
)
$allOk = $true
foreach ($r in $results) {
    if ($null -eq $r.Calls) {
        $lines += ("{0,-4} {1,-6} {2,10} {3,12} {4,10} {5,9} {6}" -f $r.Index, 'FAIL', '-', '-', '-', '-', $r.Detail)
        $allOk = $false
        continue
    }
    $note = @()
    if ($r.Died) { $note += 'game died' }
    if ($r.Frozen) { $note += 'stalled' }
    if ($r.Faults -gt 0) { $note += 'fault' }
    if (-not $r.Met) { $note += 'under 650' }
    $lines += ("{0,-4} {1,-6} {2,10} {3,12} {4,10} {5,9} {6}" -f $r.Index, $(if ($r.Ok) { 'PASS' } else { 'FAIL' }), $r.Calls, $r.Collections, $r.InFlight, $r.GapMs.ToString('0.0', $inv), ($note -join ', '))
    if (-not $r.Ok) { $allOk = $false }
}
$lines += ''
$lines += ("totals : calls={0} collections={1} in-flight={2} faults={3}" -f $total.Calls, $total.Collections, $total.InFlight, $total.Faults)
$lines += ("verdict: {0}" -f $(if ($allOk) { 'PASS -- no run faulted, hung, or counted nothing' } else { 'FAIL -- see the per-run summaries' }))
$lines += ''
$lines += 'Next after the forcing series: -Variant alloc, then -Variant callback (the plan'
$lines += 'mandates both). The callback variant is the expected failure mode; read its'
$lines += 'summary for HOW it failed, not just that it did.'

$torture = Join-Path $OutDir 'torture.txt'
$lines | Set-Content -LiteralPath $torture -Encoding UTF8

Write-Host ''
Write-Host ($lines -join "`n")
Write-Host ''
Write-Host "evidence : $OutDir" -ForegroundColor Green
Write-Host "           $(if ($Runs -eq 1) { 'gate1.log, summary.txt' } else { 'run1..runN/gate1.log, run1..runN/summary.txt, torture.txt' }), transcript.txt, drelay-gate1.ini"
exit $(if ($allOk) { 0 } else { 1 })
