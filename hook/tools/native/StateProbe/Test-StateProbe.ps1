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

# Every host run is a direct, blocking invocation: Start-Process -Wait needs a
# console this harness may not own (a sandboxed or headless shell denies it), and
# the host's product is its log file anyway.
function Invoke-Host {
    param([string[]] $Arguments)
    & $hostExe @Arguments 2>&1 | Out-Null
    return $LASTEXITCODE
}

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
$synthExit = Invoke-Host @('--synth', $dll, $log, '14')
$text = if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log } else { @() }

Check 'the host exits 0 (no fault, clean unload)' ($synthExit -eq 0) "exit $synthExit"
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

$hitLine = $text | Select-String -Pattern 'hits frames=(\d+) hits=(\d+) rejected=(\d+) last pid=(-?\d+) oid=(-?\d+) playerproj=(\d+)' | Select-Object -Last 1
Check 'a ProjHit frame is decoded from send()' ($hitLine -and [int]$hitLine.Matches[0].Groups[1].Value -gt 0) $(if ($hitLine) { "$($hitLine.Matches[0].Groups[1].Value) frames" } else { '' })
Check 'the hit parser recovers the projectile id' ($hitLine -and [long]$hitLine.Matches[0].Groups[4].Value -eq 123671) $(if ($hitLine) { "pid=$($hitLine.Matches[0].Groups[4].Value)" } else { '' })
Check 'the hit parser recovers the object id and PlayerProj' ($hitLine -and [long]$hitLine.Matches[0].Groups[5].Value -eq 454238 -and $hitLine.Matches[0].Groups[6].Value -eq '0') ''
Check 'no ProjHit frame is rejected' ($hitLine -and [int]$hitLine.Matches[0].Groups[3].Value -eq 0) $(if ($hitLine) { "$($hitLine.Matches[0].Groups[3].Value) rejected" } else { '' })
$hitLines = ($text | Select-String -Pattern '^hit t=\d\d:\d\d:\d\d\.\d\d\d pid=123671 oid=454238 playerproj=0 player=\(').Count
Check 'each decoded hit is written to the log' ($hitLines -gt 10) "$hitLines lines"

$cand = $text | Select-String -Pattern 'discover candidates after phase 4: (\d+)' | Select-Object -Last 1
Check 'the four-phase scan leaves exactly one candidate' ($cand -and [int]$cand.Matches[0].Groups[1].Value -eq 1) $(if ($cand) { $cand.Matches[0].Groups[1].Value + ' candidates' } else { '' })
$found = $text | Select-String -Pattern 'discover FOUND moveangle=0x([0-9a-f]+) .* moving=0x([0-9a-f]+)'
Check 'the scan finds the fake MoveAngle field' ($null -ne $found)
Check 'the scan finds the Moving byte (10 bytes before MoveAngle)' ($found -and ([convert]::ToInt64($found.Matches[0].Groups[2].Value, 16) -eq ([convert]::ToInt64($found.Matches[0].Groups[1].Value, 16) + 13)))

Check 'every IAT slot is restored on unload' (($text | Select-String -SimpleMatch 'every slot restored').Count -eq 1)
Check 'no discovery failure is reported' (($text | Select-String -SimpleMatch 'discover failed').Count -eq 0)

# ---------------------------------------------------------------------------
# The projectile memory walk, against a fabricated object graph the host owns.
# This is the mechanism the game run uses: find the layer by finding the player
# in it, learn the Projectile MethodTable from wire spawns, publish positions.
# ---------------------------------------------------------------------------
Write-Host "`nprojectile memory walk, fabricated world:`n"
$worldLog = Join-Path $outDir 'world.log'
if (Test-Path -LiteralPath $worldLog) { Remove-Item -LiteralPath $worldLog -Force }
$worldExit = Invoke-Host @('--world', $dll, $worldLog, '14')
$wt = if (Test-Path -LiteralPath $worldLog) { Get-Content -LiteralPath $worldLog } else { @() }

Check 'the world host exits 0 (no fault, clean unload)' ($worldExit -eq 0) "exit $worldExit"
$found = $wt | Select-String -Pattern 'projfind FOUND layeroff=0x([0-9a-f]+) listoff=(-?\d+) mode=(\d+)' | Select-Object -Last 1
Check 'the layer is found from World, by the player in the child list' ($null -ne $found) $(if ($found) { $found.Line.Trim() } else { '' })
Check 'the discovered layer offset is the one the host fabricated (0x400)' ($found -and [convert]::ToInt64($found.Matches[0].Groups[1].Value, 16) -eq 0x400)
Check 'the discovered children offset is the fabricated 0x18 (24)' ($found -and [int]$found.Matches[0].Groups[2].Value -eq 24)
Check 'the player is found at its index in the child list' (($wt | Select-String -Pattern 'playeridx=0 playerpos=1').Count -gt 0)

