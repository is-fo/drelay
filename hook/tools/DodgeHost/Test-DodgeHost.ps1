# Test-DodgeHost.ps1 -- the host's own checks, a synthetic live loop, and a seam read.
#
# THREE LAYERS, EACH NAMED FOR WHAT IT CAN PROVE.
#
#   selftest   the adapter and the real solver on hand-built snapshots: the spawn model, the fan
#              expansion, the ring cursor, the command mapping.  No game, no probe, no mapping.
#   sim        the production live loop against an in-process synthetic probe: polling, the
#              staleness guard, the decision, the write, and the release on shutdown.  Every
#              line above the probe boundary is the same code a live run executes.
#   read       the real memory-mapped offsets, against a block this script creates with
#              StateProbe.cpp's layout.  This is the check that catches a field that moved:
#              selftest and sim would both still pass, and every live decision would be wrong.
#
#   .\Test-DodgeHost.ps1              # build, then all three
#   .\Test-DodgeHost.ps1 -NoBuild     # use the last build
#
# Exit codes: 0 = every check passed, 1 = a check failed, 2 = the host would not build.
[CmdletBinding()]
param([switch] $NoBuild)

$ErrorActionPreference = 'Stop'
try { [void][System.Reflection.Assembly]::LoadWithPartialName('System.Core') } catch { }

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$dll = Join-Path $here 'bin\Release\DodgeHost.dll'
$exe = Join-Path $here 'bin\Release\DodgeHost.exe'
$obj = Join-Path (Split-Path -Parent (Split-Path -Parent $here)) 'obj\DodgeHost'
$ev = Join-Path $obj ('test-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))

$failed = 0
function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    Write-Host ("  {0,-58} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

# The apphost works for a human shell.  Under the agent's harness the apphost can be launched
# with a restricted token that cannot open a shared section for write; `dotnet DodgeHost.dll`
# runs the same code through the SDK host and does not have that problem.  Prefer `dotnet` so
# this test means the same thing in both places.
$dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
function Host-Program { if ($dotnet) { return @($dotnet.Source, $dll) } return @($exe) }

# ------------------------------------------------------------------------- build
if (-not $NoBuild) {
    Push-Location $here
    try {
        $out = & dotnet build -c Release --nologo -v q 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host ($out -join "`n")
            Write-Host "the host did not build"
            exit 2
        }
    } finally { Pop-Location }
}
if (-not (Test-Path -LiteralPath $dll)) {
    Write-Host "no build at $dll"
    exit 2
}

function Invoke-Host {
    param([string[]] $HostArgs)
    $prog = Host-Program
    $program = $prog[0]
    $rest = @($prog | Select-Object -Skip 1) + $HostArgs
    $out = & $program @rest 2>&1
    return [pscustomobject]@{ Code = $LASTEXITCODE; Lines = @($out); Text = ($out -join "`n") }
}

# ------------------------------------------------------------------------- selftest
Write-Host "selftest"
$r = Invoke-Host @('selftest')
Write-Host $r.Text
Check 'selftest exits green' ($r.Code -eq 0) "exit=$($r.Code)"

# ------------------------------------------------------------------------- sim
Write-Host ""
Write-Host "sim -- the production loop against a synthetic probe"
$s = Invoke-Host @('sim', '--seconds', '3', '--quiet')
Write-Host $s.Text
Check 'sim exits 0' ($s.Code -eq 0) "exit=$($s.Code)"
Check 'sim reports PASS' ($s.Text -match 'sim PASS') ''
Check 'sim dodged and released' ($s.Text -match 'steerSaw=True' -and $s.Text -match 'steerAtEnd=False') ''

# ------------------------------------------------------------------------- read
Write-Host ""
Write-Host "read -- the real shared-block offsets"

function Write-F32 {
    param($View, [int] $Offset, [double] $Value)
    $bits = [BitConverter]::ToInt32([BitConverter]::GetBytes([single]$Value), 0)
    $View.Write($Offset, $bits)
}
function Read-F32 {
    param($View, [int] $Offset)
    $bytes = [BitConverter]::GetBytes($View.ReadInt32($Offset))
    return [BitConverter]::ToSingle($bytes, 0)
}

if (-not (Test-Path -LiteralPath $ev)) { New-Item -ItemType Directory -Force -Path $ev | Out-Null }

$stateMap = $null
$ringMap = $null
$hitsMap = $null
try {
    $stateMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayState', 4096)
    $state = $stateMap.CreateViewAccessor()
    $state.Write(0, [uint32]0x44525354)     # DRST
    $state.Write(4, [uint32]1)
    $state.Write(8, [uint32]$PID)
    $state.Write(16, [long]123)
    Write-F32 $state 56 12.5                # playerX
    Write-F32 $state 60 -3.25               # playerY
    $state.Write(64, [uint32]77)
    $state.Write(80, [uint32]420)
    $state.Write(84, [uint32]500)
    $state.Write(216, [int]1)               # hookState
    Write-F32 $state 320 1.25               # inputAngle: the player's held direction
    $state.Write(324, [int]1)               # inputMoving
    $state.Write(328, [int]1)               # inputValid

    $ringMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayProjectiles', 48 + 80 * 256)
    $ring = $ringMap.CreateViewAccessor()
    $ring.Write(0, [uint32]0x44525052)      # DRPR
    $ring.Write(4, [uint32]1)
    $ring.Write(8, [uint32]$PID)
    $ring.Write(16, [long]1)                # head: one record
    $ring.Write(24, [long]1)                # spawns
    $ring.Write(32, [long]1)                # frames
    $o = 48
    $qpf = [System.Diagnostics.Stopwatch]::Frequency
    $qpc = [System.Diagnostics.Stopwatch]::GetTimestamp() - [long](0.6 * $qpf)
    $ring.Write($o + 0, [long]$qpc)
    Write-F32 $ring ($o + 8) 17.5           # x: five units east of the player at (12.5,-3.25)
    Write-F32 $ring ($o + 12) -3.25         # y
    Write-F32 $ring ($o + 16) ([math]::PI)  # angle: west, at the player
    Write-F32 $ring ($o + 20) 0.0           # angleGap
    $ring.Write($o + 40, [int]777)          # ownerId
    $ring.Write($o + 44, [int]9000)         # startId
    $ring.Write($o + 48, [int]1136)         # ownerType
    $ring.Write($o + 56, [int]25)           # damage
    $ring.Write($o + 72, [byte]0)           # index
    $ring.Write($o + 73, [byte]0)           # slotIndex
    $ring.Write($o + 74, [byte]1)           # amount

    # The hit ring starts empty: this first read must still see the spawn as a threat.
    $hitsMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayHits', 48 + 24 * 256)
    $hits = $hitsMap.CreateViewAccessor()
    $hits.Write(0, [uint32]0x44524854)      # DRHT
    $hits.Write(4, [uint32]1)
    $hits.Write(8, [uint32]$PID)
    $hits.Write(16, [long]0)                # head
    $hits.Write(24, [long]0)                # hits
    $hits.Write(32, [long]0)                # frames

    # A speed table measured from the hit corpus: 20 u/s for the fixture's owner type.
    $speeds = Join-Path $ev 'speeds.json'
    Set-Content -LiteralPath $speeds -Value '{ "1136": 20.0, "787": 10.5 }' -Encoding ascii

    $read = Invoke-Host @('read', '--dump-threats', '--speed-table', $speeds)
    $readFile = Join-Path $ev 'read.txt'
    Set-Content -LiteralPath $readFile -Value $read.Text
    Write-Host $read.Text
    Check 'read exits 0' ($read.Code -eq 0) "exit=$($read.Code)"
    Check 'read finds the state block' ($read.Text -match 'magic\s+0x44525354') ''
    Check 'read decodes the player position' ($read.Text -match 'player\s+\(12\.500, -3\.250\)') ''
    Check 'read decodes the player input before the command write' `
        ($read.Text -match 'input\s+angle 1\.2500\s+moving 1\s+valid 1') ''
    Check 'read decodes the ring header' ($read.Text -match 'spawns 1\s+frames 1') ''
    Check 'read finds the hit ring' ($read.Text -match '(?s)hits\s+pid \d+\s+head 0\s+hits 0') ''
    Check 'read expands the spawn into one threat' ($read.Text -match 'threats \(1\)') ''
    Check 'read decides on it' ($read.Text -match 'decision' -and $read.Text -match '(Move|Escape|NoAdmissible)') ''

    # --dump-threats: one line per threat per decision, with the family and the geometry.
    $threatLine = $read.Text | Select-String -Pattern 'threat frame=0 t=[0-9.]+ key=0x[0-9A-F]+ owner=777 type=1136 start=9000 idx=0 bullet=0/1 age=([0-9.]+) live=\(([\-0-9.]+),([\-0-9.]+)\) toPlayer=([0-9.]+) min=([0-9.]+) heading=' | Select-Object -First 1
    Check 'dump-threats prints one line with owner/type/age' ($null -ne $threatLine) $(if ($threatLine) { $threatLine.Matches[0].Value } else { '' })
    if ($threatLine) {
        # The table says 20 u/s, so live.x must equal 17.5 - 20*age (five units east, heading west).
        $age = [double]$threatLine.Matches[0].Groups[1].Value
        $liveX = [double]$threatLine.Matches[0].Groups[2].Value
        $implied = if ($age -gt 0.01) { (17.5 - $liveX) / $age } else { 0 }
        Check '--speed-table changes the predicted speed' ([math]::Abs($implied - 20.0) -lt 0.5) ("implied {0:0.0} u/s" -f $implied)
    } else { Check '--speed-table changes the predicted speed' $false 'no threat line' }

    # One ProjHit for the fixture's bullet: the next read must prune it and print the hit.
    $qpcHit = [System.Diagnostics.Stopwatch]::GetTimestamp()
    $hits.Write(48 + 0, [long]$qpcHit)
    $hits.Write(48 + 8, [int]9000)          # projectileId = startId + 0
    $hits.Write(48 + 12, [int]777)          # objectId
    $hits.Write(48 + 16, [int]0)            # playerProj = false (an enemy shot hit us)
    $hits.Write(16, [long]1)                # head
    $hits.Write(24, [long]1)                # hits
    $hits.Write(32, [long]1)                # frames
    $ring.Write($o + 0, [long]([System.Diagnostics.Stopwatch]::GetTimestamp() - [long](0.6 * $qpf)))

    $read2 = Invoke-Host @('read')
    Set-Content -LiteralPath (Join-Path $ev 'read-hit.txt') -Value $read2.Text
    Write-Host $read2.Text
    Check 'a ProjHit removes the threat it names' ($read2.Text -match 'threats \(0\)') ''
    $hitLine = $read2.Text | Select-String -Pattern 'hit t=[0-9.]+ pid=9000 oid=777 playerproj=0 matched=1 owner=777 type=1136 start=9000 idx=0 bullet=0/1 age=[0-9.]+ speed=4\.8 pred=\(([\-0-9.]+),([\-0-9.]+)\) player=\(12\.500,-3\.250\) gap=([0-9.]+)' | Select-Object -First 1
    Check 'the hit line reports predicted vs actual and the family' ($null -ne $hitLine) $(if ($hitLine) { $hitLine.Matches[0].Value } else { '' })
    Check 'a predicted/actual gap over 1 u is marked far' ($read2.Text -match 'far=1') ''

    # A local player's own projectile hit: it has no enemy spawn and must not read as a model
    # failure.  Its id starts at 0 (client-local), which is why it can never join a spawn.
    $hits.Write(48 + 24 + 0, [long]$qpcHit)
    $hits.Write(48 + 24 + 8, [int]5)        # projectileId (an own-shot id)
    $hits.Write(48 + 24 + 12, [int]1)       # objectId
    $hits.Write(48 + 24 + 16, [int]1)       # playerProj = true
    $hits.Write(16, [long]2)                # head
    $hits.Write(24, [long]2)                # hits
    $read3 = Invoke-Host @('read')
    Set-Content -LiteralPath (Join-Path $ev 'read-own-hit.txt') -Value $read3.Text
    Check 'an own-projectile hit is reported as own, not unmatched' ($read3.Text -match 'hit t=[0-9.]+ pid=5 oid=1 playerproj=1 own=1') ''
} finally {
    if ($hitsMap) { $hitsMap.Dispose() }
    if ($ringMap) { $ringMap.Dispose() }
    if ($stateMap) { $stateMap.Dispose() }
}

# ------------------------------------------------------------------------- projread
Write-Host ""
Write-Host "projread -- the live projectile snapshot's offsets"

# drelayProjMem: 128-byte header, then 512 records of 24 bytes.  Written here in the
# probe's order -- seq odd, payload, seq even -- because that double-write is the
# contract the reader depends on and a torn read must never be accepted.
$pmMap = $null
try {
    $pmMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayProjMem', 12416)
    $pm = $pmMap.CreateViewAccessor()
    $pm.Write(0, [uint32]0x4D525044)    # DRPM
    $pm.Write(4, [uint32]1)             # version
    $pm.Write(8, [uint32]$PID)
    $pm.Write(16, [long]1)              # seq odd: a frame is being written
    $pm.Write(24, [long]321)            # frames
    $pm.Write(32, [int]2)               # count
    $pm.Write(36, [int]2)               # state: armed
    $pm.Write(40, [int]12345)           # learned MethodTable, low 32 bits
    $pm.Write(44, [int]700)             # nodes walked
    $pm.Write(48, [int]0x728)           # layeroff
    $pm.Write(52, [int]8)               # listoff
    $pm.Write(56, [int]0)               # listmode
    $pm.Write(64, [long]1600)           # costUs
    $pm.Write(72, [long]200024)         # maxCostUs
    $pm.Write(80, [long]4)              # spawnsSeen
    $pm.Write(88, [long]12)             # votes
    Write-F32 $pm 96 12.5               # playerX
    Write-F32 $pm 100 -3.25             # playerY
    $o = 128
    Write-F32 $pm ($o + 0) 17.5
    Write-F32 $pm ($o + 4) -3.25
    Write-F32 $pm ($o + 8) 1.5
    Write-F32 $pm ($o + 12) -2.0
    $pm.Write($o + 16, [int]12345)       # mt
    $pm.Write($o + 20, [int]0x1457)      # flags: the zone-scoped node serial
    $o = 128 + 24
    Write-F32 $pm ($o + 0) 21.0
    Write-F32 $pm ($o + 4) 4.5
    Write-F32 $pm ($o + 8) 0.0
    Write-F32 $pm ($o + 12) 0.0
    $pm.Write($o + 16, [int]12345)
    $pm.Write($o + 20, [int]0x1458)
    $pm.Write(16, [long]2)              # seq even: the frame is complete

    $pr = Invoke-Host @('projread')
    $prFile = Join-Path $ev 'projread.txt'
    Set-Content -LiteralPath $prFile -Value $pr.Text
    Write-Host $pr.Text
    Check 'projread exits 0' ($pr.Code -eq 0) "exit=$($pr.Code)"
    Check 'projread finds the block and its version' ($pr.Text -match 'magic 0x4D525044 version 1') ''
    Check 'projread decodes the header' `
        ($pr.Text -match 'count 2 nodes 700 player \(12\.500, -3\.250\)' -and `
         $pr.Text -match 'layeroff 0x728 listoff 8 listmode 0') ''
    Check 'projread reads the first live position and velocity' `
        ($pr.Text -match 'rec 0 id 0x[0-9A-F]{8} \(17\.500, -3\.250\) vel \(1\.500, -2\.000\)') ''
    Check 'projread reads every record, not just the first' `
        ($pr.Text -match 'rec 1 id 0x[0-9A-F]{8} \(21\.000, 4\.500\) vel \(0\.000, 0\.000\)') ''
    Check 'projread reads the per-node id the record carries' `
        ($pr.Text -match 'rec 0 id 0x00001457' -and $pr.Text -match 'rec 1 id 0x00001458') ''
} finally {
    if ($pmMap) { $pmMap.Dispose() }
}

# ------------------------------------------------------------------------- read, live threats
Write-Host ""
Write-Host "read -- the decision path consumes drelayProjMem"

# The live snapshot is the decision sensor once it is armed: this fixture has one bullet
# at (6,0) flying west at 10 u/s, and no wire records at all.  The threat should come from
# the live record, carry the node serial, and be re-anchored on the published position.
$liveStateMap = $null
$livePmMap = $null
try {
    $liveStateMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayState', 4096)
    $liveState = $liveStateMap.CreateViewAccessor()
    $liveState.Write(0, [uint32]0x44525354)     # DRST
    $liveState.Write(4, [uint32]1)
    $liveState.Write(8, [uint32]$PID)
    $liveState.Write(16, [long]123)
    Write-F32 $liveState 56 0.0                 # playerX
    Write-F32 $liveState 60 0.0                 # playerY
    $liveState.Write(216, [int]1)               # hookState

    $livePmMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayProjMem', 12416)
    $lp = $livePmMap.CreateViewAccessor()
    $lp.Write(0, [uint32]0x4D525044)            # DRPM
    $lp.Write(4, [uint32]1)
    $lp.Write(8, [uint32]$PID)
    $lp.Write(16, [long]2)                      # seq even: a complete snapshot
    $lp.Write(24, [long]321)                    # frames
    $lp.Write(32, [int]1)                       # count
    $lp.Write(36, [int]2)                       # state: armed
    $lp.Write(40, [int]12345)                   # learned MethodTable
    $lp.Write(44, [int]700)                     # nodes
    $lp.Write(48, [int]0x728)
    $lp.Write(52, [int]8)
    $lp.Write(56, [int]0)
    Write-F32 $lp 96 0.0                        # playerX
    Write-F32 $lp 100 0.0                       # playerY
    Write-F32 $lp 128 6.0                       # x
    Write-F32 $lp 132 0.0                       # y
    Write-F32 $lp 136 -10.0                     # vx
    Write-F32 $lp 140 0.0                       # vy
    $lp.Write(144, [int]12345)                  # mt
    $lp.Write(148, [int]0x1457)                 # zone-scoped serial

    $liveRead = Invoke-Host @('read', '--dump-threats')
    $liveFile = Join-Path $ev 'read-live.txt'
    Set-Content -LiteralPath $liveFile -Value $liveRead.Text
    Write-Host $liveRead.Text
    Check 'read decodes the live projectile snapshot' `
        ($liveRead.Text -match 'state 2\s+mt 0x00003039\s+count 1\s+nodes 700') ''
    Check 'the decision uses the live set, not the absent wire ring' `
        ($liveRead.Text -match 'threats \(1\)') ''
    Check 'the live threat is re-anchored on the observed position with the observed velocity' `
        ($liveRead.Text -match 'threat frame=0 t=[0-9.]+ key=0x[0-9A-F]+ .*src=live ser=0x00001457 vel=\(-10\.000,0\.000\)') ''
} finally {
    if ($livePmMap) { $livePmMap.Dispose() }
    if ($liveStateMap) { $liveStateMap.Dispose() }
}

if ($failed -eq 0) {
    Write-Host ""
    Write-Host "all DodgeHost checks PASS" -ForegroundColor Green
    exit 0
}
Write-Host ""
Write-Host "$failed check(s) FAILED; evidence kept at $ev" -ForegroundColor Red
exit 1
