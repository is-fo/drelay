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
    # The host writes its banner to stderr, and Windows PowerShell turns redirected stderr
    # into a terminating error while $ErrorActionPreference is Stop. Capture it, do not stop.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = & $program @rest 2>&1
    } finally {
        $ErrorActionPreference = $previous
    }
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
    Check 'read decodes the ring header' ($read.Text -match 'spawns 1\s+frames 1') ''
    Check 'read finds the hit ring' ($read.Text -match '(?s)hits\s+pid \d+\s+head 0\s+hits 0') ''
    Check 'read expands the spawn into one threat' ($read.Text -match 'threats \(1\)') ''
    Check 'read decides on it' ($read.Text -match 'decision' -and $read.Text -match '(Move|Escape|NoAdmissible)') ''

    # --dump-threats: one line per threat per decision, with the family and the geometry.
    $threatLine = $read.Text | Select-String -Pattern 'threat frame=0 t=[0-9.]+ key=0x[0-9A-F]+ owner=777 type=1136 start=9000 idx=0 bullet=0/1 age=([0-9.]+) live=\(([\-0-9.]+),([\-0-9.]+)\) toPlayer=([0-9.]+) min=([0-9.]+) hitsPlayer=1 (?:radius=[\-0-9.]+ dmg=[\-0-9.]+ )?projable=1 heading=.*src=wire' | Select-Object -First 1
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
    if ($ring) { $ring.Dispose() }
    if ($state) { $state.Dispose() }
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
    $pm.Write(104, [int]3)              # zone generation: unique serials within it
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
    Check 'projread reads the zone generation' ($pr.Text -match 'zone 3') ''
    Check 'projread reads the first live position and velocity' `
        ($pr.Text -match 'rec 0 id 0x[0-9A-F]{8} \(17\.500, -3\.250\) vel \(1\.500, -2\.000\)') ''
    Check 'projread reads every record, not just the first' `
        ($pr.Text -match 'rec 1 id 0x[0-9A-F]{8} \(21\.000, 4\.500\) vel \(0\.000, 0\.000\)') ''
    Check 'projread reads the per-node id the record carries' `
        ($pr.Text -match 'rec 0 id 0x00001457' -and $pr.Text -match 'rec 1 id 0x00001458') ''
} finally {
    if ($pm) { $pm.Dispose() }
    if ($pmMap) { $pmMap.Dispose() }
}

# ------------------------------------------------------------------------- projread, v2
# The field half (block version 2): 48-byte records carrying radius, size, damage,
# speed, lifetime and the ownership bits, plus the four discovered offsets in the header.
# The same block name and mapping size as version 1 would be 12416 bytes with 256 records;
# the capacity stays 512 here so a v1 reader's count sanity check is unchanged.
Write-Host ""
Write-Host "projread -- the field half (version 2)"
$pmMapV2 = $null
try {
    $pmMapV2 = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayProjMem', 24704)
    $pv = $pmMapV2.CreateViewAccessor()
    $pv.Write(0, [uint32]0x4D525044)    # DRPM
    $pv.Write(4, [uint32]2)             # version 2: the field half
    $pv.Write(8, [uint32]$PID)
    $pv.Write(16, [long]2)              # seq even: a complete frame
    $pv.Write(24, [long]500)
    $pv.Write(32, [int]1)               # count
    $pv.Write(36, [int]2)               # state: armed
    $pv.Write(40, [int]12345)
    $pv.Write(44, [int]700)
    $pv.Write(48, [int]0x728)
    $pv.Write(52, [int]8)
    $pv.Write(56, [int]0)
    Write-F32 $pv 96 12.5
    Write-F32 $pv 100 -3.25
    $pv.Write(104, [int]3)              # zone
    $pv.Write(108, [int]1)              # playerOK
    $pv.Write(112, [int]0x55E)          # hitsOff: Projectile.HitsPlayer
    $pv.Write(116, [int]0x561)          # ownOff: Projectile.PlayerOwned
    $pv.Write(120, [int]0x510)          # damageOff: Projectile.Damage
    $pv.Write(124, [int]0x328)          # radiusOff: Projectile.Radius
    $o = 128
    Write-F32 $pv ($o + 0) 17.5
    Write-F32 $pv ($o + 4) -3.25
    Write-F32 $pv ($o + 8) -10.0
    Write-F32 $pv ($o + 12) 0.0
    Write-F32 $pv ($o + 16) 1.25         # Projectile.Radius (Desc.Size 6.25 * 0.2)
    Write-F32 $pv ($o + 20) 12.0         # Desc.Speed
    Write-F32 $pv ($o + 24) 1.5          # Desc.Lifetime
    $pv.Write($o + 28, [int]40)          # Projectile.Damage
    $pv.Write($o + 32, [int]12345)       # mt
    $pv.Write($o + 36, [int]0x1457)      # serial
    $pv.Write($o + 40, [uint32]0x31)     # owner: HitsPlayer + field valid + ownership valid
    Write-F32 $pv ($o + 44) 6.25         # the size the disc came from (radius / 0.2)

    $pr2 = Invoke-Host @('projread')
    $pr2File = Join-Path $ev 'projread-v2.txt'
    Set-Content -LiteralPath $pr2File -Value $pr2.Text
    Write-Host $pr2.Text
    Check 'projread decodes a version-2 block' `
        ($pr2.Code -eq 0 -and $pr2.Text -match 'version 2') "exit=$($pr2.Code)"
    Check 'projread reports the discovered field offsets' `
        ($pr2.Text -match 'fields hits 0x55E owned 0x561 damage 0x510 radius 0x328') ''
    Check 'projread decodes the record s collision disc and damage' `
        ($pr2.Text -match 'radius 1\.250 size 6\.250 dmg 40 speed 12\.000 life 1\.500 owner 0x31') ''
} finally {
    if ($pv) { $pv.Dispose() }
    if ($pmMapV2) { $pmMapV2.Dispose() }
}