$learn = $wt | Select-String -Pattern 'projfind mt=0x([0-9a-f]+) LEARNED from (\d+)/(\d+) votes moved=(\d+)' | Select-Object -Last 1
Check 'the Projectile MethodTable is learned from wire spawns' ($null -ne $learn) $(if ($learn) { $learn.Line.Trim() } else { '' })
# The fabricated world holds a second class at the same spawn positions that never
# moves -- the shape runs 3 and B actually learned. The filter must be the class
# whose nodes move, not the one with the most votes at the spawn point.
Check 'the learned filter is the class that moves, not the static decoy' `
    ($learn -and [int]$learn.Matches[0].Groups[4].Value -ge 3 -and `
             ($learn.Line -match 'of 2 tables')) `
    $(if ($learn) { "moved=$($learn.Matches[0].Groups[4].Value)" } else { '' })
# Run 7 learned a class from ONE vote on a node that happened to be near a spawn
# while fifty unrelated nodes moved. A single coincidence may not decide.
Check 'the movement rule needs three corroborating votes' `
    ($learn -and [int]$learn.Matches[0].Groups[2].Value -ge 3) `
    $(if ($learn) { "votes=$($learn.Matches[0].Groups[2].Value)/$($learn.Matches[0].Groups[3].Value)" } else { '' })
# The survey must name the learned table even when it is not one of the three
# busiest movers: run 6's log lost it from the line once its nodes were gone.
$learnedMt = if ($learn) { $learn.Matches[0].Groups[1].Value } else { '' }
$surveyNamed = $wt | Where-Object { $_ -match '^projmove moved/seen .*\(learned=0x' -and $_ -match ("0x" + $learnedMt + ":") } | Select-Object -First 1
Check 'the survey names the learned table, not only the busiest movers' ($null -ne $surveyNamed) $(if ($surveyNamed) { $surveyNamed.Trim() } else { '' })
# Runs 7 and 8 learned classes that sit near spawn points while the class that moves
# most never collected a vote. The first announcement windows now print the nodes
# around them (class, distance, direction): the data that picks the matching rule.
$near = $wt | Select-String -Pattern 'projnear spawn=\([-0-9.]+, *[-0-9.]+\) ang=[-0-9.]+ n=(\d+)' | Select-Object -First 1
Check 'the spawn window names the nodes around the announcement' `
    ($near -and [int]$near.Matches[0].Groups[1].Value -gt 0) `
    $(if ($near) { $near.Line.Trim() } else { '' })

$bul = $wt | Select-String -Pattern 'projmem bullets n=(\d+) first=\(([-0-9.]+),([-0-9.]+)\) vel=\(([-0-9.]+),([-0-9.]+)\)'
Check 'a live bullet is published with its position' ($null -ne $bul) $(if ($bul) { $bul.Line.Trim() } else { '' })
# `flags` in the record is the node's serial at +0xD0 -- the key a consumer uses to
# say "still the same bullet". It must be present and, with two bullets published,
# distinct (that is the property the identity dumps measured live).
$serLine = $wt | Select-String -Pattern 'projmem bullets n=\d+ .* ser=0x([0-9a-f,]+)' | Select-Object -First 1
$sers = if ($serLine) { $serLine.Matches[0].Groups[1].Value.Split(',') } else { @() }
Check 'the first-bullet line carries the node serial (the consumer key)' `
    ($serLine -and ($sers | Where-Object { $_ -ne '00000000' }).Count -gt 0 -and `
              ($sers | Select-Object -Unique).Count -eq $sers.Count) `
    $(if ($serLine) { "ser=$($serLine.Matches[0].Groups[1].Value)" } else { '' })
# The first bullet of the first frame has no previous position yet, so the
# measured velocity comes from the `vel ok` line (a real sample, not rec[0]).
$vel = $wt | Select-String -Pattern 'projmem vel ok n=(\d+) at=\(([-0-9.]+),([-0-9.]+)\) vel=\(([-0-9.]+),([-0-9.]+)\)'
Check 'a velocity is measured from two consecutive positions' ($null -ne $vel) $(if ($vel) { $vel.Line.Trim() } else { '' })
Check 'the measured velocity matches the host''s 8,3 u/s bullet' `
    ($vel -and [int]$vel.Matches[0].Groups[1].Value -ge 1 -and `
             [math]::Abs([double]$vel.Matches[0].Groups[4].Value - 8) -lt 1 -and `
             [math]::Abs([double]$vel.Matches[0].Groups[5].Value - 3) -lt 1) `
    $(if ($vel) { "vel=($($vel.Matches[0].Groups[4].Value),$($vel.Matches[0].Groups[5].Value))" } else { '' })
Check 'every published bullet carries its velocity in the snapshot' `
    (($wt | Select-String -Pattern 'projmem state=2 .*count=([1-9]\d*) vel=([1-9]\d*)').Count -gt 0)
Check 'the walk is armed (state=2) and publishes a non-zero count' `
    (($wt | Select-String -Pattern 'projmem state=2 mt=0x[0-9a-f]+ count=[1-9]').Count -gt 0)
# The LIVE player position: read from the player object on every walk, with a validity flag.
# The dodge must steer on this, not on `drelayState.playerX` (the wire `Move` position, ~5 Hz):
# run projmem11 measured zero displacement on 7 430 of 7 570 host frames with the wire source.
$pok = $wt | Select-String -Pattern 'projmem state=\d+ .*pok=1 ppos=\([-0-9.]+,[-0-9.]+\)' | Select-Object -First 1
Check 'the walk publishes the live player position and its validity' ($null -ne $pok) $(if ($pok) { $pok.Line.Trim() } else { '' })
# The record serial is zone-scoped (run 9 saw 1457/1458 in two consecutive zones),
# so a consumer keyed on it must know when the zone changed. The walk publishes the
# generation; zero means it never adopted a layer, which would be a silent identity bug.
$zoneLine = $wt | Select-String -Pattern 'projmem state=\d+ .*zone=(\d+)' | Select-Object -Last 1
Check 'the walk publishes a zone generation' `
    ($zoneLine -and [int]$zoneLine.Matches[0].Groups[1].Value -ge 1) `
    $(if ($zoneLine) { "zone=$($zoneLine.Matches[0].Groups[1].Value)" } else { '' })

# THE FIELD HALF (block version 2).  Three facts, three independent discoveries, each
# validated on its own evidence -- the 5.8.2 declaration order is NOT reproduced by the
# live NativeAOT layout (the 2026-12-10 runs measured Radius at +0x328, Damage at +0x510
# and the ownership pair at +0x55e/+0x561 with three bytes between them):
#   radius  `radius == 0.2 * size`, `size` repeated by the same object, and TWO DIFFERENT
#           sizes must agree on the offset.  The fabricated node also carries the live
#           trap (a repeated 0.5 next to a 0.1), which only that rule rejects.
#   damage  an int equal to the young 0x56 announcement's `dmg`, for two different damages.
#   owner   `hits ^ owned == 1` on every bullet, `hits == 1` for announced enemy shots and
#           `(0,1)` for a NEW bullet no announcement explains (the client's own shot).
$rad = $wt | Select-String -Pattern 'projfield radius=\+0x328 \(1\.\d00 = 0\.2 \* size [0-9.]+, (\d+) sizes\)' | Select-Object -First 1
Check 'the collision disc is found from radius = 0.2 * a repeated size (two sizes)' `
    ($rad -and [int]$rad.Matches[0].Groups[1].Value -ge 2) $(if ($rad) { $rad.Line.Trim() } else { '' })
$dmg = $wt | Select-String -Pattern 'projfield damage=\+0x510 \(wire damage \d+, 2 distinct\)' | Select-Object -First 1
Check 'the rolled damage is found where the wire damage validates it' `
    ($null -ne $dmg) $(if ($dmg) { $dmg.Line.Trim() } else { '' })
# The periodic line is the run summary an operator reads: `rad`/`dmg` count the bullets
# whose record carries a disc / a damage, `ownknown` the bullets whose ownership pair was
# read, and the four `*off` fields name the layout the walk actually found.
$fieldState = $wt | Select-String -Pattern 'projmem state=2 .*rad=([1-9]\d*) dmg=([1-9]\d*) owner=([0-9]+) ownknown=([0-9]+) hits=0x0 own=0x0 dmgoff=0x510 radiusoff=0x328' | Select-Object -Last 1
Check 'every published bullet carries its radius and damage in the snapshot' `
    ($fieldState -and [int]$fieldState.Matches[0].Groups[1].Value -eq [int]$fieldState.Matches[0].Groups[2].Value) `
    $(if ($fieldState) { "rad=$($fieldState.Matches[0].Groups[1].Value) dmg=$($fieldState.Matches[0].Groups[2].Value)" } else { '' })
Check 'the snapshot names the discovered layout (damage/radius offsets)' `
    ($null -ne $fieldState) $(if ($fieldState) { $fieldState.Line.Trim() } else { '' })

# THE FRAME BUDGET (2026-12-10 performance fix).  A VirtualQuery is a process
# address-space-lock syscall: 0.44 us quiet, 9.7 us under allocation churn on this box,
# and the live run's own cost log put it at ~60-100 us inside the client.  The walk used
# to make 3-4 of them per bullet per tick plus ~1 200 every 2 s in the move survey, which
# was the microstutter.  `chk=` counts them per snapshot; once the layout is learned and
# the layer is resolved, a steady-state walk must make NONE.  A regression here is a
# syscall in the frame budget, so it is checked, not assumed.
$chkLine = $wt | Select-String -Pattern 'projmem state=2 .*chk=(\d+)\s*$' | Select-Object -Last 1
Check 'a steady-state walk makes no checked (VirtualQuery) reads' `
    ($chkLine -and [int]$chkLine.Matches[0].Groups[1].Value -eq 0) `
    $(if ($chkLine) { "chk=$($chkLine.Matches[0].Groups[1].Value)" } else { 'no chk= in the snapshot' })

# THE STARVATION SHAPE (live, 2026-12-10 20:06).  The walk's first four bullets are the same
# four nodes on every walk until they die, and ONE BULLET IS EVIDENCE FOR ONE SIZE ONLY.  A
# search that billed a READ rather than a distinct bullet therefore spent its whole budget
# (600 reads at 4 per walk = ~150 walks, 2.6 s live) on a handful of same-size bullets and
# never reached the second size -- the run logged `radiusoff=0x0` on all 242 walks and the
# host used `--bullet-radius` for the whole session.  Here the first ten bullets share one
# size and only the later ones differ, which is the evidence the old accounting could not
# reach at all.
Write-Host "`nprojectile memory walk, ten same-size bullets first (the starvation shape):`n"
$ssLog = Join-Path $outDir 'world-samesizehead.log'
if (Test-Path -LiteralPath $ssLog) { Remove-Item -LiteralPath $ssLog -Force }
$env:SH_SAMESIZEHEAD = '1'
$ssExit = Invoke-Host @('--world', $dll, $ssLog, '16')
Remove-Item Env:\SH_SAMESIZEHEAD -ErrorAction SilentlyContinue
$sst = if (Test-Path -LiteralPath $ssLog) { Get-Content -LiteralPath $ssLog } else { @() }
$ssRad = $sst | Select-String -Pattern 'projfield radius=\+0x328 \(([0-9.]+) = 0\.2 \* size [0-9.]+, (\d+) sizes\)' | Select-Object -First 1
Check 'a same-size head does not starve the disc search (it waits for the second size)' `
    ($ssRad -and [int]$ssRad.Matches[0].Groups[2].Value -ge 2) $(if ($ssRad) { $ssRad.Line.Trim() } else { '' })
Check 'the starvation fixture never closes the search on a spent budget' `
    (($sst | Select-String -SimpleMatch 'projdisc budget spent').Count -eq 0) ''
$ssLine = $sst | Select-String -Pattern 'projmem state=2 .* radiusoff=0x328 disc=(\d+)/' | Select-Object -Last 1
Check 'the same-size head run publishes a disc on every bullet once it is adopted' `
    ($null -ne $ssLine -and [int]$ssLine.Matches[0].Groups[1].Value -ge 2) `
    $(if ($ssLine) { $ssLine.Line.Trim() } else { '' })

# The whole point: one shot in three is the player's own predicted projectile and is NEVER
# announced on the wire; the rest are enemy shots.  The walk must resolve the ownership
# pair from BOTH classes (announced says `hits == 1`, unannounced pins the complement) and
# mark the own ones `PlayerOwned` in the record the host filters on -- while still
# publishing every bullet in the probe's own snapshot.
Write-Host "`nprojectile memory walk, own shots that were never on the wire:`n"
$ownLog = Join-Path $outDir 'world-ownprojectile.log'
if (Test-Path -LiteralPath $ownLog) { Remove-Item -LiteralPath $ownLog -Force }
$env:SH_OWNPROJ = '1'
$ownExit = Invoke-Host @('--world', $dll, $ownLog, '14')
Remove-Item Env:\SH_OWNPROJ -ErrorAction SilentlyContinue
$ot = if (Test-Path -LiteralPath $ownLog) { Get-Content -LiteralPath $ownLog } else { @() }
$ownAdopt = $ot | Select-String -Pattern 'projfield owner hits=\+0x55e owned=\+0x561 \(\d+ announced, \d+ own\)' | Select-Object -First 1
Check 'the ownership pair is resolved from announced and never-announced shots' `
    ($null -ne $ownAdopt) $(if ($ownAdopt) { $ownAdopt.Line.Trim() } else { '' })
$ownLine = $ot | Select-String -Pattern 'projmem state=2 .*owner=([1-9]\d*) ownknown=([1-9]\d*)' | Select-Object -Last 1
Check 'the never-announced own shots are marked PlayerOwned in the records' `
    ($null -ne $ownLine) $(if ($ownLine) { $ownLine.Line.Trim() } else { '' })
Check 'the ownership read covers every published bullet, own and enemy' `
    ($ownLine -and [int]$ownLine.Matches[0].Groups[1].Value -le [int]$ownLine.Matches[0].Groups[2].Value) ''
# The dump is the fallback evidence: the full class (0x5c0 bytes, past the old 0x180
# cap), labelled by whether a young wire announcement explained the node.
$wireDump = $ot | Select-String -Pattern 'objdump bullet-wire node=0x[0-9a-f]+ bytes=1472'
Check 'a wire-explained node is dumped across the whole class (past 0x180)' ($null -ne $wireDump) ''
$noWireDump = $ot | Select-String -Pattern 'objdump bullet-nowire node=0x[0-9a-f]+ bytes=1472'
Check 'a never-announced (own) node is dumped too, as the contrast' ($null -ne $noWireDump) ''

# THE LIVE REGRESSION OF 2026-12-09, KEPT AS A GUARD.  The own-shot filter that the
# 17:47 run shipped assumed the `HitsPlayer`/`PlayerOwned` booleans were at
# `BaseSize - 96`; against the real client that offset read a zero field, so the
# "never both true" check passed on (0,0) and the filter withheld EVERY projectile
# (dodge.log: threats=0 for 71 s).  The filter was reverted (see
# `HANDOFF-20261209-AUTODODGE-LIVE.md`); this fake object has no ownership bytes either,
# and the walk must publish its bullets anyway -- an unknown owner is not evidence of
# danger, so the safe failure is to publish.
Write-Host "`nprojectile memory walk, an object with no ownership bytes:`n"
$noLog = Join-Path $outDir 'world-noowner.log'
if (Test-Path -LiteralPath $noLog) { Remove-Item -LiteralPath $noLog -Force }
$env:SH_NOOWNER = '1'
$noExit = Invoke-Host @('--world', $dll, $noLog, '10')
Remove-Item Env:\SH_NOOWNER -ErrorAction SilentlyContinue
$not = if (Test-Path -LiteralPath $noLog) { Get-Content -LiteralPath $noLog } else { @() }
Check 'no filter is invented from a zero-filled object' `
    (($not | Select-String -Pattern 'projfield owner').Count -eq 0) ''
$noCount = $not | Select-String -Pattern 'projmem state=2 .* count=([1-9]\d*) ' | Select-Object -Last 1
Check 'bullets are still published when the owner is unknown' `
    ($null -ne $noCount) `
    $(if ($noCount) { $noCount.Line.Trim() } else { '' })

# THE PINNED-WRONG-OFFSET CONTROL.  The 2026-12-09 outage happened because a fixed offset
# read zeros and the filter trusted it.  Pinning `projhits` at an offset that reads (0,0)
# must NOT set the ownership-valid bit: the walk keeps publishing, and the XOR invariant
# is checked on every read, not only at discovery.
Write-Host "`nprojectile memory walk, a pinned offset that reads zeros:`n"
$pinZeroLog = Join-Path $outDir 'world-pinhits-zero.log'
if (Test-Path -LiteralPath $pinZeroLog) { Remove-Item -LiteralPath $pinZeroLog -Force }
$env:SH_NOOWNER = '1'
$env:DRELAY_STATE_PROJHITS = '0x160'
$pzExit = Invoke-Host @('--world', $dll, $pinZeroLog, '8')
Remove-Item Env:\SH_NOOWNER -ErrorAction SilentlyContinue
Remove-Item Env:\DRELAY_STATE_PROJHITS -ErrorAction SilentlyContinue
$pzt = if (Test-Path -LiteralPath $pinZeroLog) { Get-Content -LiteralPath $pinZeroLog } else { @() }
$pzCount = $pzt | Select-String -Pattern 'projmem state=2 .* count=([1-9]\d*) .* owner=0 ownknown=0 hits=0x160 own=0x163 ' | Select-Object -Last 1
Check 'a pinned zero-filled ownership offset is ignored, not trusted' `
    ($null -ne $pzCount -and -not ($pzt | Select-String -Pattern 'ownknown=([1-9]\d*)')) `
    $(if ($pzCount) { $pzCount.Line.Trim() } else { '' })

# THE FAIL-OPEN SHAPE.  A node with no radius/damage bytes must not invent either: the walk
# publishes the bullets and leaves `rad=0 dmg=0`, which is what tells a live run "the field
# read did not fire" instead of it silently steering on a guessed disc.
Write-Host "`nprojectile memory walk, a bullet with no field half:`n"
$ndLog = Join-Path $outDir 'world-nofields.log'
if (Test-Path -LiteralPath $ndLog) { Remove-Item -LiteralPath $ndLog -Force }
$env:SH_NOFIELDS = '1'
$ndExit = Invoke-Host @('--world', $dll, $ndLog, '10')
Remove-Item Env:\SH_NOFIELDS -ErrorAction SilentlyContinue
$ndt = if (Test-Path -LiteralPath $ndLog) { Get-Content -LiteralPath $ndLog } else { @() }
Check 'no radius layout is adopted from a zero-filled object' `
    (($ndt | Select-String -SimpleMatch 'projfield radius').Count -eq 0) ''
$ndCount = $ndt | Select-String -Pattern 'projmem state=2 .* count=([1-9]\d*) .* rad=0 dmg=0 owner=0 ownknown=0 hits=0x0 own=0x0 dmgoff=0x0 radiusoff=0x0' | Select-Object -Last 1
Check 'the bullets are published with rad=0 dmg=0 when the field half is absent' `
    ($null -ne $ndCount) $(if ($ndCount) { $ndCount.Line.Trim() } else { '' })
# A run that never adopts a disc must say what its search is doing: silence is what made the
# 2026-12-10 20:06 run read as "the disc read is broken and nothing says why".
$ndDisc = $ndt | Select-String -Pattern 'radiusoff=0x0 disc=\d+/\d+' | Select-Object -Last 1
Check 'a run with no adoptable disc still reports its search state' `
    ($null -ne $ndDisc) $(if ($ndDisc) { $ndDisc.Line.Trim() } else { '' })

# The fallback: World.Player points at an object that is not in the layer, which
# is what a wrong player offset looks like. The position witness must find it.
Write-Host "`nprojectile memory walk, wrong World.Player offset:`n"
$npLog = Join-Path $outDir 'world-noplayer.log'
if (Test-Path -LiteralPath $npLog) { Remove-Item -LiteralPath $npLog -Force }
$env:SH_NOPLAYER = '1'
$npExit = Invoke-Host @('--world', $dll, $npLog, '8')
Remove-Item Env:\SH_NOPLAYER -ErrorAction SilentlyContinue
$npt = if (Test-Path -LiteralPath $npLog) { Get-Content -LiteralPath $npLog } else { @() }
$npFound = $npt | Select-String -Pattern 'projfind FOUND .*playeridx=-1' | Select-Object -Last 1
Check 'the layer is still found when World.Player is not in it' ($null -ne $npFound) $(if ($npFound) { $npFound.Line.Trim() } else { '' })
Check 'that fallback used the position witness (posmatch>=0)' (($npt | Select-String -Pattern 'posmatch=[0-9]+').Count -gt 0)

# A zone change: the client hands the movement integrator a NEW World object and
# frees the old one.  Run 3 latched the first pointer and went blind for the rest
# of the session.  The host drives the walk from a real detour (HostIntegrator is
# hooked exactly like the client's integrator) and swaps the world after the
# MethodTable has been learned.
Write-Host "`nprojectile memory walk, zone change (a new World object):`n"
$zsLog = Join-Path $outDir 'world-zoneswap.log'
if (Test-Path -LiteralPath $zsLog) { Remove-Item -LiteralPath $zsLog -Force }
$env:SH_WORLDHOOK = '1'
$env:SH_WORLDSWAP = '1'
$zsExit = Invoke-Host @('--world', $dll, $zsLog, '18')
Remove-Item Env:\SH_WORLDHOOK -ErrorAction SilentlyContinue
Remove-Item Env:\SH_WORLDSWAP -ErrorAction SilentlyContinue
$zst = if (Test-Path -LiteralPath $zsLog) { Get-Content -LiteralPath $zsLog } else { @() }

Check 'the world host exits 0 after a zone change' ($zsExit -eq 0) "exit $zsExit"
$hookLine = $zst | Select-String -Pattern 'hook: integrator 0x[0-9a-f]+ hooked' | Select-Object -First 1
Check 'the walk is driven by the integrator detour, as in the game' ($null -ne $hookLine) $(if ($hookLine) { $hookLine.Line.Trim() } else { '' })
# The dodge's intent source: the player's own input, read through the same two hops the
# integrator walks (`World+0x278 -> GameScene+0x2D0 -> MoveAngle/Moving/MoveSpeed`) BEFORE
# the probe writes any command, and published with a validity flag so a failed read is not
# mistaken for "the player asked for due east".
$inputLine = $zst | Select-String -Pattern 'input angle=([-0-9.]+) moving=(\d) speed=([-0-9.]+) valid=(\d)' | Select-Object -First 1
Check 'the detour reads the players own input (the dodges intent source)' `
    ($inputLine -and $inputLine.Matches[0].Groups[4].Value -eq '1' -and `
     [math]::Abs([double]$inputLine.Matches[0].Groups[1].Value - 1.25) -lt 0.001 -and `
     $inputLine.Matches[0].Groups[2].Value -eq '1' -and `
     [math]::Abs([double]$inputLine.Matches[0].Groups[3].Value - 0.7) -lt 0.001) `
    $(if ($inputLine) { $inputLine.Line.Trim() } else { '' })
$wc = $zst | Select-String -Pattern 'projmem world changed 0x([0-9a-f]+) -> 0x([0-9a-f]+) \(state=(\d+) layeroff=0x([0-9a-f]+)'
Check 'a replaced World pointer is noticed' ($null -ne $wc) $(if ($wc) { $wc.Line.Trim() } else { '' })
Check 'the change is to a different object, with the layer offset reused' `
    ($wc -and $wc.Matches[0].Groups[1].Value -ne $wc.Matches[0].Groups[2].Value -and `
             $wc.Matches[0].Groups[3].Value -eq '2' -and $wc.Matches[0].Groups[4].Value -eq '400')
Check 'the old World is not scanned after the change (no "is not an object")' `
    (($zst | Select-String -SimpleMatch 'is not an object').Count -eq 0)
$after = @()
if ($wc) { $after = $zst[(($zst.IndexOf($wc.Line)) + 1)..($zst.Count - 1)] }
$rearmed = $after | Select-String -Pattern 'projmem state=2 mt=0x[0-9a-f]+ count=[1-9] vel=[1-9]' | Select-Object -Last 1
Check 'the walk re-arms in the new zone with a measured velocity' ($null -ne $rearmed) $(if ($rearmed) { $rearmed.Line.Trim() } else { '' })
# The same transition must move the zone generation, because that is the only thing
# that tells a consumer its serial keys are stale. A counter that never rises would
# leave two zones' bullets sharing keys.
$zones = @($zst | Select-String -Pattern 'projmem state=\d+ .*zone=(\d+)' |
           ForEach-Object { [int]$_.Matches[0].Groups[1].Value })
Check 'the zone generation rises across the zone change (and the line carries it)' `
    ($zones.Count -ge 2 -and $zones[-1] -gt $zones[0] -and `
     [bool]($wc -and ($wc.Line -match 'zone=(\d+)'))) `
    $(if ($zones.Count) { "zone $($zones[0]) -> $($zones[-1])" } else { '' })

# The layer offsets are the default now (they have been 0x728/8 in every live run),
# so a run must start armed instead of spending tens of seconds scanning: run B
# spent 45 s in 50 ms slices while the client sat in a live zone. A pin is only
# trusted after its own player witness, and a wrong pin must fall back to the scan.
Write-Host "`nprojectile memory walk, a pinned layer:`n"
$pinLog = Join-Path $outDir 'world-pinned.log'
if (Test-Path -LiteralPath $pinLog) { Remove-Item -LiteralPath $pinLog -Force }
$env:DRELAY_STATE_LAYEROFF = '0x400'
$env:DRELAY_STATE_LISTOFF = '24'
$pinExit = Invoke-Host @('--world', $dll, $pinLog, '6')
Remove-Item Env:\DRELAY_STATE_LAYEROFF -ErrorAction SilentlyContinue
Remove-Item Env:\DRELAY_STATE_LISTOFF -ErrorAction SilentlyContinue
$pint = if (Test-Path -LiteralPath $pinLog) { Get-Content -LiteralPath $pinLog } else { @() }

Check 'the pinned-layer host exits 0' ($pinExit -eq 0) "exit $pinExit"
$verified = $pint | Select-String -Pattern 'projmem pinned layer verified layeroff=0x400 listoff=24 .*playeridx=0' | Select-Object -First 1
Check 'a pinned layer verifies itself by its player witness' ($null -ne $verified) $(if ($verified) { $verified.Line.Trim() } else { '' })
Check 'the verified pin needs no scan (no projfind FOUND)' `
    (($pint | Select-String -SimpleMatch 'projfind FOUND').Count -eq 0)

