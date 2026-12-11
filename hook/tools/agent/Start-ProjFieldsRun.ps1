# Start-ProjFieldsRun.ps1 -- the live acceptance run for the 2026-12-10 projectile fields.
#
# WHAT IT ANSWERS.  The 2026-12-10 fix (docs/hook/aot/HANDOFF-20261210-PROJDESC.md) replaced
# the unreadable ProjDesc anchor with four fields read off the projectile node itself: the
# collision disc (+0x328), the damage (+0x510) and the HitsPlayer/PlayerOwned pair
# (+0x55E/+0x561).  Offline that is covered; the open question is whether the real client's
# nodes still decode, and whether the host then stops dodging the player's own shots.
#
# WHAT IT DOES.  Nothing new: `Start-DodgeRun.ps1` is the one-command live session, and this
# script runs it with `-ProjDump` for a bounded acceptance window and then reads the evidence
# it leaves behind.  The normal dodge run never exits; this runner exists only because the
# acceptance verdict has to be printed while the client is still injected, so it releases the
# command and stops the session after `-SessionSeconds` (default 900).
# It does NOT build (the probe DLL and DodgeHost must already be built) and does NOT run the
# offline suites.
#
#   1. Start-DodgeRun.ps1 -ProjDump: fresh probe ini (live/hook/capture/projmem/projfind
#      plus projdump=1), launch -> world -> inject, wait for the integrator hook, then
#      DodgeHost live until the window closes.
#   2. the verdict over the probe log: the three `projfield` discoveries, the last
#      `projmem state=` line, and which sensor the dodge log's decisions used.
#   3. while the client is still injected, a live `read --dump-threats` and `projread`, for
#      the host's own view of the field offsets and its `own-shots` coverage.
#
# THE OPERATOR'S PART.  Walk into a dungeon after the client reaches a world: the dodge
# starts as soon as the hook is live and takes the heading when there is something to dodge.
# FIRE at the enemies -- the player's own shots are the only negative class the ownership
# discovery has, so a run that never fires cannot prove the filter.  Stand in the open where
# shooters see you.
#
#   .\Start-ProjFieldsRun.ps1                        # launch, position, dodge 900 s
#   .\Start-ProjFieldsRun.ps1 -SessionSeconds 1200 -Tag projfields2
#   .\Start-ProjFieldsRun.ps1 -NoLaunch -ProbeLog <path to state.log>
#   .\Start-ProjFieldsRun.ps1 -NoVerify              # skip the live read after the run
#   .\Start-ProjFieldsRun.ps1 -GamePath "D:\Games\Darza's Dominion"
#
# The client is left running after the dodge, which is what makes the live read at the end
# meaningful.  Close it when you are done.
[CmdletBinding()]
param(
    [int] $SessionSeconds = 900,
    [string] $Tag = 'projfields',
    [ValidateSet('balanced', 'assist', 'evasive')]
    [string] $Preset = 'balanced',
    [double] $DiscMargin = 0.15,
    [string] $Rotation = 'auto',
    [string] $GamePath,
    [switch] $NoLaunch,
    # The probe log to judge, when the client you attached to was launched by another script.
    # Without it the newest `hook\obj\native\dodgerun-<Tag>-*` from this run is used.
    [string] $ProbeLog,
    [switch] $NoVerify
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$repo = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))
$probeDll = Join-Path $repo 'hook\tools\native\StateProbe\bin\DrelayState.dll'
$hostDll = Join-Path $repo 'hook\tools\DodgeHost\bin\Release\DodgeHost.dll'
$hostExe = Join-Path $repo 'hook\tools\DodgeHost\bin\Release\DodgeHost.exe'
$startDodge = Join-Path $here 'Start-DodgeRun.ps1'
$nativeObj = Join-Path $repo 'hook\obj\native'

# ------------------------------------------------------------------------- preflight, no builds
if (-not (Test-Path -LiteralPath $startDodge)) { throw "Start-DodgeRun.ps1 is missing: $startDodge" }
if (-not (Test-Path -LiteralPath $probeDll)) {
    throw ("the probe DLL is not built: {0}`n  build it with: .\hook\tools\native\StateProbe\build.ps1" -f $probeDll)
}
if (-not (Test-Path -LiteralPath $hostDll)) {
    throw ("DodgeHost is not built: {0}`n  build it with: dotnet build -c Release .\hook\tools\DodgeHost" -f $hostDll)
}

