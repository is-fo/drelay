# Run-N1Probe.ps1 -- one operator command for a Spike N1 frame run.
#
# WHAT IT DOES, IN ORDER
# ----------------------
#   1. makes a run directory under hook\obj\native\n1-<timestamp>\;
#   2. copies the probe DLL there and writes `drelay-probe.ini` beside it, so this
#      run's duration and log path cannot collide with the last one -- the game is
#      started by Steam, so *nothing* we set in our own environment reaches it, and
#      the ini is the only channel that does;
#   3. launches the game (or waits for it, with -NoLaunch);
#   4. waits for the process to be old enough (`-Settle`), which skips the launcher
#      stage that exits about a second after it starts a copy of itself;
#   5. injects the probe from an elevated injector -- the game runs elevated here, so
#      a medium-integrity `OpenProcess` fails with error 5;
#   6. waits for the probe to finish, reads its log, and writes `report.txt` and
#      `report.json` into the run directory;
#   7. closes the game unless -KeepGame.
#
# USAGE
#   .\Run-N1Probe.ps1                       # 60 s, launch via Steam, world or menu
#   .\Run-N1Probe.ps1 -Seconds 120          # longer window
#   .\Run-N1Probe.ps1 -NoLaunch             # game already running, just attach
#   .\Run-N1Probe.ps1 -Pid 12345            # a specific process
#   .\Run-N1Probe.ps1 -KeepGame             # leave the game open afterwards
#   .\Run-N1Probe.ps1 -NoElevate            # caller is already elevated
#
# WHAT TO DO WHILE IT RUNS
#   For the frame question alone, the menus are enough -- the tick runs there too.
#   For the **wire** anchors (WSASend/WSARecv) the character has to be logged in and
#   in a world, because nothing is sent before that; the report says `PAYLOADS none`
#   when it was a menu run, so the two are never confused afterwards.
#
# EXIT CODES: 0 the run completed and its log parsed; 1 the run failed; 2 a
# prerequisite is missing (probe, injector, or elevation and -NoElevate was given).
[CmdletBinding()]
param(
    [int] $Seconds = 60,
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
    # For the harness's own test against the synthetic host: the host is already at
    # the same integrity, so the elevation ladder does not apply to it.
    [switch] $NoElevateCheck,
    # ps  = LoadLibraryW from THIS shell (works under DSH; the game is medium integrity
    #       when launched directly).  exe = NativeInject.exe (the original path; needs a
    #       shell at or above the target's integrity, and a spawned helper EXE is denied
    #       OpenProcess under DSH -- see docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md section 3).
    [ValidateSet('ps', 'exe')]
    [string] $Injector = 'ps'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)))
. (Join-Path (Split-Path -Parent $PSScriptRoot) 'Find-GamePath.ps1')
try {
    $game = Resolve-DarzaGamePath -GamePath $GamePath
} catch {
    Write-Host "refused: $($_.Exception.Message)" -ForegroundColor Red
    exit 2
}
$GamePath = $game.Path
$probeSrc = Join-Path $root 'hook\tools\native\N1Probe\bin\DrelayNativeProbe.dll'
$injectorExe = Join-Path $root 'hook\obj\native\bin\NativeInject.exe'
$reporter = Join-Path $root 'hook\tools\native\probe_report.py'
$image = Join-Path $GamePath 'DarzasDominionGame.exe'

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
if (-not (Test-Path -LiteralPath $probeSrc)) { Fail "the probe DLL is not built: $probeSrc  (run hook\tools\native\N1Probe\build.ps1)" }
if ($Injector -eq 'exe' -and -not (Test-Path -LiteralPath $injectorExe)) { Fail "the injector is not built: $injectorExe  (run hook\tools\native\NativeInject\build.ps1, or pass -Injector ps)" }

# The elevation ladder is for the EXE injector only.  `-Injector ps` runs in this
# shell's token, and the direct launch is medium integrity, so there is nothing to
# elevate and no UAC prompt to answer (which under DSH would be a dead end anyway).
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
        '-Seconds', $Seconds, '-Name', $Name, '-Settle', $Settle,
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

# ---------------------------------------------------------------- the run directory
if (-not $OutDir) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $OutDir = Join-Path $root ('hook\obj\native\n1-' + $stamp)
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$probeDll = Join-Path $OutDir 'DrelayNativeProbe.dll'
$probeLog = Join-Path $OutDir 'probe.log'
$ini = Join-Path $OutDir 'drelay-probe.ini'
$transcript = Join-Path $OutDir 'transcript.txt'

Copy-Item -LiteralPath $probeSrc -Destination $probeDll -Force
@(
    '# written by Run-N1Probe.ps1 for this run; the probe reads it because the game',
    '# is started by Steam and cannot inherit this shell''s environment.',
    "log = $probeLog",
    "seconds = $Seconds",
    'payloads = 8'
) | Set-Content -LiteralPath $ini -Encoding ASCII

Write-Host ''
Write-Host "run directory : $OutDir"
Write-Host "probe         : $probeDll"
Write-Host "seconds       : $Seconds"
Write-Host ''