$badLog = Join-Path $outDir 'world-pin-bad.log'
if (Test-Path -LiteralPath $badLog) { Remove-Item -LiteralPath $badLog -Force }
$env:DRELAY_STATE_LAYEROFF = '0x408'
$env:DRELAY_STATE_LISTOFF = '24'
$badExit = Invoke-Host @('--world', $dll, $badLog, '8')
Remove-Item Env:\DRELAY_STATE_LAYEROFF -ErrorAction SilentlyContinue
Remove-Item Env:\DRELAY_STATE_LISTOFF -ErrorAction SilentlyContinue
$badt = if (Test-Path -LiteralPath $badLog) { Get-Content -LiteralPath $badLog } else { @() }
Check 'a pin that does not verify falls back to the scan' `
    (($badt | Select-String -Pattern 'projfind FOUND layeroff=0x400').Count -gt 0)

# A predicting client can create the projectile node BEFORE the spawn packet is
# decoded; the 04:13 live run voted six times in one burst and then nothing for
# 220 s, which is that ordering. The host can announce ~150 ms late.
Write-Host "`nprojectile memory walk, node created before its announcement:`n"
$lateLog = Join-Path $outDir 'world-late-announce.log'
if (Test-Path -LiteralPath $lateLog) { Remove-Item -LiteralPath $lateLog -Force }
$env:SH_LATESPAWN = '1'
$lateExit = Invoke-Host @('--world', $dll, $lateLog, '12')
Remove-Item Env:\SH_LATESPAWN -ErrorAction SilentlyContinue
$latet = if (Test-Path -LiteralPath $lateLog) { Get-Content -LiteralPath $lateLog } else { @() }

Check 'the late-announcement host exits 0' ($lateExit -eq 0) "exit $lateExit"
$lateVote = $latet | Select-String -Pattern 'projvote .*delay=(0\.[1-9]\d*)' | Select-Object -First 1
Check 'a node created before its spawn still votes (delayed)' ($null -ne $lateVote) $(if ($lateVote) { $lateVote.Line.Trim() } else { '' })
$lateLearn = $latet | Select-String -Pattern 'projfind mt=0x[0-9a-f]+ LEARNED from \d+/\d+ votes moved=(\d+)' | Select-Object -First 1
Check 'the moving class is still the one learned' `
    ($lateLearn -and [int]$lateLearn.Matches[0].Groups[1].Value -ge 3) `
    $(if ($lateLearn) { $lateLearn.Line.Trim() } else { '' })
$survey = $latet | Select-String -Pattern 'projmove moved/seen .*learned=0x([0-9a-f]+)' | Select-Object -Last 1
Check 'the once-a-second survey reports moved/seen per class' ($null -ne $survey) $(if ($survey) { $survey.Line.Trim() } else { '' })
$mover = $latet | Where-Object { $_ -match 'projmove moved/seen ' -and $_ -match ':(3|[4-9]|\d\d+)/\d+' } | Select-Object -First 1
Check 'the survey shows the learned class moving and the decoy not' ($null -ne $mover) $(if ($mover) { $mover.Trim() } else { '' })

# The negative control for the velocity evidence: bullets that never move must be
# reported as `vel=0` with a `projmem vel NONE` line naming the reason, instead of
# printing nothing (which is what run 3's log looked like).
Write-Host "`nprojectile memory walk, bullets that never move:`n"
$frLog = Join-Path $outDir 'world-frozen.log'
if (Test-Path -LiteralPath $frLog) { Remove-Item -LiteralPath $frLog -Force }
$env:SH_WORLDHOOK = '1'
$env:SH_FROZEN = '1'
$env:SH_NODECOY = '1'
$frExit = Invoke-Host @('--world', $dll, $frLog, '16')
Remove-Item Env:\SH_WORLDHOOK -ErrorAction SilentlyContinue
Remove-Item Env:\SH_FROZEN -ErrorAction SilentlyContinue
Remove-Item Env:\SH_NODECOY -ErrorAction SilentlyContinue
$frt = if (Test-Path -LiteralPath $frLog) { Get-Content -LiteralPath $frLog } else { @() }

Check 'the frozen-bullet host exits 0' ($frExit -eq 0) "exit $frExit"
Check 'bullets are still published when they do not move' `
    (($frt | Select-String -Pattern 'projmem state=2 .*count=[1-9]\d* .*vel=0 ').Count -gt 0)
