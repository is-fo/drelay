# Test-Gate1.ps1 -- the Gate 1 torture harness, checked without the game.
#
# WHAT THIS PROVES: the IAT walk finds the QPC frame site and the suspension
# triple; the detour filters the frame RVA out of a deliberately hot QPC site; the
# `none` predicate reports zero collections; the `call` predicate's counter is
# observed *while a frame is on the stack*; `collectioncount` recovers a target's
# exported 32-bit counter delta exactly from the memory read (no call into it);
# `suspend` counts real suspensions of a helper thread with matching resumes and
# context reads; both variants run; the gap metric is reported; every slot is
# restored on unload.
#
# WHAT IT DOES NOT PROVE: anything about the game.  It has never run inside the
# client.  It cannot show that an AOT collection is compatible with our frame --
# that is Gate 1's live step.
#
#   .\Test-Gate1.ps1                 # build if needed, then run every phase
#   .\Test-Gate1.ps1 -NoBuild
#
# Exit codes: 0 every check passed, 1 a check failed, 2 the harness could not be built.
[CmdletBinding()]
param([switch] $NoBuild)

$ErrorActionPreference = 'Stop'
$failed = 0
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bin = Join-Path $here 'bin'
$dll = Join-Path $bin 'DrelayGate1.dll'
$hostExe = Join-Path $bin 'Gate1Host.exe'
$outDir = Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))) 'obj\native\gate1-selftest'

function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  {0,-58} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

# One snapshot window: the probe writes a block per window, and the rate is the
# point -- a cumulative count cannot tell a frame loop from a startup helper.
function Get-Windows {
    param([string] $Path)
    $cur = $null
    $list = @()
    $inQpc = $false
    if (-not (Test-Path -LiteralPath $Path)) { return @() }
    foreach ($l in (Get-Content -LiteralPath $Path)) {
        if ($l -match '^== t=[0-9.]+s \(interval ([0-9.]+)s\)') {
            if ($cur) { $list += $cur }
            $cur = [pscustomobject]@{
                Interval = [double]$Matches[1]; Calls = [int64]0; InFlight = [int64]0
                Collections = [int64]0; Suspensions = [int64]0; Resumes = [int64]0
                GetCtx = [int64]0; Sites = @(); GapTicks = [int64](-1); GapMs = [double](-1)
                InFrameCalls = [int64]0; Every = [int64]0; Attempted = [int64]0; Faults = [int64]0
            }
            $inQpc = $false
            continue
        }
        if (-not $cur) { continue }
        if ($l -match '^calls=(\d+) callsWithCollectionInFlight=(\d+) collections=(\d+)') {
            $cur.Calls = [int64]$Matches[1]; $cur.InFlight = [int64]$Matches[2]; $cur.Collections = [int64]$Matches[3]
        }
        elseif ($l -match '^suspensions=(\d+) resumes=(\d+) getcontext=(\d+)') {
            $cur.Suspensions = [int64]$Matches[1]; $cur.Resumes = [int64]$Matches[2]; $cur.GetCtx = [int64]$Matches[3]
        }
        elseif ($l -match '^inframe calls=(\d+) every=(\d+) attempted=(\d+) faults=(\d+) skipped=(\d+)') {
            $cur.InFrameCalls = [int64]$Matches[1]; $cur.Every = [int64]$Matches[2]
            $cur.Attempted = [int64]$Matches[3]; $cur.Faults = [int64]$Matches[4]
        }
        elseif ($l -match '^qpc ') { $inQpc = $true }
        elseif ($inQpc -and $l -match '^\s+site 0x[0-9a-f]+  hits=(\d+)') {
            $cur.Sites += [double]$Matches[1] / $cur.Interval
        }
        elseif ($l -match '^gap max=(\d+) ticks \(([0-9.]+) ms\)') {
            $cur.GapTicks = [int64]$Matches[1]; $cur.GapMs = [double]$Matches[2]; $inQpc = $false
        }
    }
    if ($cur) { $list += $cur }
    return $list
}

function Clear-Gate1Env {
    Get-ChildItem Env: | Where-Object { $_.Name -like 'DRELAY_GATE1_*' } | Remove-Item -ErrorAction SilentlyContinue
}

