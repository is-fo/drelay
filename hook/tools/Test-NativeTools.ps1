# Test-NativeTools.ps1 -- does the native workbench still answer, on this image?
#
# WHY THIS EXISTS
# ---------------
# `hook/tools/native/` is the instrument every native spike reads through.  An
# instrument that quietly stops working is worse than no instrument: it turns "I
# could not find it" into "it is not there".  So the facts the plan's §1 records
# are pinned here, one check each, and the build they were measured on is pinned
# by hash -- the same shape as `known-build.json`, but derived rather than
# compared (§3.3 of PLAN-NATIVE-HOOK.md).
#
# Against a *different* image the pinned checks are reported as DIFFERENT BUILD and
# skipped, never failed: this script proves the tools work, not that the game has
# not been updated.  `nmap info` is what to run on a new build.
#
# USAGE
#   .\Test-NativeTools.ps1                 # the installed image
#   .\Test-NativeTools.ps1 -Image PATH     # another one
#   .\Test-NativeTools.ps1 -Rebuild        # force a fresh cross-reference scan
#
# Exit codes: 0 = every check passed (or was named as not-run), 1 = a check failed,
# 2 = a tool could not be run at all.
[CmdletBinding()]
param(
    [string] $Image,
    [string] $Sha256 = '',
    [switch] $Rebuild
)

$ErrorActionPreference = 'Stop'
$failed = 0
$skipped = 0

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$native = Join-Path $here 'native'
$record = Join-Path (Split-Path -Parent $here) 'known-build-aot.json'
. (Join-Path $here 'Find-GamePath.ps1')

# No -Image: the installed client, discovered the same way the launcher scripts find it.
# A machine with no game still ends as NOT RUN rather than as a failed check.
if (-not $Image) {
    try {
        $Image = (Resolve-DarzaGamePath).Executable
    } catch {
        Write-Host $_.Exception.Message
        Write-Host "  NOT RUN: every check needs the image; pass -Image PATH"
        exit 0
    }
}

function Check {
    param([string] $Name, [bool] $Ok, [string] $Detail = '')
    $colour = if ($Ok) { 'Green' } else { 'Red' }
    $word = if ($Ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("  {0,-56} {1}  {2}" -f $Name, $word, $Detail) -ForegroundColor $colour
    if (-not $Ok) { $script:failed++ }
}

function Skip {
    param([string] $Name, [string] $Detail)
    Write-Host ("  {0,-56} SKIP  {1}" -f $Name, $Detail) -ForegroundColor DarkYellow
    $script:skipped++
}

# -------------------------------------------------------------------------- setup
if (-not (Test-Path -LiteralPath $Image)) {
    Write-Host "the game image is not installed at $Image"
    Write-Host "  NOT RUN: every check needs the image; pass -Image PATH"
    exit 0
}
$env:DRELAY_GAME = $Image

$python = (Get-Command python -ErrorAction SilentlyContinue)
if (-not $python) {
    Write-Host "python is not on PATH"
    exit 2
}
$script:Python = $python.Source

function Run-Tool {
    param([string] $Tool, [string[]] $Arguments)
    # A tool that *refuses* writes to stderr, and this script runs with
    # $ErrorActionPreference = 'Stop', under which PowerShell turns a native
    # command's stderr into a terminating error.  The refusal is the result the
    # caller wants to inspect, so this function owns the error preference.
    $ErrorActionPreference = 'Continue'
    $out = & $script:Python (Join-Path $native $Tool) @Arguments 2>&1
    $code = $LASTEXITCODE
    return [pscustomobject]@{ Code = $code; Lines = @($out); Text = ($out -join "`n") }
}

$actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $Image).Hash.ToLower()
$size = (Get-Item -LiteralPath $Image).Length
$pinned = $null
if (Test-Path -LiteralPath $record) {
    $pinned = Get-Content -LiteralPath $record -Raw | ConvertFrom-Json
}
$sameBuild = $false
if ($Sha256) { $sameBuild = ($actual -eq $Sha256.ToLower()) }
elseif ($pinned -and $pinned.image.sha256) { $sameBuild = ($actual -eq $pinned.image.sha256) }

Write-Host ""
Write-Host "image   $Image"
Write-Host "sha256  $actual  ($size bytes)"
if ($sameBuild) { Write-Host "build   the pinned one" -ForegroundColor Green }
else { Write-Host "build   NOT the pinned one -- pinned numbers are skipped, not failed" -ForegroundColor DarkYellow }
Write-Host ""