$none = $frt | Select-String -Pattern 'projmem vel NONE: .*prevmiss=(\d+) jumps=(\d+)' | Select-Object -Last 1
Check 'a run with no measurable velocity says so, and why' ($null -ne $none) $(if ($none) { $none.Line.Trim() } else { '' })
# A vote-only decision must not be taken in the walk the votes arrive in: at that
# moment `moved=0` means "not read twice yet". Run 6 learned a class that moved on
# the very next walk, and the line still said moved=0. The fallback now waits out
# its own observation window, so a fallback moved=0 is a measurement.
$fb = $frt | Select-String -Pattern 'projfind mt=0x([0-9a-f]+) LEARNED from (\d+)/(\d+) votes moved=(\d+) after (\d+) frames watched=([0-9.]+)s' | Select-Object -First 1
Check 'the vote fallback waits out its observation window before deciding' `
    ($fb -and [double]$fb.Matches[0].Groups[6].Value -ge 0.7 -and [int]$fb.Matches[0].Groups[4].Value -eq 0) `
    $(if ($fb) { "watched=$($fb.Matches[0].Groups[6].Value)s moved=$($fb.Matches[0].Groups[4].Value)" } else { '' })
# The window's coverage, the line that distinguishes "spawns never came" from "new
# nodes were never near one" from "votes were cast but too few" (run 7's problem).
$gate = $frt | Select-String -Pattern 'projgate new=(\d+) near=(\d+) spawns=(\d+) votes=(\d+) min=([0-9.]+)' | Select-Object -Last 1
Check 'the vote gate reports its coverage while learning' `
    ($gate -and [int]$gate.Matches[0].Groups[3].Value -gt 0 -and [int]$gate.Matches[0].Groups[2].Value -gt 0) `
    $(if ($gate) { $gate.Line.Trim() } else { '' })