# ------------------------------------------------------------------------- the live session
# The normal launcher never exits, so this acceptance runner starts it in a child shell and
# closes the window itself: after `-SessionSeconds` it releases `cmdSteer`, stops the child
# tree, and only then prints the verdict (which needs the client still injected).
$pwsh = (Get-Process -Id $PID).Path
$dodgeLive = Join-Path $here 'Dodge-Live.ps1'
$argList = @(
    '-NoProfile',
    '-File', ('"{0}"' -f $startDodge),
    '-Tag', ('"{0}"' -f $Tag),
    '-Preset', $Preset,
    '-DiscMargin', "$DiscMargin",
    '-Rotation', $Rotation,
    '-ProjDump'
)
if ($GamePath) { $argList += @('-GamePath', ('"{0}"' -f $GamePath)) }
if ($NoLaunch) { $argList += '-NoLaunch' }

$started = (Get-Date).AddSeconds(-2)
$session = Start-Process -FilePath $pwsh -ArgumentList $argList -PassThru -NoNewWindow
Write-Host "session pid=$($session.Id); running for up to $SessionSeconds s..."
$deadline = (Get-Date).AddSeconds($SessionSeconds)
while ((Get-Date) -lt $deadline -and -not $session.HasExited) {
    Start-Sleep -Seconds 1
}
$forcedStop = $false
if (-not $session.HasExited) {
    Write-Host "releasing cmdSteer and closing the session..."
    & $dodgeLive -Stop
    Start-Sleep -Seconds 1
    & taskkill.exe /PID $session.Id /T /F 2>$null | Out-Null
    $forcedStop = $true
}
try { $session.WaitForExit() } catch { }
$code = if ($forcedStop) { 0 } elseif ($session.HasExited) { $session.ExitCode } else { 1 }

# ------------------------------------------------------------------------- find the evidence
function Get-NewestDir {
    param([string] $Path, [string] $Filter, [datetime] $Since)
    return Get-ChildItem -LiteralPath $Path -Directory -Filter $Filter -ErrorAction SilentlyContinue |
           Where-Object { $_.LastWriteTime -ge $Since } |
           Sort-Object LastWriteTime -Descending |
           Select-Object -First 1
}

if (-not $ProbeLog) {
    $probeDir = Get-NewestDir -Path $nativeObj -Filter "dodgerun-$Tag-*" -Since $started
    if ($probeDir) { $ProbeLog = Join-Path $probeDir.FullName 'state.log' }
}
$dodgeDir = Get-NewestDir -Path $nativeObj -Filter "$Tag-*" -Since $started
$dodgeLog = $null
if ($dodgeDir) { $dodgeLog = Join-Path $dodgeDir.FullName 'dodge.log' }

# ------------------------------------------------------------------------- probe log checks
$probeLines = @()
if ($ProbeLog -and (Test-Path -LiteralPath $ProbeLog)) {
    $probeLines = Get-Content -LiteralPath $ProbeLog -ErrorAction SilentlyContinue
}

function Get-FirstLine {
    param([string[]] $Lines, [string] $Pattern)
    $hit = $Lines | Select-String -Pattern $Pattern | Select-Object -First 1
    if ($hit) { return $hit.Line }
    return $null
}

$radiusLine = Get-FirstLine -Lines $probeLines -Pattern 'projfield radius='
$damageLine = Get-FirstLine -Lines $probeLines -Pattern 'projfield damage='
$ownerLine  = Get-FirstLine -Lines $probeLines -Pattern 'projfield owner '
$lastState  = $probeLines | Select-String -Pattern '^projmem state=' | Select-Object -Last 1
if ($lastState) { $lastState = $lastState.Line } else { $lastState = $null }

$pm = @{ state = '-'; count = '-'; rad = 0; dmg = 0; owner = 0; ownknown = 0
         hits = '-'; own = '-'; dmgoff = '-'; radiusoff = '-' }
