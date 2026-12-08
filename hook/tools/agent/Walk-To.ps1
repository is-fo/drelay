# Walk-To.ps1 -- closed-loop waypoint walk over the drelayState shared block.
#
# The first real control loop on the native build: read the client's own Move
# position, compute a heading to a world point, command it, and watch the
# distance fall.  It is deliberately only a controller -- no pathfinding, no
# collision model -- so it proves the read -> decide -> write -> observe seam
# and nothing else.  If a wall is between the player and the target it reports
# "no progress" instead of grinding into the wall forever.
#
#   .\Walk-To.ps1 -X 125 -Y 123                 # walk to (125, 123) in the current world
#   .\Walk-To.ps1 -X 125 -Y 123 -Tolerance 0.5  # tighter arrival
#
# Requires DrelayState.dll injected with live=1 and discovery finished
# (DiscoverState = 2).  Every command is a command angle in radians; the probe
# holds a movement key while it is not moving on its own.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][double] $X,
    [Parameter(Mandatory = $true)][double] $Y,
    [double] $Tolerance = 0.75,
    [int] $TimeoutSeconds = 30,
    [int] $StuckMilliseconds = 3000,
    [int] $PollMilliseconds = 50
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.MemoryMappedFiles

function Read-F32 {
    param($View, [int] $Offset)
    # Works in Windows PowerShell 5.1 too; Int32BitsToSingle is .NET Core only.
    $bytes = [BitConverter]::GetBytes($View.ReadInt32($Offset))
    return [BitConverter]::ToSingle($bytes, 0)
}

function Write-F32 {
    param($View, [int] $Offset, [double] $Value)
    $bits = [BitConverter]::ToInt32([BitConverter]::GetBytes([single]$Value), 0)
    $View.Write($Offset, $bits)
}

try {
    $mmf = [System.IO.MemoryMappedFiles.MemoryMappedFile]::OpenExisting('drelayState')
    $v = $mmf.CreateViewAccessor()
} catch {
    throw "no drelayState shared block: is DrelayState.dll injected? ($($_.Exception.Message))"
}

$state = $v.ReadInt32(12)           # discoverState
if ($state -ne 2) {
    $v.Dispose(); $mmf.Dispose()
    throw "discovery is not finished (discoverState=$state); steering would write nothing"
}

$startX = Read-F32 $v 56
$startY = Read-F32 $v 60
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$lastX = $startX
$lastY = $startY
$lastProgress = 0
$commands = 0
$closest = [double]::MaxValue

try {
    while ($true) {
        $px = Read-F32 $v 56
        $py = Read-F32 $v 60
        $dx = $X - $px
        $dy = $Y - $py
        $dist = [Math]::Sqrt($dx * $dx + $dy * $dy)
        if ($dist -lt $closest) { $closest = $dist }
        if ($dist -le $Tolerance) { break }
        if ($sw.Elapsed.TotalSeconds -ge $TimeoutSeconds) { break }

        # A new heading every ~200 ms is enough: the sample rate of the state is
        # 5 Hz, and a faster loop only re-writes the same angle.
        $angle = [Math]::Atan2($dy, $dx)
        Write-F32 $v 188 $angle
        $v.Write(192, [int]1)
        $commands++
        Start-Sleep -Milliseconds $PollMilliseconds

        # Progress watchdog: if the observed position has not changed for N ms,
        # the target is behind a wall (or the client gated input).  Report it
        # instead of walking into the wall for the whole timeout.
        if ($commands % 8 -eq 0) {
            $moved = [Math]::Sqrt(($px - $lastX) * ($px - $lastX) + ($py - $lastY) * ($py - $lastY))
            if ($moved -gt 0.2) {
                $lastX = $px; $lastY = $py; $lastProgress = $sw.ElapsedMilliseconds
            } elseif (($sw.ElapsedMilliseconds - $lastProgress) -ge $StuckMilliseconds) {
                break
            }
        }
    }
} finally {
    $v.Write(192, [int]0)           # always release the key, even on error
    $sw.Stop()
    $v.Dispose(); $mmf.Dispose()
}

$endX = $px
$endY = $py
$endDist = [Math]::Sqrt(($X - $endX) * ($X - $endX) + ($Y - $endY) * ($Y - $endY))
$travelled = [Math]::Sqrt(($endX - $startX) * ($endX - $startX) + ($endY - $startY) * ($endY - $startY))
$verdict = if ($endDist -le $Tolerance) { 'ARRIVED' }
           elseif (($sw.ElapsedMilliseconds) -ge ($TimeoutSeconds * 1000)) { 'TIMEOUT' }
           else { 'STUCK' }

[pscustomobject]@{
    Target     = "({0:N2}, {1:N2})" -f $X, $Y
    From       = "({0:N2}, {1:N2})" -f $startX, $startY
    To         = "({0:N2}, {1:N2})" -f $endX, $endY
    Travelled  = [Math]::Round($travelled, 2)
    Distance   = [Math]::Round($endDist, 2)
    Closest    = [Math]::Round($closest, 2)
    Seconds    = [Math]::Round($sw.Elapsed.TotalSeconds, 2)
    Commands   = $commands
    Verdict    = $verdict
} | Format-List