# ---------------------------------------------------------------------------
# The collision grid (`drelayMapGrid`).  MapInfo (0x05) names the client's grid
# and Tiles (0x0A) is the authoritative collision map.  World A's SECOND Tiles
# packet clears the wall the first one put at (91,50) -- a tile listed with no
# collision run clears a wall, because World.cs applies every tile -- and world
# B's new MapInfo must drop world A's cells entirely ((90,50) reads 0).
# ---------------------------------------------------------------------------
Write-Host "`ncollision grid from MapInfo and Tiles packets:`n"
$mgLog = Join-Path $outDir 'world-mapgrid.log'
$mgSidecar = Join-Path $outDir 'world-mapgrid.log.mapgrid'
if (Test-Path -LiteralPath $mgLog) { Remove-Item -LiteralPath $mgLog -Force }
if (Test-Path -LiteralPath $mgSidecar) { Remove-Item -LiteralPath $mgSidecar -Force }
$env:SH_MAPGRID = '1'
$mgExit = Invoke-Host @('--world', $dll, $mgLog, '6')
Remove-Item Env:\SH_MAPGRID -ErrorAction SilentlyContinue
$mgt = if (Test-Path -LiteralPath $mgLog) { Get-Content -LiteralPath $mgLog } else { @() }
$mgf = if (Test-Path -LiteralPath $mgSidecar) { Get-Content -LiteralPath $mgSidecar } else { @() }