if ($lastState -match 'projmem state=(\d+).*?count=(\d+).*?rad=(\d+) dmg=(\d+) owner=(\d+) ownknown=(\d+) hits=0x([0-9a-fA-F]+) own=0x([0-9a-fA-F]+) dmgoff=0x([0-9a-fA-F]+) radiusoff=0x([0-9a-fA-F]+)') {
    $pm.state = $Matches[1]
    $pm.count = [int]$Matches[2]
    $pm.rad = [int]$Matches[3]
    $pm.dmg = [int]$Matches[4]
    $pm.owner = [int]$Matches[5]
    $pm.ownknown = [int]$Matches[6]
    $pm.hits = '0x' + $Matches[7]
    $pm.own = '0x' + $Matches[8]
    $pm.dmgoff = '0x' + $Matches[9]
    $pm.radiusoff = '0x' + $Matches[10]
}

# ------------------------------------------------------------------------- dodge log checks
$dodgeLines = @()
if ($dodgeLog -and (Test-Path -LiteralPath $dodgeLog)) {
    $dodgeLines = Get-Content -LiteralPath $dodgeLog -ErrorAction SilentlyContinue
}
$decisions = @($dodgeLines | Select-String -Pattern '^dodge frame=').Count
$srcMem = @($dodgeLines | Select-String -Pattern ' src=M ').Count
$srcRing = @($dodgeLines | Select-String -Pattern ' src=R ').Count
$srcNone = @($dodgeLines | Select-String -Pattern ' src=N ').Count
$hitLines = @($dodgeLines | Select-String -Pattern '^hit ').Count

$actions = @{}
foreach ($line in $dodgeLines) {
    if ($line -match ' action=(\w+)') {
        $name = $Matches[1]
        if ($actions.ContainsKey($name)) { $actions[$name]++ } else { $actions[$name] = 1 }
    }
}
$actionText = ($actions.GetEnumerator() | Sort-Object Name |
               ForEach-Object { "$($_.Key)=$($_.Value)" }) -join ' '

# ------------------------------------------------------------------------- the live read
# The point of this half: the probe log says the WALK adopted the fields; only the host's own
# read says the CONSUMER is being fed them (coverage radius/damage/own-shots).  It needs the
# client still injected, which Start-DodgeRun leaves in place on purpose.
$readOut = @()
$projOut = @()
if (-not $NoVerify) {
    $dotnet = Get-Command dotnet -ErrorAction SilentlyContinue
    if ($dotnet) {
        $program = $dotnet.Source
        $prefix = @($hostDll)
    } elseif (Test-Path -LiteralPath $hostExe) {
        $program = $hostExe
        $prefix = @()
    } else {
        $program = $null
        $prefix = @()
    }
    if ($program) {
        $readOut = & $program @prefix read --dump-threats 2>&1
        $projOut = & $program @prefix projread 2>&1
    }
}

$readFields = $null
$coverBullets = 0
$coverRadius = 0
$coverDamage = 0
$coverOwn = 0
foreach ($line in $readOut) {
    $text = "$line"
    if ($text -match '^\s+fields\s+version (\d+)') { $readFields = $text.Trim() }
    if ($text -match 'coverage\s+(\d+) bullets\s+radius (\d+)\s+damage (\d+)\s+own-shots (\d+)') {
        $coverBullets = [int]$Matches[1]
        $coverRadius = [int]$Matches[2]
        $coverDamage = [int]$Matches[3]
        $coverOwn = [int]$Matches[4]
    }
}

# ------------------------------------------------------------------------- report
function Write-Row {
    param([string] $State, [string] $Name, [string] $Detail)
    $color = 'Yellow'
    if ($State -eq 'PASS') { $color = 'Green' }
    if ($State -eq 'FAIL') { $color = 'Red' }
    Write-Host ('  {0,-5} {1}' -f $State, $Name) -ForegroundColor $color
    if ($Detail) { Write-Host "        $Detail" -ForegroundColor DarkGray }
}

Write-Host ""
Write-Host "============= PROJ FIELDS VERDICT ============="
Write-Host "dodge host exit : $code"
Write-Host "probe log       : $(if ($ProbeLog) { $ProbeLog } else { 'not found (did injection happen?)' })"
Write-Host "dodge log       : $(if ($dodgeLog) { $dodgeLog } else { 'not found' })"
Write-Host ""