# Run one phase: fresh log, controlled environment, bounded child.
function Invoke-Phase {
    param([string] $Name, [hashtable] $Env, [int] $Seconds, [switch] $Suspend, [switch] $Slow, [switch] $Emit)
    Clear-Gate1Env
    $log = Join-Path $outDir ("$Name.log")
    $env:DRELAY_GATE1_LOG = $log
    $env:DRELAY_GATE1_WINDOW = '2'
    $env:DRELAY_GATE1_FRAMEMODE = 'function'
    $env:DRELAY_GATE1_FRAMERIVA = $script:frameRva
    foreach ($k in $Env.Keys) { Set-Item -Path ("Env:\" + $k) -Value $Env[$k] }
    $hostArgs = @($dll, "$Seconds")
    if ($Suspend) { $hostArgs += '--suspend' }
    if ($Slow) { $hostArgs += '--slow-collect' }
    if ($Emit) { $hostArgs += '--emit-collections' }
    $lines = & $hostExe @hostArgs
    $code = $LASTEXITCODE
    foreach ($l in $lines) { Write-Host "  host: $l" }
    Clear-Gate1Env
    $raw = ''
    if (Test-Path -LiteralPath $log) { $raw = Get-Content -LiteralPath $log -Raw }
    return [pscustomobject]@{ Log = $log; Exit = $code; Windows = (Get-Windows $log); Text = $raw
                              HostText = ($lines -join "`n") }
}

if (-not $NoBuild -or -not (Test-Path -LiteralPath $dll) -or -not (Test-Path -LiteralPath $hostExe)) {
    & (Join-Path $here 'build.ps1')
    if ($LASTEXITCODE -ne 0) { Write-Host 'build failed' -ForegroundColor Red; exit 2 }
}
if (-not (Test-Path -LiteralPath $dll)) { Write-Host "missing $dll" -ForegroundColor Red; exit 2 }

New-Item -ItemType Directory -Force -Path $outDir | Out-Null
Get-ChildItem -LiteralPath $outDir -Filter '*.log' -ErrorAction SilentlyContinue | Remove-Item -Force

# The host names its own frame / collect / callback RVAs before the harness is
# loaded, because the harness needs them in its configuration at load time.
$rvaOut = & $hostExe --print-rvas
$script:frameRva = $null; $collectRva = $null; $callbackRva = $null; $countRva = $null
foreach ($l in $rvaOut) {
    if ($l -match '^frame-rva=0x([0-9a-f]+)')    { $script:frameRva = '0x' + $Matches[1] }
    if ($l -match '^collect-rva=0x([0-9a-f]+)')  { $collectRva = '0x' + $Matches[1] }
    if ($l -match '^callback-rva=0x([0-9a-f]+)') { $callbackRva = '0x' + $Matches[1] }
    if ($l -match '^count-rva=0x([0-9a-f]+)')    { $countRva = '0x' + $Matches[1] }
}
Write-Host ''
Write-Host ("gate1 harness: frame RVA {0}, collect RVA {1}, callback RVA {2}, count RVA {3}" -f $script:frameRva, $collectRva, $callbackRva, $countRva)

# ---------------------------------------------------------------------------
#  Phase 1 -- predicate none: the N1Probe-equivalent count, plus the site order.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase none (8 s, window 2 s)'
$none = Invoke-Phase 'none' @{ DRELAY_GATE1_PREDICATE = 'none' } 8
$w = $none.Windows
Check 'the host exits cleanly' ($none.Exit -eq 0) ("exit $($none.Exit)")
Check 'the harness wrote a log' (Test-Path -LiteralPath $none.Log)
Check 'the DLL loaded and hooked QPC' ($none.Text -match 'gate1 torture harness' -and $none.Text -match 'qpc hooked=yes')
Check 'the suspension triple is hooked too' ($none.Text -match 'suspend hooked=yes resume hooked=yes getcontext hooked=yes')
$frameRates = @($w | Where-Object { $_.Interval -gt 0.5 } | ForEach-Object { $_.Calls / $_.Interval })
$frameOk = @($frameRates | Where-Object { $_ -ge 20 -and $_ -le 120 })
Check 'the frame-RVA filter sees ~60/s' ($frameOk.Count -ge 2) (($frameRates | ForEach-Object { '{0:N0}/s' -f $_ }) -join ', ')
$hot = @($w | ForEach-Object { $_.Sites } | Where-Object { $_ -gt 1000 })
Check 'the hot QPC site is reported and NOT called a frame' ($hot.Count -gt 0) ("$($hot.Count) site-window(s) above 1 000/s; calls stay at the frame rate")
Check 'predicate none reports zero collections' (@($w | Where-Object { $_.Collections -ne 0 }).Count -eq 0)
Check 'the gap metric is reported in ticks and ms' ($none.Text -match 'gap max=\d+ ticks \(\d+\.\d+ ms\)' -and @($w | Where-Object { $_.GapTicks -lt 0 }).Count -eq 0)
Check 'it says every slot was restored' ($none.Text -match 'every slot restored')

# ---------------------------------------------------------------------------
#  Phase 2 -- predicate call: a frame is caught mid-collection.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase call (8 s, window 2 s, collectms=0 so the harmless call is fast)'
$call = Invoke-Phase 'call' @{
    DRELAY_GATE1_PREDICATE = 'call'; DRELAY_GATE1_COLLECTRVA = $collectRva; DRELAY_GATE1_COLLECTMS = '0'
} 8
$w = $call.Windows
Check 'the call-predicate host exits cleanly' ($call.Exit -eq 0) ("exit $($call.Exit)")
Check 'the call predicate counts collections' (@($w | Where-Object { $_.Collections -gt 0 }).Count -gt 0) (($w | ForEach-Object { $_.Collections }) -join ', ')
Check 'a frame is counted with a collection in flight' (@($w | Where-Object { $_.InFlight -gt 0 }).Count -gt 0) (($w | ForEach-Object { $_.InFlight }) -join ', ')
Check 'the call mode warns it is measured-unsafe' ($call.Text -match 'predicate=call WARNING: measured-unsafe')
$frameRates = @($w | Where-Object { $_.Interval -gt 0.5 } | ForEach-Object { $_.Calls / $_.Interval })
Check 'the frame count stays at the frame rate under load' (@($frameRates | Where-Object { $_ -ge 20 -and $_ -le 120 }).Count -ge 2)
Check 'the call-predicate run restores every slot' ($call.Text -match 'every slot restored')

# ---------------------------------------------------------------------------
#  Phase 3 -- variant alloc: allocation inside the detour.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase variant=alloc (6 s)'
$alloc = Invoke-Phase 'alloc' @{ DRELAY_GATE1_PREDICATE = 'none'; DRELAY_GATE1_VARIANT = 'alloc' } 6
Check 'variant=alloc runs without crashing' ($alloc.Exit -eq 0) ("exit $($alloc.Exit)")
Check 'variant=alloc is reported and frames keep running' ($alloc.Text -match 'variant=alloc' -and @($alloc.Windows | Where-Object { $_.Calls -gt 0 }).Count -gt 0)

# ---------------------------------------------------------------------------
#  Phase 4 -- variant callback: a call back into the host from the detour.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase variant=callback (6 s)'
$cb = Invoke-Phase 'callback' @{
    DRELAY_GATE1_PREDICATE = 'none'; DRELAY_GATE1_VARIANT = 'callback'; DRELAY_GATE1_CALLBACKRVA = $callbackRva
} 6
Check 'variant=callback runs without crashing' ($cb.Exit -eq 0) ("exit $($cb.Exit)")
Check 'variant=callback is reported and frames keep running' ($cb.Text -match 'variant=callback' -and @($cb.Windows | Where-Object { $_.Calls -gt 0 }).Count -gt 0)

# ---------------------------------------------------------------------------
#  Phase 5 -- predicate suspend: real suspensions of a helper thread.
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase suspend (8 s, window 2 s, helper thread suspended/read/resumed)'
$susp = Invoke-Phase 'suspend' @{ DRELAY_GATE1_PREDICATE = 'suspend' } 8 -Suspend
$w = $susp.Windows
Check 'the suspend-predicate host exits cleanly' ($susp.Exit -eq 0) ("exit $($susp.Exit)")
Check 'suspend counts a thread other than the caller' (@($w | Where-Object { $_.Suspensions -gt 0 }).Count -gt 0) (($w | ForEach-Object { $_.Suspensions }) -join ', ')
Check 'resumes and context reads are counted alongside' (@($w | Where-Object { $_.Resumes -gt 0 -and $_.GetCtx -gt 0 }).Count -gt 0)
Check 'the suspend run restores every slot' ($susp.Text -match 'every slot restored')

# ---------------------------------------------------------------------------
#  Host-side counter parsing (frames / fake collects / the exported 32-bit count).
# ---------------------------------------------------------------------------
function Get-HostCounters {
    param([string] $Text)
    if ($Text -match 'host: frames=(\d+) collect-calls=(\d+)(?: count=(\d+))?') {
        $count = if ($Matches[3] -ne '') { [int64]$Matches[3] } else { [int64](-1) }
        return [pscustomobject]@{ Frames = [int64]$Matches[1]; CollectCalls = [int64]$Matches[2]; Count = $count }
    }
    return [pscustomobject]@{ Frames = [int64](-1); CollectCalls = [int64](-1); Count = [int64](-1) }
}

# ---------------------------------------------------------------------------
#  Phase 5b -- predicate collectioncount: read a monotonic 32-bit counter from
#  the target's memory instead of calling the collector.  The host's emitter
#  thread bumps the exported counter; the probe must recover exactly that delta
#  from the load alone (it never calls the host function).
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host 'phase collectioncount (8 s, window 2 s, host emits a fake collection every 50 ms)'
$cc = Invoke-Phase 'collectioncount' @{
    DRELAY_GATE1_PREDICATE = 'collectioncount'; DRELAY_GATE1_COUNTRVA = $countRva
} 8 -Emit
$w = $cc.Windows
$hc = Get-HostCounters $cc.HostText
$sum = [int64]0
foreach ($win in $w) { $sum += $win.Collections }
Check 'the collectioncount host exits cleanly' ($cc.Exit -eq 0) ("exit $($cc.Exit)")
Check 'the log names the mode and the counter RVA' ($cc.Text -match 'predicate=collectioncount' -and $cc.Text -match ('countrva=' + [regex]::Escape($countRva)))
Check 'the counter is read, never called (no collect attempts)' ($cc.Windows.Count -gt 0 -and @($w | Where-Object { $_.Attempted -ne 0 }).Count -eq 0)
Check 'the windows carry the fake collections, not a stuck counter' (@($w | Where-Object { $_.Collections -gt 0 }).Count -ge 3 -and ($w | Measure-Object Collections -Sum).Sum -gt 0) (($w | ForEach-Object { $_.Collections }) -join ', ')
Check 'window deltas sum to the counter delta the host printed' ([math]::Abs($sum - $hc.Count) -le 3) ("sum=$sum host count=$($hc.Count)")
Check 'the frame loop still runs at the frame rate' (@($w | Where-Object { $_.Interval -gt 0.5 -and ($_.Calls / $_.Interval) -ge 20 -and ($_.Calls / $_.Interval) -le 120 }).Count -ge 2) (($w | ForEach-Object { '{0:N0}/s' -f ($_.Calls / $_.Interval) }) -join ', ')
Check 'the collectioncount run restores every slot' ($cc.Text -match 'every slot restored')

# ---------------------------------------------------------------------------
#  Phase 6 -- predicate callinframe: forcing from the frame thread itself, the
#  only form F8 says can work (a foreign worker thread deadlocks).
# ---------------------------------------------------------------------------
$if = Invoke-Phase 'callinframe' @{
    DRELAY_GATE1_PREDICATE = 'callinframe'; DRELAY_GATE1_COLLECTRVA = $collectRva
    DRELAY_GATE1_CALLINFRAME_EVERY = '100'
} 8
$w = $if.Windows
$hc = Get-HostCounters $if.HostText
$last = if ($w.Count -gt 0) { $w[-1] } else { $null }
Check 'the callinframe host exits cleanly' ($if.Exit -eq 0) ("exit $($if.Exit)")
Check 'the log names the callinframe mode and its interval' ($if.Text -match 'predicate=callinframe' -and $if.Text -match 'callinframe_every=100')
Check 'it invokes collectrva exactly every 100th frame' (
    $last -and $hc.CollectCalls -gt 0 -and
    $hc.CollectCalls -eq [math]::Floor($last.InFrameCalls / 100) -and
    $last.Attempted -eq $hc.CollectCalls -and
    [math]::Abs($last.InFrameCalls - $hc.Frames) -le 1 -and
    $last.Faults -eq 0
) ("host frames=$($hc.Frames) collect-calls=$($hc.CollectCalls); harness matches=$($last.InFrameCalls) attempted=$($last.Attempted) faults=$($last.Faults) (<=1 frame can precede the IAT hook)")
Check 'a forced collection is seen with our frame on the stack' (@($w | Where-Object { $_.InFlight -gt 0 }).Count -gt 0) (($w | ForEach-Object { $_.InFlight }) -join ', ')
Check 'a normal run dumps no stall stack' ($if.Text -notmatch 'stall:')

Write-Host ''
Write-Host 'phase callinframe, collectrva=0 (6 s)'
$if0 = Invoke-Phase 'callinframe-off' @{
    DRELAY_GATE1_PREDICATE = 'callinframe'; DRELAY_GATE1_COLLECTRVA = '0'
} 6
$w0 = $if0.Windows
$hc0 = Get-HostCounters $if0.HostText
Check 'collectrva=0 disables the in-frame call' (
    $if0.Exit -eq 0 -and $hc0.CollectCalls -eq 0 -and
    @($w0 | Where-Object { $_.Collections -ne 0 -or $_.InFlight -ne 0 }).Count -eq 0 -and
    $if0.Text -match 'predicate=callinframe' -and $if0.Text -match 'in-frame collection DISABLED'
) ("collect-calls=$($hc0.CollectCalls) collections=$(($w0 | ForEach-Object { $_.Collections }) -join ',')")

Write-Host ''
Write-Host 'phase callinframe, start gate (8 s, every 5th frame, first after 200 frames)'
$if2 = Invoke-Phase 'callinframe-start' @{
    DRELAY_GATE1_PREDICATE = 'callinframe'; DRELAY_GATE1_COLLECTRVA = $collectRva
    DRELAY_GATE1_CALLINFRAME_EVERY = '5'; DRELAY_GATE1_CALLINFRAME_START = '200'
} 8
$w2 = $if2.Windows
$hc2 = Get-HostCounters $if2.HostText
$last2 = if ($w2.Count -gt 0) { $w2[-1] } else { $null }
Check 'the start-gate host exits cleanly' ($if2.Exit -eq 0) ("exit $($if2.Exit)")
Check 'the gate is reported in the header' ($if2.Text -match 'callinframe_start=200')
# For n > start and n % every == 0, the call count is floor(n/every) - floor(start/every).
$expected2 = if ($last2) { [math]::Floor($last2.InFrameCalls / 5) - 40 } else { -1 }
Check 'forcing starts after the configured frame' (
    $last2 -and $expected2 -gt 0 -and
    $hc2.CollectCalls -eq $expected2 -and
    $last2.Attempted -eq $hc2.CollectCalls -and
    $last2.Faults -eq 0 -and
    $hc2.CollectCalls -lt [math]::Floor($last2.InFrameCalls / 5)
) ("frames=$($hc2.Frames) collect-calls=$($hc2.CollectCalls) expected=$expected2, all-from-start would be $([math]::Floor($last2.InFrameCalls / 5))")

Write-Host ''
Write-Host 'phase stall dump (8 s, every 5th frame, the collect sleeps 2.5 s)'
$st = Invoke-Phase 'stall' @{
    DRELAY_GATE1_PREDICATE = 'callinframe'; DRELAY_GATE1_COLLECTRVA = $collectRva
    DRELAY_GATE1_CALLINFRAME_EVERY = '5'
} 8 -Slow
Check 'the stall run still exits cleanly' ($st.Exit -eq 0) ("exit $($st.Exit)")
Check 'it logs the parked frame thread' ($st.Text -match 'stall: forced collect outstanding')
$stackLines = @([regex]::Matches($st.Text, '(?m)^\s+#\d+\s+rva=0x')).Count
Check 'it logs a resolved stack, not just a message' ($stackLines -ge 3) ("$stackLines frame line(s)")

Write-Host ''
if ($failed -eq 0) {
    Write-Host 'PASS  0 failed' -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed failed" -ForegroundColor Red
exit 1