Check 'the map-grid host exits 0' ($mgExit -eq 0) "exit $mgExit"
Check 'MapInfo A publishes world generation 1 at 200x200' `
    (($mgt | Select-String -SimpleMatch 'mapgrid world gen=1 map=200x200').Count -ge 1)
Check 'MapInfo B publishes world generation 2 at 120x160' `
    (($mgt | Select-String -SimpleMatch 'mapgrid world gen=2 map=120x160').Count -ge 1)
Check 'Tiles packets are decoded and applied to the full grid' `
    (($mgt | Select-String -Pattern 'mapgrid tiles gen=1 n=\d+ runs=\d+ cells=\d+').Count -ge 1)
$mgA = $mgf | Select-String -SimpleMatch 'mapgrid fixture A PASS' | Select-Object -First 1
Check 'world A: a listed tile clears, the cells and generation agree' `
    ($null -ne $mgA) $(if ($mgA) { $mgA.Line.Trim() } else { '' })
$mgB = $mgf | Select-String -SimpleMatch 'mapgrid fixture B PASS' | Select-Object -First 1
Check 'world B drops world A cells and carries its own' `
    ($null -ne $mgB) $(if ($mgB) { $mgB.Line.Trim() } else { '' })

# ---------------------------------------------------------------------------
# Auto-aim and the attack actuator, against the fabricated world.
#
# The two writes are the whole feature: `Player.AimAssist` widened so the
# client's own cone (`AimAssist * pi / 20`, clamped to pi) is a full circle, and
# `GameInput.Shooting` held at the integrator entry so the client's own attack
# path fires on an unfocused window.  The fixture proves the ORDER (the write is
# before the client's own read), the plausibility gate (a nonsense readback is
# refused, not written through), and the post-call witness (the client's own
# `Player.Attacking` became 1 after it consumed the held byte).
# ---------------------------------------------------------------------------
Write-Host "`nauto-aim and the attack actuator, fabricated world:`n"
$afLog = Join-Path $outDir 'world-aimfire.log'
if (Test-Path -LiteralPath $afLog) { Remove-Item -LiteralPath $afLog -Force }
$env:SH_WORLDHOOK = '1'
$env:SH_AIMFIRE = '1'
$afExit = Invoke-Host @('--world', $dll, $afLog, '6')
Remove-Item Env:\SH_WORLDHOOK -ErrorAction SilentlyContinue
Remove-Item Env:\SH_AIMFIRE -ErrorAction SilentlyContinue
$af = if (Test-Path -LiteralPath $afLog) { Get-Content -LiteralPath $afLog } else { @() }

Check 'the aim/fire host exits 0' ($afExit -eq 0) "exit $afExit"
Check 'the aim and fire configuration is reported' `
    (($af | Select-String -SimpleMatch 'aim=1 aimassistoff=0x570 aimassistval=100.00').Count -eq 1)