Write-Host "walk (probe log)"
if ($radiusLine) { Write-Row 'PASS' 'disc   (projfield radius)' $radiusLine } else { Write-Row 'FAIL' 'disc   (projfield radius)' 'no line: the repeated-size relation did not confirm (handoff branch 1)' }
if ($damageLine) { Write-Row 'PASS' 'damage (projfield damage)' $damageLine } else { Write-Row 'FAIL' 'damage (projfield damage)' 'no line: the node does not carry the spawn dmg (handoff branch 3)' }
if ($ownerLine)  { Write-Row 'PASS' 'owner  (projfield owner)'  $ownerLine }  else { Write-Row 'FAIL' 'owner  (projfield owner)'  'no line: the player never fired, or the pair never voted (handoff branch 4)' }
if ($lastState) {
    Write-Host ("        projmem state={0} count={1} rad={2} dmg={3} owner={4} ownknown={5} hits={6} own={7} dmgoff={8} radiusoff={9}" -f `
        $pm.state, $pm.count, $pm.rad, $pm.dmg, $pm.owner, $pm.ownknown, $pm.hits, $pm.own, $pm.dmgoff, $pm.radiusoff) -ForegroundColor DarkGray
} else {
    Write-Host '        no "projmem state=" line in the probe log' -ForegroundColor DarkGray
}
Write-Host ""

Write-Host "dodge (dodge.log)"
if ($decisions -eq 0) {
    Write-Row 'FAIL' 'decisions' 'the host wrote no decision: it exited before the loop (see the exit code)'
} else {
    $memState = 'PASS'
    $memNote = "$srcMem of $decisions decisions used the memory sensor; ring=$srcRing none=$srcNone"
    if ($srcMem -eq 0) {
        $memState = 'FAIL'
        $memNote = "every decision used the wire fallback (src=R $srcRing): the walk never armed"
    }
    Write-Row $memState 'memory sensor used' $memNote
    Write-Host "        actions: $actionText" -ForegroundColor DarkGray
    Write-Host "        hits: $hitLines" -ForegroundColor DarkGray
}
Write-Host ""

if (-not $NoVerify) {
    Write-Host "host read (live, while the client is still injected)"
    if ($readFields) {
        if ($readFields -match 'hits 0x0\s+owned 0x0\s+damage 0x0\s+radius 0x0') {
            Write-Row 'FAIL' 'field offsets published' $readFields
        } else {
            Write-Row 'PASS' 'field offsets published' $readFields
        }
    } else {
        Write-Row 'WARN' 'field offsets published' 'no fields line: block version 1, or the host could not read drelayProjMem'
    }
    if ($coverBullets -gt 0) {
        $coverState = 'WARN'
        if ($coverRadius -gt 0 -and $coverDamage -gt 0) { $coverState = 'PASS' }
        Write-Row $coverState 'consumer coverage' ("{0} bullets: radius {1}, damage {2}, own-shots {3}" -f $coverBullets, $coverRadius, $coverDamage, $coverOwn)
        if ($coverOwn -eq 0) { Write-Host "        own-shots 0: no player shot was live at the read; fire at the enemies during the run" -ForegroundColor DarkGray }
        if ($coverRadius -eq 0) { Write-Host "        radius 0: the host is still on --bullet-radius" -ForegroundColor DarkGray }
    } else {
        Write-Row 'WARN' 'consumer coverage' 'no live bullets at the read (back in the Nexus, or the fight ended)'
    }
    if ($projOut.Count -gt 0) {
        Write-Host ""
        Write-Host "live records (projread; capped at 25 lines)"
        $shown = 0
        foreach ($line in $projOut) {
            Write-Host "  $line"
            $shown++
            if ($shown -ge 25) { Write-Host "  ..."; break }
        }
    }
    Write-Host ""
}

# ------------------------------------------------------------------------- what to read next
Write-Host "acceptance text: docs/hook/aot/HANDOFF-20261210-PROJDESC.md section 5"
Write-Host "  PASS needs: the three projfield lines; projmem rad/dmg/owner/ownknown > 0;"
Write-Host "  src=M decisions; and coverage own-shots > 0 with the player firing."
Write-Host ""
exit $code