# The pinned numbers live in the record, not in this script: a re-pin of a new build
# then updates exactly one file, and a check cannot drift away from what was measured.
function Pinned-Value {
    param([string] $Section, [string] $Name)
    if (-not $pinned) { return $null }
    $s = $pinned.PSObject.Properties[$Section]
    if (-not $s -or -not $s.Value) { return $null }
    $v = $s.Value.PSObject.Properties[$Name]
    if (-not $v -or $null -eq $v.Value) { return $null }
    return $v.Value
}
$pinFunctions = Pinned-Value 'facts' 'runtime_functions'
$pinMedian = Pinned-Value 'facts' 'median_function_bytes'
$pinExports = Pinned-Value 'facts' 'exports'
$pinTypes = Pinned-Value 'metadata' 'types'
$pinScopes = Pinned-Value 'metadata' 'scopes'
$pinTypeMap = Pinned-Value 'metadata' 'typemap_bytes'
$pinGameTypes = Pinned-Value 'metadata' 'darzasdominion_types'

function Check-Pinned {
    param([string] $Name, [bool] $Ok, $Pinned, [string] $Detail = '')
    if (-not $Pinned) { Skip $Name 'the record has no pinned value'; return }
    Check ("$Name is the pinned $Pinned") $Ok $Detail
}

# --------------------------------------------------------------- 1. pemap / §1
$info = Run-Tool 'nmap.py' @('info', '--json', (Join-Path $env:TEMP 'nmap-info.json'))
if ($info.Code -ne 0) {
    Write-Host $info.Text
    Write-Host "nmap info failed" -ForegroundColor Red
    exit 2
}
$facts = Get-Content -LiteralPath (Join-Path $env:TEMP 'nmap-info.json') -Raw | ConvertFrom-Json

Check 'the image parses as PE32+ / x64' ($facts.pe32plus -and $facts.machine -eq 0x8664)
Check 'no CLR header (data directory 14 is 0/0)' ($facts.dirs[14].rva -eq 0 -and $facts.dirs[14].size -eq 0)
Check 'a .pdata function inventory exists' ($facts.functions -gt 100000) ("$($facts.functions) entries")

$functions = [int]$facts.functions
if ($sameBuild) {
    Check-Pinned 'function count' ($functions -eq [int]$pinFunctions) $pinFunctions "$functions"
} else {
    Skip 'function count' 'different build'
}

$hist = Run-Tool 'nmap.py' @('size-hist')
$median = 0
foreach ($l in $hist.Lines) {
    if ($l -match '^median\s+(\d+)') { $median = [int]$Matches[1] }
}
Check 'the size histogram reports a median' ($median -gt 0) ("median $median bytes")
if ($sameBuild) {
    Check-Pinned 'median function size' ($median -eq [int]$pinMedian) $pinMedian "$median"
} else {
    Skip 'median function size' "different build"
}

$exports = Run-Tool 'nmap.py' @('exports')
Check 'the export table has Brotli* and DotNetRuntimeDebugHeader' (
    ($exports.Text -match 'BrotliDecoderDecompress') -and
    ($exports.Text -match 'DotNetRuntimeDebugHeader'))
if ($sameBuild) {
    Check-Pinned 'export count' (@($exports.Lines).Count -eq [int]$pinExports) $pinExports "$(@($exports.Lines).Count)"
} else {
    Skip 'export count' "different build"
}

$imports = Run-Tool 'nmap.py' @('imports')
$has = {
    param($dll, $name)
    ($imports.Lines | Where-Object { $_ -match [regex]::Escape($name) }).Count -gt 0
}
Check 'KERNEL32!QueryPerformanceCounter is imported' (& $has 'KERNEL32' 'QueryPerformanceCounter')
Check 'WS2_32!WSASend and WSARecv are imported' ((& $has 'WS2_32' 'WSASend') -and (& $has 'WS2_32' 'WSARecv'))
Check 'GetCursorPos is NOT imported by the exe (it is mgruntime''s)' (-not (& $has 'USER32' 'GetCursorPos'))

# ------------------------------------------------------------- 2. the call graph
# The QPC import slot and its P/Invoke wrapper MOVE on every game update, so they
# are DERIVED from the image instead of pinned: `qpc-wrapper` finds the slot in the
# import table, the functions that reference it, and the call-only short one that
# loads the returned value.  This is the same derivation Gate 1's `callbackrva` and
# the N1 probe's `frame` anchor describe, so a broken derivation fails here, offline,
# instead of inside a live run.
$qpc = Run-Tool 'nmap.py' @('qpc-wrapper')
Check 'the QPC import slot is found and referenced' (
    ($qpc.Text -match 'qpc slot 0x[0-9a-f]+') -and ($qpc.Text -match '[1-9]\d* reference'))