# ------------------------------------------------------------------------- read, from memory
Write-Host ""
Write-Host "read -- the decision path from the LIVE memory bullets"

# The seam read above exercised the wire model.  This one has NO ring at all: the only
# sensor is `drelayProjMem`, and the threat has to come from the record's observed
# position and measured velocity.  It is the end-to-end check of the consumer: block
# layout -> ProjMemThreats -> DodgeSolver -> a decision, with the zone-scoped key
# printed so the identity rule is visible rather than asserted.
$pmMap2 = $null
$stateMap2 = $null
try {
    $stateMap2 = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayState', 4096)
    $state2 = $stateMap2.CreateViewAccessor()
    $state2.Write(0, [uint32]0x44525354)
    $state2.Write(4, [uint32]1)
    $state2.Write(8, [uint32]$PID)
    $state2.Write(16, [long]500)
    # Deliberately NOT where the walk says the player is: the wire position is the 5 Hz
    # `Move` value, and the host must prefer the live one from `drelayProjMem` (run
    # projmem11 measured it frozen on 7 430 of 7 570 frames). A host that used this
    # position would put the threat 700 units away and decide NoThreat.
    Write-F32 $state2 56 500.0
    Write-F32 $state2 60 500.0
    $state2.Write(64, [uint32]900)
    $state2.Write(80, [uint32]420)
    $state2.Write(84, [uint32]500)
    $state2.Write(216, [int]1)
    # The player's own input, as StateProbe reads it at the integrator entry: east, moving,
    # full speed, and the read resolved. The host must report it and use it as the intent.
    Write-F32 $state2 320 ([math]::PI / 2)   # MoveAngle
    $state2.Write(324, [int]1)              # Moving
    Write-F32 $state2 328 1.0               # MoveSpeed
    $state2.Write(336, [int]1)              # the read resolved

    $pmMap2 = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayProjMem', 24704)
    $pm2 = $pmMap2.CreateViewAccessor()
    $pm2.Write(0, [uint32]0x4D525044)
    $pm2.Write(4, [uint32]2)
    $pm2.Write(8, [uint32]$PID)
    $pm2.Write(16, [long]1000)          # seq even: a complete frame
    $pm2.Write(24, [long]900)
    $pm2.Write(32, [int]2)              # count: one enemy bullet + one own shot
    $pm2.Write(36, [int]2)              # state: armed
    $pm2.Write(40, [int]12345)
    $pm2.Write(44, [int]700)
    $pm2.Write(48, [int]0x728)
    $pm2.Write(52, [int]8)
    $pm2.Write(56, [int]0)
    Write-F32 $pm2 96 12.5              # the LIVE player position, read every walk
    Write-F32 $pm2 100 -3.25
    $pm2.Write(104, [int]3)             # zone 3
    $pm2.Write(108, [int]1)             # playerOK: the object read succeeded
    $o = 128
    Write-F32 $pm2 ($o + 0) 17.5        # five units east of the player
    Write-F32 $pm2 ($o + 4) -3.25
    Write-F32 $pm2 ($o + 8) -10.0       # measured velocity: straight at the player
    Write-F32 $pm2 ($o + 12) 0.0
    $pm2.Write($o + 32, [int]12345)     # mt (v2: +32, after radius/size/speed/life/dmg)
    $pm2.Write($o + 36, [int]0x1457)    # serial (v2: +36)
    $pm2.Write($o + 40, [uint32]0x31)   # enemy: HitsPlayer + both validity bits
    # The player's OWN shot, same path but marked PlayerOwned (bit1, bit5).  It must
    # never reach the solver; this is the end-to-end own-shot exclusion, from the
    # memory block through ProjMemThreats to the decision.
    $o2 = $o + 48
    Write-F32 $pm2 ($o2 + 0) 18.0
    Write-F32 $pm2 ($o2 + 4) -3.25
    Write-F32 $pm2 ($o2 + 8) -10.0
    Write-F32 $pm2 ($o2 + 12) 0.0
    $pm2.Write($o2 + 32, [int]12345)
    $pm2.Write($o2 + 36, [int]0x1458)
    $pm2.Write($o2 + 40, [uint32]0x32)  # own: PlayerOwned + ownership valid

    $mr = Invoke-Host @('read')
    $mrFile = Join-Path $ev 'read-live.txt'
    Set-Content -LiteralPath $mrFile -Value $mr.Text
    Write-Host $mr.Text
    Check 'read from memory exits 0' ($mr.Code -eq 0) "exit=$($mr.Code)"
    Check 'read sees the armed walk and its zone' `
        ($mr.Text -match 'state\s+2\s' -and $mr.Text -match 'bullets\s+2\s+\(the live snapshot; zone 3\)') ''
    Check 'the memory walk reports the own shot it excluded' `
        ($mr.Text -match 'bullets\s+2\s+' -and $mr.Text -match 'threats \(1\)') ''
    Check 'the memory walk is the source of the threats' ($mr.Text -match 'source\s+memory') ''
    Check 'the threat is the live bullet, not a ring prediction' `
        ($mr.Text -match 'threats \(1\)' -and $mr.Text -match 'live=\(17\.50,-3\.25\)') ''
    Check 'the key carries the zone and the node serial' ($mr.Text -match 'key=0x300001457') ''
    Check 'the solver decides on the live bullet' `
        ($mr.Text -match 'decision' -and $mr.Text -match '(Move|Escape|NoAdmissible)') ''
    Check 'read reports the player s own input (the old adapter s intent source)' `
        ($mr.Text -match 'input\s+angle 1\.5708 moving 1 speed 1\.000 valid 1') ''
    Check 'read uses the walk s live player position, not the 5 Hz wire one' `
        ($mr.Text -match 'player\s+\(12\.500, -3\.250\) ok' -and `
         $mr.Text -match 'live-to-player=5\.00') ''

    # The production loop, on the same blocks.  One second is shorter than the liveness
    # window, so a static fabricated state block is not "stale".  It runs WITHOUT
    # `--dry-run` on purpose: the command path (heading, `MoveSpeed` scale, and the release
    # on exit) is part of the ported algorithm, and this is the only place it can be
    # asserted without a game.
    $lv = Invoke-Host @('live', '--seconds', '1', '--quiet', '--source', 'mem')
    $lvFile = Join-Path $ev 'live-mem.txt'
    Set-Content -LiteralPath $lvFile -Value $lv.Text
    Write-Host $lv.Text
    Check 'the live loop runs on the memory walk' ($lv.Code -eq 0) "exit=$($lv.Code)"
    Check 'every live frame took its threats from memory' `
        ($lv.Text -match 'dodge source mem=([1-9]\d*) ring=0') ''
    # The command the host left in the block: a release (cmdSteer 0) and, from the last Move,
    # a `MoveSpeed` multiplier the probe can write. A scale of 0 or 1.0-only would mean the
    # solver's 0.35/0.7 steps are being dropped on the way to the actuator.
    $scaleBits = $state2.ReadInt32(332)
    $leftScale = [BitConverter]::ToSingle([BitConverter]::GetBytes($scaleBits), 0)
    $leftSteer = $state2.ReadInt32(192)
    Check 'the host released the command and wrote a real speed scale' `
        ($leftSteer -eq 0 -and ($leftScale -eq 1.0 -or $leftScale -eq 0.7 -or $leftScale -eq 0.35)) `
        "cmdSteer=$leftSteer cmdScale=$leftScale"
} finally {
    if ($state2) { $state2.Dispose() }
    if ($pm2) { $pm2.Dispose() }
    if ($stateMap2) { $stateMap2.Dispose() }
    if ($pmMap2) { $pmMap2.Dispose() }
}

# ------------------------------------------------------------------------- read, with a grid
Write-Host ""
Write-Host "read -- the collision grid (drelayMapGrid)"
# The producer's contract: 128-byte header + 128x128 cells, double-written under `seq`. This
# fixture is one window centred on the player, with a single wall cell. The host must copy it
# into a CollisionWindow and `Walkable` must agree with the bytes: the player's cell open, the
# wall's cell closed. That is the host half of the wire-to-grid claim; the probe's half is
# pinned by Test-StateProbe.ps1's fabricated Tiles stream.
$gmMap = $null
$stateMap3 = $null
try {
    $stateMap3 = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayState', 4096)
    $state3 = $stateMap3.CreateViewAccessor()
    $state3.Write(0, [uint32]0x44525354)
    $state3.Write(4, [uint32]1)
    $state3.Write(8, [uint32]$PID)
    $state3.Write(16, [long]600)
    Write-F32 $state3 56 12.5
    Write-F32 $state3 60 -3.25
    $state3.Write(64, [uint32]901)
    $state3.Write(80, [uint32]420)
    $state3.Write(84, [uint32]500)
    $state3.Write(216, [int]1)

    $gmMap = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('drelayMapGrid', 128 + 128 * 128)
    $gm = $gmMap.CreateViewAccessor()
    $gm.Write(0, [uint32]0x474D5244)    # DRMG
    $gm.Write(4, [uint32]1)
    $gm.Write(8, [uint32]$PID)
    $gm.Write(16, [long]2)              # seq even: a complete window
    $gm.Write(24, [long]4)              # publishes
    $gm.Write(32, [int]1)               # present
    $gm.Write(36, [int]128)             # width
    $gm.Write(40, [int]128)             # height
    $gm.Write(44, [int](-52))           # originX = (int)12.5 - 64
    $gm.Write(48, [int](-67))           # originY = (int)-3.25 - 64
    $gm.Write(52, [int]200)             # mapWidth
    $gm.Write(56, [int]200)             # mapHeight
    $gm.Write(60, [uint32]7)            # generation
    $gm.Write(64, [uint32]7)            # windowGeneration
    $gm.Write(72, [long]1)              # mapInfoFrames
    $gm.Write(80, [long]3)              # tileFrames
    $gm.Write(88, [long]0)              # tileRejected
    $gm.Write(96, [long]1)              # collisionCells
    $gm.Write(112, [int]4)              # windowChanges
    # One wall at world (20,10): window cell (20-(-52), 10-(-67)) = (72,77).
    $cells = New-Object byte[] 16384
    $cells[(77 * 128) + 72] = 5
    $gm.WriteArray(128, $cells, 0, 16384)

    $gr = Invoke-Host @('read')
    $grFile = Join-Path $ev 'read-grid.txt'
    Set-Content -LiteralPath $grFile -Value $gr.Text
    Write-Host $gr.Text
    Check 'read exits 0 with a mapgrid block' ($gr.Code -eq 0) "exit=$($gr.Code)"
    Check 'read decodes the grid header and origin' `
        ($gr.Text -match 'mapgrid' -and $gr.Text -match 'present\s+1\s+generation 7\s+windowGeneration 7' -and `
         $gr.Text -match 'map\s+200x200\s+window 128x128\s+origin \(-52,-67\)') ''
    Check 'the host copies the block into the solver s CollisionWindow' `
        ($gr.Text -match 'solver\s+Grid present\s+origin \(-52,-67\)\s+128x128') ''
    Check 'Walkable agrees with the fixture: the player cell is open' `
        ($gr.Text -match 'walkable\s+player \(12\.500,-3\.250\) = 1') ''
    Check 'Walkable agrees with the fixture: the wall cell is closed' `
        ($gr.Text -match 'wall\s+cell \(20,10\) value 5 walkable\(centre\) = 0') ''
    Check 'the planner runs on the grid (not NoGrid)' `
        ($gr.Text -match 'decision' -and $gr.Text -notmatch 'Grid = default') ''

    # The A/B's off position: the same binary with --no-grid must hand the solver default.
    $gx = Invoke-Host @('read', '--no-grid')
    Set-Content -LiteralPath (Join-Path $ev 'read-nogrid.txt') -Value $gx.Text
    Write-Host $gx.Text
    Check '--no-grid disables the block (the pre-grid A/B)' `
        ($gx.Code -eq 0 -and $gx.Text -match 'DISABLED \(--no-grid\)') ''
} finally {
    if ($gm) { $gm.Dispose() }
    if ($state3) { $state3.Dispose() }
    if ($gmMap) { $gmMap.Dispose() }
    if ($stateMap3) { $stateMap3.Dispose() }
}

if ($failed -eq 0) {
    Write-Host ""
    Write-Host "all DodgeHost checks PASS" -ForegroundColor Green
    exit 0
}
Write-Host ""
Write-Host "$failed check(s) FAILED; evidence kept at $ev" -ForegroundColor Red
exit 1
