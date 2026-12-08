# Test-StateProbe.ps1 -- DrelayState.dll, checked without the game.
#
# WHAT THIS PROVES: the IAT walk finds QPC and send/recv by NAME and by ORDINAL;
# the Telepathy accumulator reassembles frames and the Move/HealthUpdate/Projectiles
# parsers read the right bytes (the Projectiles frame is a real 5.9.0 capture, so the
# C++ walk is pinned to the offline decoder); the frame filter counts a 60 Hz tick;
# the four-phase differential scan finds a MoveAngle field and the Moving byte in a
# host-owned fake input object whose layout the probe is not told; every IAT slot is
# restored on unload.
#
# WHAT IT DOES NOT PROVE: anything about the game.  The MoveAngle layout this
# probe writes against, and the phase->angle mapping of the real client, are live
# measurements (docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md section 15).
#
#   .\Test-StateProbe.ps1                 # build if needed, then run
#   .\Test-StateProbe.ps1 -NoBuild
#
# Exit codes: 0 every check passed, 1 a check failed, 2 the harness could not be built.
[CmdletBinding()]
param([switch] $NoBuild)

$ErrorActionPreference = 'Stop'
$failed = 0
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bin = Join-Path $here 'bin'
$dll = Join-Path $bin 'DrelayState.dll'
$hostExe = Join-Path $bin 'StateHost.exe'
$outDir = Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))) 'obj\native\state-selftest'

function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  {0,-58} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

if (-not $NoBuild) {
    & (Join-Path $here 'build.ps1')
    if ($LASTEXITCODE -ne 0) { exit 2 }
}
if (-not (Test-Path -LiteralPath $dll)) { Write-Host "not built: $dll" -ForegroundColor Red; exit 2 }

New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$log = Join-Path $outDir 'state.log'
if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }

Write-Host "`nstate probe, synthetic host:`n"
$p = Start-Process -FilePath $hostExe -ArgumentList @('--synth', $dll, $log, '14') -PassThru -Wait -NoNewWindow
$text = if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log } else { @() }

Check 'the host exits 0 (no fault, clean unload)' ($p.ExitCode -eq 0) "exit $($p.ExitCode)"
Check 'the probe reads its configuration from the environment' (($text | Select-String -SimpleMatch 'drelay state probe').Count -eq 1)
Check 'QPC is hooked and the frame function is matched' (($text | Select-String -SimpleMatch 'qpc=yes').Count -eq 1)
Check 'send is hooked by ordinal' (($text | Select-String -SimpleMatch 'send=yes').Count -eq 1)
Check 'recv is hooked by ordinal' (($text | Select-String -SimpleMatch 'recv=yes').Count -eq 1)

$frameLine = $text | Select-String -Pattern 'qpc frame=0x[0-9a-f]+ frames=(\d+) rate=([0-9.]+)/s' | Select-Object -Last 1
Check 'a QPC frame tick is counted' ($null -ne $frameLine) $(if ($frameLine) { $frameLine.Matches[0].Groups[1].Value + ' frames' } else { '' })
Check 'the frame rate is in the 40-70 Hz band' ($frameLine -and [double]$frameLine.Matches[0].Groups[2].Value -gt 40 -and [double]$frameLine.Matches[0].Groups[2].Value -lt 70) $(if ($frameLine) { $frameLine.Matches[0].Groups[2].Value + '/s' } else { '' })

$moves = ($text | Select-String -Pattern 'frame S .* id=0x004a').Count
$health = ($text | Select-String -Pattern 'frame [SR] .* id=0x0046').Count
Check 'Move frames are reassembled from send()' ($moves -gt 20) "$moves frames"
Check 'HealthUpdate frames are reassembled from recv()' ($health -gt 5) "$health frames"

$playerLine = $text | Select-String -Pattern 'player x=([-0-9.]+) y=([-0-9.]+) moves=(\d+) health=(\d+)/(\d+)' | Select-Object -Last 1
Check 'the Move parser recovers the player position' ($playerLine -and [math]::Abs([double]$playerLine.Matches[0].Groups[1].Value) -gt 1) $(if ($playerLine) { "x=$($playerLine.Matches[0].Groups[1].Value)" } else { '' })
Check 'the HealthUpdate parser recovers max health' ($playerLine -and [int]$playerLine.Matches[0].Groups[5].Value -gt 0) $(if ($playerLine) { "max=$($playerLine.Matches[0].Groups[5].Value)" } else { '' })
Check 'health never exceeds max health' ($playerLine -and [int]$playerLine.Matches[0].Groups[4].Value -le [int]$playerLine.Matches[0].Groups[5].Value)

$projLine = $text | Select-String -Pattern 'projectiles frames=(\d+) spawns=(\d+) rejected=(\d+) last=\(([-0-9.]+),([-0-9.]+)\) angle=([-0-9.]+)' | Select-Object -Last 1
Check 'a Projectiles frame is decoded from recv()' ($projLine -and [int]$projLine.Matches[0].Groups[1].Value -gt 0) $(if ($projLine) { "$($projLine.Matches[0].Groups[1].Value) frames" } else { '' })
$posLine = $text | Select-String -Pattern '^spawn .*pos=\(117\.851,116\.113\) angle=0\.984' | Select-Object -First 1
Check 'the Projectiles parser recovers the spawn position' ($null -ne $posLine) $(if ($posLine) { 'x=117.851 y=116.113 angle=0.984' } else { '' })
Check 'no Projectiles frame is rejected' ($projLine -and [int]$projLine.Matches[0].Groups[3].Value -eq 0) $(if ($projLine) { "$($projLine.Matches[0].Groups[3].Value) rejected" } else { '' })
$aoeLine = $text | Select-String -Pattern 'projectiles AOE-SKIP .*aoe=1 projectiles=3' | Select-Object -Last 1
Check 'an aoe tail is skipped, not allowed to discard its projectiles' ($null -ne $aoeLine) $(if ($aoeLine) { $aoeLine.Line.Trim() } else { '' })
$spawnLines = ($text | Select-String -Pattern '^spawn t=\d\d:\d\d:\d\d\.\d\d\d owner=\d+ start=\d+ idx=').Count
Check 'each decoded spawn is written to the log' ($spawnLines -gt 100) "$spawnLines lines"

$cand = $text | Select-String -Pattern 'discover candidates after phase 4: (\d+)' | Select-Object -Last 1
Check 'the four-phase scan leaves exactly one candidate' ($cand -and [int]$cand.Matches[0].Groups[1].Value -eq 1) $(if ($cand) { $cand.Matches[0].Groups[1].Value + ' candidates' } else { '' })
$found = $text | Select-String -Pattern 'discover FOUND moveangle=0x([0-9a-f]+) .* moving=0x([0-9a-f]+)'
Check 'the scan finds the fake MoveAngle field' ($null -ne $found)
Check 'the scan finds the Moving byte (10 bytes before MoveAngle)' ($found -and ([convert]::ToInt64($found.Matches[0].Groups[2].Value, 16) -eq ([convert]::ToInt64($found.Matches[0].Groups[1].Value, 16) + 13)))

Check 'every IAT slot is restored on unload' (($text | Select-String -SimpleMatch 'every slot restored').Count -eq 1)
Check 'no discovery failure is reported' (($text | Select-String -SimpleMatch 'discover failed').Count -eq 0)

Write-Host ""
if ($failed -eq 0) {
    Write-Host "PASS  0 failed" -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed check(s) failed" -ForegroundColor Red
exit 1