$wrapper = $null
if ($qpc.Text -match '(?m)^\s+wrapper\s+0x([0-9a-f]+)') { $wrapper = $Matches[1] }
Check 'a call-only P/Invoke wrapper for it is found' ($null -ne $wrapper) $(if ($wrapper) { "0x$wrapper" } else { 'none' })
$retAddr = $null
if ($qpc.Text -match '(?m)^\s+return\s+0x([0-9a-f]+)') { $retAddr = $Matches[1] }
Check 'the wrapper names the instruction after its import call' ($null -ne $retAddr) $(if ($retAddr) { "0x$retAddr" } else { 'none' })
$dis = $null
if ($wrapper) { $dis = Run-Tool 'xscan.py' @('disasm', "0x$wrapper") }
if ($dis) {
    Check 'disassembling that wrapper names the import it calls' ($dis.Text -match 'import KERNEL32!QueryPerformanceCounter')
    if ($retAddr) {
        Check 'the return address lands on a mov (the value load)' ($dis.Text -match ('(?m)^0?' + $retAddr + '\s+mov'))
    } else {
        Check 'the return address lands on a mov (the value load)' $false 'no return address derived'
    }
} else {
    Check 'disassembling that wrapper names the import it calls' $false 'no wrapper derived'
    Check 'the return address lands on a mov (the value load)' $false 'no wrapper derived'
}

$entry = [int]$facts.entry_rva
$callees = Run-Tool 'xscan.py' @('callees', ('0x{0:x}' -f $entry))
Check 'the entry point reports a direct callee' ($callees.Text -match 'calls [1-9]\d* distinct')
$first = $null
foreach ($l in $callees.Lines) {
    if ($l -match '^\s+0x([0-9a-f]+)') { $first = $Matches[0].Trim(); break }
}
if ($first) {
    $callers = Run-Tool 'xscan.py' @('callers', $first)
    # `callers` prints the *containing function* of each call site, so the entry
    # point must appear as a caller line rather than as a call-site address.
    $callerLine = '(?m)^\s+0x{0:x}\s+\(from' -f $entry
    Check 'that callee names its caller back' ($callers.Text -match $callerLine)
} else {
    Check 'that callee names its caller back' $false 'no callee parsed'
}

$blocks = Run-Tool 'xscan.py' @('blocks', ('0x{0:x}' -f $entry))
Check 'basic blocks are reported for the entry point' ($blocks.Text -match 'basic block')

# --------------------------------------------------------------------- 3. words
$census = Run-Tool 'census.py' @('strings')
Check 'the string census runs and counts runs' ($census.Text -match 'ascii runs\s+(\d+)')
$find = Run-Tool 'census.py' @('find', 'EnableAimbot', '--context', '0')
Check 'EnableAimbot is present exactly once, in .rdata' (
    ($find.Text -match 'ascii rva=0x[0-9a-f]+ .*\.rdata') -and ($find.Text -match 'ascii: 1 hit'))

# ------------------------------------------------------------------ 4. metadata
$metaScan = Run-Tool 'meta.py' @('scan', '--min-run', '100')
$chains = 0
foreach ($l in $metaScan.Lines) {
    if ($l -match '(\d+) name chain\(s\)') { $chains = [int]$Matches[1] }
}
Check 'the metadata name chains are found' ($chains -ge 8) ("$chains chains")
# The settings heap is identified by CONTENT -- setting names, which the obfuscator
# leaves readable -- not by one build's address, which moves on every update.
Check 'a chain carries the setting names (the settings heap)' ($metaScan.Text -match 'DrawShadows')

$lookup = Run-Tool 'meta.py' @('lookup', 'Prefs', 'Player')
Check 'the name-heap walker finds no Prefs/Player chain member' (
    ($lookup.Text -match 'Prefs\s+chain: 0') -and ($lookup.Text -match 'Player\s+chain: 0'))