# ------------------------------------------------------------------ start and wait
if ($TargetPid) {
    $target = Get-Process -Id $TargetPid -ErrorAction SilentlyContinue
    if (-not $target) { Fail "no process with pid $TargetPid" 1 }
}
elseif (-not $NoLaunch) {
    # -NoNewWindow for an exe: a console app started from a console-less shell (an
    # agent session, a scheduled task) otherwise blocks Start-Process while the child
    # tries to own a new console.  A Steam URI goes to the shell instead, where the
    # parameter does not apply.
    $isUri = $Launch -match '^[a-z]+://'
    if ($LaunchArgs) {
        Write-Host "launching     : $Launch $LaunchArgs"
        if ($isUri) { Start-Process -FilePath $Launch -ArgumentList $LaunchArgs | Out-Null }
        else { Start-Process -FilePath $Launch -ArgumentList $LaunchArgs -NoNewWindow | Out-Null }
    } else {
        Write-Host "launching     : $Launch"
        if ($isUri) { Start-Process $Launch | Out-Null }
        else { Start-Process -FilePath $Launch -NoNewWindow | Out-Null }
    }
}
else {
    Write-Host "waiting for   : $Name (already running)"
}

# Which process is "the" one?  Two rules, and both are needed:
#
#   * when we launched it, only processes that appeared after the launch command are
#     candidates -- a leftover from an earlier run must not be injected into (that is
#     how a stale elevated host turned into an access-denied on the second try);
#   * the *newest* eligible candidate wins.  The game is a self-relaunching launcher,
#     so the copy it starts is newer than the launcher; `-Settle` then rules out a
#     process that is still too young to be the copy.
$since = $null
if (-not $TargetPid -and -not $NoLaunch) { $since = (Get-Date).AddSeconds(-1) }

$deadline = (Get-Date).AddSeconds($WaitForProcess)
$processName = [IO.Path]::GetFileNameWithoutExtension($Name)
if (-not $target) {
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
}

if (-not $target) { Fail "no '$Name' process older than $Settle ms appeared within $WaitForProcess s" 1 }

$age = [int](((Get-Date) - $target.StartTime).TotalMilliseconds)
Write-Host ("target        : pid {0}, alive {1} ms" -f $target.Id, $age)

# ---------------------------------------------------------------------- injection
# Two injectors, one contract: both must print a `result: PASS` line into the
# transcript, and a failure must name the Win32 error rather than "injection failed".
if ($Injector -eq 'ps') {
    Import-Module (Join-Path $root 'hook\tools\agent\Drelay.Inject.psm1') -Force
    $injectResult = Invoke-DllInjection -TargetPid $target.Id -DllPath $probeDll
    $injectOut = @($injectResult.Lines)
    $injectOut | Tee-Object -FilePath $transcript -Append | ForEach-Object { Write-Host "  $_" }
    $injectCode = if ($injectResult.Ok) { 0 } else { 1 }
} else {
    # Bare path, no embedded quotes: PowerShell 7.3+ passes an argument's quote
    # characters through to the native command line literally, so a pre-quoted path
    # reaches NativeInject with the quotes still on it and it reports "DLL not found".
    # (Windows PowerShell 5.1 strips them, which is why the first self-test missed this;
    # Test-RunN1Probe now launches the script with pwsh when it is installed.)
    $injectArgs = @('--pid', $target.Id, '--dll', $probeDll, '--keep')
    $injectOut = & $injectorExe @injectArgs 2>&1
    $injectCode = $LASTEXITCODE
    $injectOut | Tee-Object -FilePath $transcript -Append | ForEach-Object { Write-Host "  $_" }
}
if ($injectCode -ne 0 -or ($injectOut -join "`n") -notmatch 'result: PASS') {
    Fail "injection failed (exit $injectCode); transcript: $transcript" 1
}

# --------------------------------------------------------------------- collection
# The probe's own limit ends it; wait for the log to say so rather than for a fixed
# sleep, so a longer -Seconds does not truncate and a short one does not idle.
Write-Host ''
Write-Host "recording     : waiting up to $($Seconds + 30) s for the probe to finish"
$giveUp = (Get-Date).AddSeconds($Seconds + 30)
$done = $false
while ((Get-Date) -lt $giveUp) {
    Start-Sleep -Milliseconds 500
    if (Test-Path -LiteralPath $probeLog) {
        $tail = Get-Content -LiteralPath $probeLog -Tail 3 -ErrorAction SilentlyContinue
        if ($tail -and (($tail -join "`n") -match 'probe finished|every slot restored')) { $done = $true; break }
    }
}
if (-not $done) {
    Write-Host "  the probe did not report finishing -- reading the log as it stands" -ForegroundColor Yellow
}

if (-not $KeepGame) {
    Write-Host "closing       : pid $($target.Id)"
    try { $target.CloseMainWindow() | Out-Null } catch { }
    Start-Sleep -Seconds 3
    $still = Get-Process -Id $target.Id -ErrorAction SilentlyContinue
    if ($still) { try { $still | Stop-Process -Force } catch { } }
}

# ------------------------------------------------------------------------- report
$reportTxt = Join-Path $OutDir 'report.txt'
$reportJson = Join-Path $OutDir 'report.json'
$reportArgs = @($reporter, $probeLog, '--json', $reportJson)
if (Test-Path -LiteralPath $image) { $reportArgs += @('--image', $image) }
$reportOut = & python @reportArgs 2>&1
$reportCode = $LASTEXITCODE
$reportOut | Set-Content -LiteralPath $reportTxt -Encoding UTF8
Write-Host ''
$reportOut | ForEach-Object { Write-Host $_ }

Write-Host ''
if ($reportCode -ne 0) {
    Write-Host "the run recorded nothing usable -- see $reportTxt" -ForegroundColor Red
    exit 1
}
Write-Host "PASS  run directory: $OutDir" -ForegroundColor Green
Write-Host "      probe.log, report.txt, report.json, transcript.txt, drelay-probe.ini"
exit 0
