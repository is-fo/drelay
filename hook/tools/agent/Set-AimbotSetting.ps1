# Set-AimbotSetting.ps1 -- read or write `Prefs.enable_aimbot` in the client's own
# settings store, without touching the running process.
#
# WHY THIS EXISTS.  The client ships the whole aimbot; `AimbotSystem.FindTarget`
# is gated by `Prefs.enable_aimbot` (`AimbotSystem.cs:187`) and `Player.Shoot`
# reads the same flag before it uses the selected target (`Player.cs:2970`).  The
# flag is backed by `GameSettings`, i.e. the options-menu store, and it is loaded
# from disk at startup (`DarzaWindow` ctor -> `GameSettings.Load`).  Writing it
# here is the documented, pre-launch version of what the legacy JIT module had to
# arm from inside the game's own thread: no code patch, no concurrent dictionary
# write, no ordering race with the loader.
#
# The store's format is the 5.8.2 `GameSettings` one (`GameSettings.cs`):
#
#   int32 count, then per entry: i32 keyLen, key (ASCII), i32 dataLen, data
#   data = [type byte][value]:  2 = bool (1 byte), 1 = int (4), 3 = float (4),
#                               0 = string (n bytes)
#   every byte in the file is the stored byte + 1 (mod 256); the decoder is -1.
#   (Measured, not inferred: the file carries bytes up to 0xFF, which rules out the
#   177-bounded form the obfuscated decompile appears to describe.)
#
# This script decodes that, shows the keys it can see, and can flip exactly one
# of them.  It refuses while a client is running: the game holds the store in
# memory and rewrites the file on exit, so a write now would be lost (and the
# `.bak` would look like it had worked).
#
#   .\Set-AimbotSetting.ps1                 # report only (exit 0 even if OFF)
#   .\Set-AimbotSetting.ps1 -Enable         # turn the in-game aimbot on
#   .\Set-AimbotSetting.ps1 -Disable        # and back off
#   .\Set-AimbotSetting.ps1 -Path <settings.dat> -ShowAll
#
# Exit codes: 0 ok/clean report, 1 refused or failed, 2 the store was not found.
[CmdletBinding()]
param(
    [string] $Path,
    [switch] $Enable,
    [switch] $Disable,
    [switch] $ShowAll,
    [switch] $Force
)

$ErrorActionPreference = 'Stop'
if ($Enable -and $Disable) { Write-Host "-Enable and -Disable are exclusive" -ForegroundColor Red; exit 1 }
$writing = [bool]($Enable -or $Disable)
if ($writing -and -not $Path)
{
    $running = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue)
    if ($running.Count -gt 0 -and -not $Force)
    {
        Write-Host ("refused: the client is running (pid {0}); it rewrites settings.dat on exit. " +
                    "Close it and run again (-Force only for a deliberate test)." -f $running[0].Id) -ForegroundColor Red
        exit 1
    }
}

if (-not $Path)
{
    $Path = Join-Path $env:LOCALAPPDATA 'RippleStudio\Darza\settings.dat'
}
if (-not (Test-Path -LiteralPath $Path))
{
    Write-Host "not found: $Path" -ForegroundColor Red
    exit 2
}
$Path = (Resolve-Path -LiteralPath $Path).Path

function Convert-FromStore {
    param([byte[]] $Raw)
    $out = [byte[]]::new($Raw.Length)
    for ($i = 0; $i -lt $Raw.Length; $i++)
    {
        # Stored byte = value + 1 (mod 256); the decoder is the inverse rotation.
        $out[$i] = [byte](($Raw[$i] - 1) -band 0xFF)
    }
    return $out
}

function Convert-ToStore {
    param([byte[]] $Plain)
    $out = [byte[]]::new($Plain.Length)
    for ($i = 0; $i -lt $Plain.Length; $i++)
    {
        $out[$i] = [byte](($Plain[$i] + 1) -band 0xFF)
    }
    return $out
}

function Read-Store {
    param([byte[]] $Plain)
    $count = [BitConverter]::ToInt32($Plain, 0)
    $off = 4
    $entries = New-Object System.Collections.ArrayList
    for ($i = 0; $i -lt $count; $i++)
    {
        if ($off + 4 -gt $Plain.Length) { throw "truncated at entry $i (keylen)" }
        $kl = [BitConverter]::ToInt32($Plain, $off); $off += 4
        if ($kl -lt 0 -or $kl -gt 512 -or $off + $kl -gt $Plain.Length) { throw "bad key length $kl at entry $i" }
        $key = [Text.Encoding]::UTF8.GetString($Plain, $off, $kl); $off += $kl
        if ($off + 4 -gt $Plain.Length) { throw "truncated at entry $i ($key)" }
        $dl = [BitConverter]::ToInt32($Plain, $off); $off += 4
        if ($dl -lt 1 -or $dl -gt 65536 -or $off + $dl -gt $Plain.Length) { throw "bad data length $dl for '$key'" }
        $data = [byte[]]::new($dl)
        [Array]::Copy($Plain, $off, $data, 0, $dl)
        $off += $dl
        $type = $data[0]
        $val = $null
        switch ($type)
        {
            2 { if ($dl -ge 2) { $val = [bool]$data[1] } }
            1 { if ($dl -ge 5) { $val = [BitConverter]::ToInt32($data, 1) } }
            3 { if ($dl -ge 5) { $val = [BitConverter]::ToSingle($data, 1) } }
            0 { $val = [Text.Encoding]::UTF8.GetString($data, 1, $dl - 1) }
        }
        [void]$entries.Add([pscustomobject]@{
            Key = $key; Type = $type; Raw = $data; Value = $val; KeyOff = ($off - $dl - $kl - 4); DataOff = ($off - $dl)
        })
    }
    if ($off -ne $Plain.Length) { throw "trailing bytes: $($Plain.Length - $off) after $count entries" }
    return $entries
}