# ------------------------------------------------------- 4b. the metadata blob
# The container, not the heap: `metablob.py` parses section 313 of the ReadyToRun
# header.  This is where the game's own type graph turned out to be -- with
# obfuscated names, but with every field in declaration order.
$aot = Run-Tool 'metablob.py' @('info')
Check 'the ReadyToRun header is found (version 16 = .NET 10)' ($aot.Text -match 'version 16\.0')
Check 'the EmbeddedMetadata section is located in .rdata' ($aot.Text -match 'blob\s+rva=0x[0-9a-f]+\s+\d+ bytes in \.rdata')
$nscopes = 0
foreach ($l in $aot.Lines) {
    if ($l -match '^scopes\s+(\d+):') { $nscopes = [int]$Matches[1] }
}
Check 'the scope table names the game assemblies' (
    ($aot.Text -match 'DarzaCore') -and ($aot.Text -match 'DarzasDominion') -and ($aot.Text -match 'MonoGame\.Framework'))

$jsonPath = Join-Path $env:TEMP 'aot-types.json'
$types = Run-Tool 'metablob.py' @('types', '--json', $jsonPath, '--limit', '0')
$typeRows = $null
if (Test-Path -LiteralPath $jsonPath) {
    $typeRows = Get-Content -LiteralPath $jsonPath -Raw | ConvertFrom-Json
}
$ntypes = if ($typeRows) { @($typeRows).Count } else { 0 }
Check 'the type graph parses' ($ntypes -gt 1000) ("$ntypes types")
if ($sameBuild) {
    Check-Pinned 'type count' ($ntypes -eq [int]$pinTypes) $pinTypes "$ntypes"
    Check-Pinned 'scope count' ($nscopes -eq [int]$pinScopes) $pinScopes "$nscopes"
} else {
    Skip 'type count' 'different build'
    Skip 'scope count' 'different build'
}

$world = Run-Tool 'metablob.py' @('find', 'World', 'Prefs')
Check 'World and Prefs are ABSENT from the metadata (the names were obfuscated)' (
    ($world.Text -match 'World\s+ABSENT') -and ($world.Text -match 'Prefs\s+ABSENT'))

# --------------------------------------------- 4c. the other ReadyToRun sections
# `metablob.py` reads section 313.  The rest of the header is where a question like
# "is there a method map in this image?" has to be answered from the artifact: 301
# is the TypeMap, 309 the FieldAccessMap, 306 the InvokeMap, and 327 the only
# RVA -> method-token table (never a token -> RVA one).
$rtr = Run-Tool 'rtrsections.py' @()
Check 'the ReadyToRun header lists all its sections' ($rtr.Code -eq 0 -and $rtr.Text -match 'entries of \d+ bytes')
Check 'section 313 EmbeddedMetadata is named and sized' ($rtr.Text -match '(?m)^313\s+13\s+EmbeddedMetadata\s+\d+')
$typeMapSize = 0
if ($rtr.Text -match '(?m)^301\s+1\s+TypeMap\s+(\d+)') { $typeMapSize = [int]$Matches[1] }
Check 'section 301 is the TypeMap, not a method map' ($typeMapSize -gt 0) ("$typeMapSize bytes")
Check 'the FieldAccessMap is present' ($rtr.Text -match '(?m)^309\s+9\s+FieldAccessMap\s+(\d+)')
Check 'the RVA->method-token map is present' ($rtr.Text -match '(?m)^327\s+27\s+BlobIdStackTraceMethodRvaToTokenMapping\s+(\d+)')
if ($sameBuild -and $typeMapSize) {
    Check-Pinned 'the TypeMap size' ($typeMapSize -eq [int]$pinTypeMap) $pinTypeMap "$typeMapSize"
} else {
    Skip 'the TypeMap size' 'different build'
}

# ------------------------------------------------------- 5b. the game's own types
$pc = @{}
foreach ($row in $typeRows) {
    if ($pc.ContainsKey($row.scope)) { $pc[$row.scope]++ } else { $pc[$row.scope] = 1 }
}
$game = if ($pc.ContainsKey('DarzasDominion')) { $pc['DarzasDominion'] } else { 0 }
Check 'the game assemblies carry their types, not just the framework' ($game -gt 500) ("DarzasDominion=$game")
if ($sameBuild) {
    Check-Pinned 'DarzasDominion types' ($game -eq [int]$pinGameTypes) $pinGameTypes "$game"
} else {
    Skip 'DarzasDominion types' 'different build'
}

# ------------------------------------------------------------------ 5. refusals
$bad = Run-Tool 'xscan.py' @('at', '0xffffffff')
Check 'an address outside the image is refused, not answered' ($bad.Code -ne 0)

# ----------------------------------------------------------------------- verdict
Write-Host ""
if ($failed -eq 0) {
    Write-Host "PASS  $($skipped) skipped, 0 failed" -ForegroundColor Green
    exit 0
}
Write-Host "FAIL  $failed failed, $skipped skipped" -ForegroundColor Red
exit 1