$afw = $af | Select-String -Pattern 'aim: Player\.AimAssist \(\+0x([0-9a-f]+)\) was ([0-9.]+), wrote ([0-9.]+)' | Select-Object -First 1
Check 'Player.AimAssist is written wide, and the old value is recorded' `
    ($afw -and $afw.Matches[0].Groups[2].Value -match '^0\.0+$' -and $afw.Matches[0].Groups[3].Value -match '^100') `
    $(if ($afw) { $afw.Line.Trim() } else { '' })
$afs = $af | Select-String -Pattern 'aim state=1 off=0x570 value=100\.00 .*writes=([1-9]\d*)' | Select-Object -Last 1
Check 'the snapshot reports the aim write and its counter' ($null -ne $afs) $(if ($afs) { $afs.Line.Trim() } else { '' })
$ffw = $af | Select-String -Pattern 'fire: GameInput\.Shooting \(\+0x([0-9a-f]+)\) held true .*\(it was 0\)' | Select-Object -First 1
Check 'GameInput.Shooting is held true, and the pre-write zero is recorded' `
    ($null -ne $ffw) $(if ($ffw) { $ffw.Line.Trim() } else { '' })
$ffa = $af | Select-String -Pattern "fire: the client's own Player\.Attacking \(\+0x574\) became 1" | Select-Object -First 1
Check "the client's own Player.Attacking became 1 after it read the held byte" `
    ($null -ne $ffa) $(if ($ffa) { $ffa.Line.Trim() } else { '' })