$raw = [IO.File]::ReadAllBytes($Path)
$plain = Convert-FromStore -Raw $raw
# The transform must round-trip the file byte-for-byte before anything is written
# from it: a wrong rotation would corrupt every key and value, and the parse alone
# would not notice because the lengths happen to stay small.
& {
    $again = Convert-ToStore -Plain $plain
    $bad = 0
    for ($i = 0; $i -lt $raw.Length; $i++) { if ($again[$i] -ne $raw[$i]) { $bad++ } }
    if ($bad -ne 0) { Write-Host "the settings transform does not round-trip ($bad bytes); refusing" -ForegroundColor Red; exit 1 }
}
try { $entries = Read-Store -Plain $plain }
catch { Write-Host "this is not a GameSettings store: $_" -ForegroundColor Red; exit 1 }

$aim = $entries | Where-Object { $_.Key -eq 'enable_aimbot' } | Select-Object -First 1
$mode = $entries | Where-Object { $_.Key -eq 'aimbot_priority_mode' } | Select-Object -First 1
$shown = if ($ShowAll) { $entries } else { @($entries | Where-Object { $_.Key -match 'aim|auto' }) }

Write-Host "store    : $Path"
Write-Host ("entries  : {0}   enable_aimbot: {1}" -f $entries.Count,
            $(if ($null -ne $aim) { "$($aim.Value)" } else { "ABSENT (the client's default is false)" }))
if ($null -ne $mode) { Write-Host "priority : $($mode.Value)  (0 = closest, 1 = highest hp, 2/3 = the client's other orders)" }
Write-Host ""
foreach ($e in $shown)
{
    $v = if ($e.Type -eq 0 -and $e.Value.Length -gt 40) { $e.Value.Substring(0, 40) + '...' } else { $e.Value }
    Write-Host ("  {0,-34} type={1} {2}" -f $e.Key, $e.Type, $v)
}
if (-not $ShowAll) { Write-Host "" ; Write-Host "  (-ShowAll prints every key)" }

if (-not $writing) { exit 0 }

$want = [bool]$Enable
if ($null -ne $aim -and $aim.Value -eq $want)
{
    Write-Host ""
    Write-Host ("enable_aimbot is already {0}; nothing written" -f $want) -ForegroundColor Green
    exit 0
}

if ($null -eq $aim)
{
    # Append a new entry at the end: i32 keyLen, key, i32 dataLen (2), [2, value].
    $keyBytes = [Text.Encoding]::UTF8.GetBytes('enable_aimbot')
    $newEntry = [byte[]]::new(4 + $keyBytes.Length + 4 + 2)
    [Array]::Copy([BitConverter]::GetBytes([int]$keyBytes.Length), 0, $newEntry, 0, 4)
    [Array]::Copy($keyBytes, 0, $newEntry, 4, $keyBytes.Length)
    [Array]::Copy([BitConverter]::GetBytes([int]2), 0, $newEntry, 4 + $keyBytes.Length, 4)
    $newEntry[8 + $keyBytes.Length] = 2
    $newEntry[9 + $keyBytes.Length] = if ($want) { [byte]1 } else { [byte]0 }
    # count + the old entries + the new one
    $plain2 = [byte[]]::new($plain.Length + $newEntry.Length)
    [Array]::Copy($plain, 0, $plain2, 0, $plain.Length)
    [Array]::Copy($newEntry, 0, $plain2, $plain.Length, $newEntry.Length)
    [Array]::Copy([BitConverter]::GetBytes([int]($entries.Count + 1)), 0, $plain2, 0, 4)
}
else
{
    $plain2 = [byte[]]::new($plain.Length)
    [Array]::Copy($plain, 0, $plain2, 0, $plain.Length)
    $plain2[$aim.DataOff] = 2
    $plain2[$aim.DataOff + 1] = if ($want) { [byte]1 } else { [byte]0 }
}

$backup = "$Path.bak-$(Get-Date -Format yyyyMMdd-HHmmss-fff)"
Copy-Item -LiteralPath $Path -Destination $backup -Force
[IO.File]::WriteAllBytes($Path, (Convert-ToStore -Plain $plain2))

# Read it back from disk with the same decoder: a write that did not round-trip is
# not a success, and the transform is exactly the kind of thing that silently drifts.
$check = Read-Store -Plain (Convert-FromStore -Raw ([IO.File]::ReadAllBytes($Path)))
$after = $check | Where-Object { $_.Key -eq 'enable_aimbot' } | Select-Object -First 1
if ($null -eq $after -or [bool]$after.Value -ne $want -or $check.Count -ne $entries.Count + $(if ($null -eq $aim) { 1 } else { 0 }))
{
    Write-Host "write did not round-trip; restoring $backup" -ForegroundColor Red
    Copy-Item -LiteralPath $backup -Destination $Path -Force
    exit 1
}
Write-Host ""
Write-Host ("enable_aimbot: {0} -> {1}   (backup: {2})" -f
            $(if ($null -ne $aim) { $aim.Value } else { 'absent' }), $want, (Split-Path -Leaf $backup)) -ForegroundColor Green
exit 0