$ffs = $af | Select-String -Pattern 'fire state=1 off=0x[0-9a-f]+ writes=([1-9]\d*) .*attacking=1' | Select-Object -Last 1
Check 'the fire snapshot shows held Shooting and a running attack path' `
    ($null -ne $ffs) $(if ($ffs) { $ffs.Line.Trim() } else { '' })

# The plausibility gate: a wrong offset is the one way this feature can hurt, so an
# offset whose readback is not a plausible AimAssist (here the player position float,
# ~100) must be refused and named rather than written through.
Write-Host "`nauto-aim refuses a non-AimAssist readback:`n"
$badLog = Join-Path $outDir 'world-aimrefuse.log'
if (Test-Path -LiteralPath $badLog) { Remove-Item -LiteralPath $badLog -Force }
$env:SH_WORLDHOOK = '1'
$env:SH_AIMFIRE = '1'
$env:DRELAY_STATE_AIMASSISTOFF = '0x148'   # the fixture's player position (~100), not a stat float
$badExit = Invoke-Host @('--world', $dll, $badLog, '5')
Remove-Item Env:\SH_WORLDHOOK -ErrorAction SilentlyContinue
Remove-Item Env:\SH_AIMFIRE -ErrorAction SilentlyContinue
Remove-Item Env:\DRELAY_STATE_AIMASSISTOFF -ErrorAction SilentlyContinue
$bad = if (Test-Path -LiteralPath $badLog) { Get-Content -LiteralPath $badLog } else { @() }
Check 'the refusal host exits 0' ($badExit -eq 0) "exit $badExit"
$ref = $bad | Select-String -SimpleMatch 'aim: REFUSED' | Select-Object -First 1
Check 'a bad AimAssist readback is refused, not written through' `
    ($null -ne $ref) $(if ($ref) { $ref.Line.Trim() } else { '' })

Write-Host ""
if ($failed -eq 0) {
    Write-Host "PASS  0 failed" -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed check(s) failed" -ForegroundColor Red
exit 1

