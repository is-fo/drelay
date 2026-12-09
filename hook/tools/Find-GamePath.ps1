# Find-GamePath.ps1 -- locating the installed client when nobody said where it is.
#
# WHY THIS EXISTS
# ---------------
# Every script in `tools/` that needs the game used to default -GamePath to one machine's
# library (`E:\SteamLibrary\...`).  That works on exactly one machine and fails on the next
# one: the first thing it does is `Join-Path`, which raises `DriveNotFoundException` before
# any script can explain itself.  The C# launcher already discovers the game
# (`Drelay.Launcher/Discovery.cs`); these PowerShell tools do not run through it, so they
# need the same probe order in PowerShell.
#
# THE PROBE ORDER IS THE LAUNCHER'S, WITH ONE ADDITION.  First-hit-wins:
#
#   1. the Steam registry (HKCU `SteamPath`, then HKLM `InstallPath`), then every library in
#      `libraryfolders.vdf`, then the app manifest's `installdir`.  On a Steam machine this is
#      the only probe that is right, so it is first.  The default Steam roots are also tried
#      when the registry is missing, which is the portable/unpacked-Steam case.
#   2. the pinned record, `known-build.json` -> `recordedFrom`.  Right on the machine the
#      build was verified on; absent or stale everywhere else.
#   3. a running `DarzasDominionGame` process, whose image path is the install actually in
#      use right now.
#   4. this file's own directory and its parents -- covers "unpacked into the game folder".
#   5. the common library spellings on each fixed drive (`<drive>\SteamLibrary\...` and
#      friends).  A last resort for a moved library that no vdf or registry entry mentions.
#
# THE ACCEPTANCE TEST IS THE EXECUTABLE, NOT THE ASSEMBLY SIZE.  The C# launcher gates on
# `DarzasDominion.dll` because it injects a managed hook; these tools launch
# `DarzasDominionGame.exe` and attach to it, and the current build ships without a managed
# assembly at all.  So a directory is accepted when it holds `DarzasDominionGame.exe` (or,
# for the older layout, `DarzasDominion.exe`), and never on its name alone.
#
# DOT-SOURCE IT, DO NOT RUN IT:
#
#   . (Join-Path (Split-Path -Parent $PSScriptRoot) 'Find-GamePath.ps1')
#   $game = Resolve-DarzaGamePath            # throws with every probe and why it missed
#   $game = Resolve-DarzaGamePath -GamePath 'D:\Games\Darza''s Dominion'
#   $game.Path        # the install directory
#   $game.Executable  # <Path>\DarzasDominionGame.exe (or DarzasDominion.exe)
#   $game.Source      # which probe answered, for the transcript
#
# `Find-DarzaGamePath` is the non-throwing form, for callers that only want to know whether
# the game is here.  Both are Windows-only, like the game.

$script:DarzaExecutableNames = @('DarzasDominionGame.exe', 'DarzasDominion.exe')
$script:DarzaDefaultAppId = 1895130
$script:DarzaDefaultDirectoryName = "Darza's Dominion"
$script:DarzaHelperRoot = $PSScriptRoot

# The pinned record, or $null.  Read from wherever the helper lives and walking up, because
# the scripts run from `tools/`, from `tools/agent/` and from a copied release directory;
# `known-build.json` is beside the documents at `hook/known-build.json` in every layout.
# A record that cannot be read is not an error: it only removes one probe.
function Get-DarzaKnownBuild {
    try {
        $dir = $script:DarzaHelperRoot
        for ($i = 0; $i -lt 6 -and $dir; $i++) {
            $candidate = Join-Path $dir 'known-build.json'
            if ([System.IO.File]::Exists($candidate)) {
                return (Get-Content -LiteralPath $candidate -Raw -ErrorAction Stop | ConvertFrom-Json)
            }
            $dir = Split-Path -Parent $dir
        }
    } catch {
    }
    return $null
}

# One path shape for comparison and display: trimmed, unquoted, backslashes, no trailing
# separator.  A drive root keeps its separator (`C:` is a *relative* path in Windows).
function ConvertTo-DarzaPath {
    param([string] $Path)
    if ([string]::IsNullOrWhiteSpace($Path)) { return $null }
    $normalized = $Path.Trim().Trim([char]'"').Replace('/', '\')
    $normalized = $normalized.TrimEnd([char[]]@('\', '/'))
    if ($normalized -match '^[A-Za-z]:$') { $normalized += '\' }
    return $normalized
}

# Directories only, never a wildcard, and never through the provider: Test-Path raises on a
# drive that is not mounted (the exact failure this file exists to fix), while
# Directory.Exists simply answers false.
function Test-DarzaDirectory {
    param([string] $Path)
    if ([string]::IsNullOrEmpty($Path)) { return $false }
    try {
        return [System.IO.Directory]::Exists($Path)
    } catch {
        return $false
    }
}

# The install directory, as the tools need it, or $null.  Looked up by executable name, in
# the order above; the first executable that exists wins.  The path is resolved to a full
# path only once it has been accepted, so a relative -GamePath is usable and a bad one
# cannot throw here.
function Test-DarzaGameDirectory {
    param([string] $Path)
    $normalized = ConvertTo-DarzaPath $Path
    if (-not $normalized -or -not (Test-DarzaDirectory $normalized)) { return $null }
    foreach ($name in $script:DarzaExecutableNames) {
        $exe = Join-Path $normalized $name
        try {
            if ([System.IO.File]::Exists($exe)) {
                $full = $normalized
                try { $full = (Resolve-Path -LiteralPath $normalized).Path } catch { }
                return [pscustomobject]@{
                    Path           = $full
                    Executable     = (Join-Path $full $name)
                    ExecutableName = $name
                }
            }
        } catch {
        }
    }
    return $null
}

# A small registry string, or $null.  A hive that cannot be opened is a probe that finds
# nothing, not a script that fails to start -- the game may be one directory away.
function Get-DarzaRegistryString {
    param([string] $KeyPath, [string] $ValueName)
    try {
        $item = Get-ItemProperty -LiteralPath $KeyPath -Name $ValueName -ErrorAction Stop
        $value = $item.$ValueName
        if ([string]::IsNullOrWhiteSpace($value)) { return $null }
        return [string]$value
    } catch {
        return $null
    }
}

# A small text file, or $null.  Bounded by size: `libraryfolders.vdf` is a few kilobytes and
# an `appmanifest_*.acf` is smaller, so a file claiming to be one and weighing a gigabyte is
# not one -- and reading it would be this file's fault, not the user's.
function Read-DarzaSmallText {
    param([string] $Path)
    try {
        if ([string]::IsNullOrEmpty($Path) -or -not [System.IO.File]::Exists($Path)) { return $null }
        $info = New-Object System.IO.FileInfo $Path
        if ($info.Length -le 0 -or $info.Length -gt 4MB) { return $null }
        return [System.IO.File]::ReadAllText($Path)
    } catch {
        return $null
    }
}

# The next quoted token, or $null at the end of the text.  Backslash escapes are skipped so
# that a quote inside a path cannot end the token early.
function Get-DarzaQuotedToken {
    param([string] $Text, [ref] $Index)
    $i = [int]$Index.Value
    while ($i -lt $Text.Length -and $Text[$i] -ne '"') { $i++ }
    if ($i -ge $Text.Length) {
        $Index.Value = $i
        return $null
    }
    $i++ # opening quote
    $start = $i
    while ($i -lt $Text.Length -and $Text[$i] -ne '"') {
        if ($Text[$i] -eq '\' -and ($i + 1) -lt $Text.Length) { $i++ }
        $i++
    }
    $token = $Text.Substring($start, [Math]::Min($i, $Text.Length) - $start)
    if ($i -lt $Text.Length) { $i++ } # closing quote
    $Index.Value = $i
    return $token
}

# Every value written after a `"key"` in a Steam KeyValues file.
#
# A TOLERANT SCANNER, NOT A PARSER, for the same reason as `Discovery.ParseQuotedValue`: the
# two historical shapes of `libraryfolders.vdf` (numbered keys holding a plain path, and
# numbered blocks holding a `"path"`) both work when each match consumes only its own value,
# and a full parser would be a second implementation of Valve's format to keep in step.
function Read-DarzaKeyValues {
    param([string] $Text, [string] $Key)
    $values = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrEmpty($Text)) { return $values }

    $i = 0
    while ($true) {
        $token = Get-DarzaQuotedToken -Text $Text -Index ([ref]$i)
        if ($null -eq $token) { break }
        if ($token -ne $Key) { continue }
        $value = Get-DarzaQuotedToken -Text $Text -Index ([ref]$i)
        if ($null -eq $value) { break }
        $values.Add($value.Replace('\\', '\').Replace('\"', '"'))
    }
    return $values
}

# The pre-2021 `libraryfolders.vdf` shape names a library with a NUMBERED key and a plain
# path as its value (`"1"  "D:\\SteamLibrary"`), so a search for `"path"` alone misses it.
#
# A REGEX RATHER THAN THE TOKEN SCANNER, because the scanner is deliberately misaligned by
# nested blocks and this shape has no nested block to rely on: a quoted token followed by a
# quoted drive/UNC path is the whole rule, and it cannot drift no matter what precedes it.
# The modern shape is matched too; the caller deduplicates.
function Read-DarzaLegacyLibraryPaths {
    param([string] $Text)
    $values = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrEmpty($Text)) { return $values }

    $pattern = '"(?:[^"\\]|\\.)*"\s+"((?:[A-Za-z]:|\\\\)(?:[^"\\]|\\.)*)"'
    foreach ($match in [System.Text.RegularExpressions.Regex]::Matches($Text, $pattern)) {
        $value = $match.Groups[1].Value.Replace('\\', '\').Replace('\"', '"')
        if ($value) { $values.Add($value) }
    }
    return $values
}

# Every library that a Steam root knows about, from its `libraryfolders.vdf`, or the root
# itself when there is no readable vdf (the single-drive install).  Both historical shapes
# are read; duplicates are removed by the caller.
function Get-DarzaSteamLibraries {
    param([string] $SteamRoot)
    $root = ConvertTo-DarzaPath $SteamRoot
    if (-not $root) { return @() }
    $libraries = New-Object System.Collections.Generic.List[string]
    $vdf = Read-DarzaSmallText (Join-Path $root 'steamapps\libraryfolders.vdf')
    if ($vdf) {
        foreach ($path in @(Read-DarzaKeyValues -Text $vdf -Key 'path')) {
            $normalized = ConvertTo-DarzaPath $path
            if ($normalized) { $libraries.Add($normalized) }
        }
        foreach ($path in @(Read-DarzaLegacyLibraryPaths -Text $vdf)) {
            $normalized = ConvertTo-DarzaPath $path
            if ($normalized) { $libraries.Add($normalized) }
        }
    }
    if ($libraries.Count -eq 0) { $libraries.Add($root) }
    return $libraries
}

# The Steam roots worth asking, in order: the registry's (HKCU first, then the machine-wide
# WOW6432Node key), then the two default install locations.  A dead registry path on one
# machine therefore costs one failed Directory.Exists and the next root still answers.
function Get-DarzaSteamRoots {
    $roots = New-Object System.Collections.Generic.List[string]
    $seen = New-Object System.Collections.Generic.HashSet[string] ([System.StringComparer]::OrdinalIgnoreCase)

    $fromRegistry = Get-DarzaRegistryString 'HKCU:\Software\Valve\Steam' 'SteamPath'
    if (-not $fromRegistry) {
        $fromRegistry = Get-DarzaRegistryString 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam' 'InstallPath'
    }
    $defaults = New-Object System.Collections.Generic.List[string]
    if ($env:ProgramFiles) { $defaults.Add((Join-Path $env:ProgramFiles 'Steam')) }
    if (${env:ProgramFiles(x86)}) { $defaults.Add((Join-Path ${env:ProgramFiles(x86)} 'Steam')) }
    foreach ($candidate in (@($fromRegistry) + $defaults.ToArray())) {
        $normalized = ConvertTo-DarzaPath $candidate
        if ($normalized -and $seen.Add($normalized)) { $roots.Add($normalized) }
    }
    return $roots
}

# The candidates, in probe order, deduplicated, each with the probe that produced it.  The
# `Source` strings are what the caller prints, so they name the fact rather than the code.
function Get-DarzaGameCandidates {
    param([string[]] $AdditionalProbes = @())

    $known = Get-DarzaKnownBuild
    $appId = $script:DarzaDefaultAppId
    if ($known -and $known.game -and $known.game.steamAppId) {
        try { $appId = [int]$known.game.steamAppId } catch { }
    }
    $recordedFrom = $null
    if ($known -and $known.recordedFrom) { $recordedFrom = [string]$known.recordedFrom }
    $recordedName = $script:DarzaDefaultDirectoryName
    if ($recordedFrom) {
        $leaf = Split-Path -Leaf (ConvertTo-DarzaPath $recordedFrom)
        if ($leaf) { $recordedName = $leaf }
    }

    $candidates = New-Object System.Collections.Generic.List[object]

    # 1. Steam: every library the registry names, then the manifest's `installdir` -- which is
    # the directory the user actually got, and survives a rename -- then the recorded/default
    # leaf name for a library whose manifest was not written yet.
    foreach ($steamRoot in (Get-DarzaSteamRoots)) {
        foreach ($library in (Get-DarzaSteamLibraries $steamRoot)) {
            $common = Join-Path $library 'steamapps\common'
            $manifest = Join-Path $library ("steamapps\appmanifest_{0}.acf" -f $appId)
            $acf = Read-DarzaSmallText $manifest
            if ($acf) {
                $installdirs = @(Read-DarzaKeyValues -Text $acf -Key 'installdir')
                if ($installdirs.Count -gt 0) {
                    $candidates.Add([pscustomobject]@{
                        Path   = (Join-Path $common $installdirs[0])
                        Source = "Steam app manifest $manifest"
                    })
                }
            }
            foreach ($name in @($recordedName, $script:DarzaDefaultDirectoryName)) {
                if ($name) {
                    $candidates.Add([pscustomobject]@{
                        Path   = (Join-Path $common $name)
                        Source = "Steam library $library"
                    })
                }
            }
        }
    }

    # 2. The pinned record.
    if ($recordedFrom) {
        $candidates.Add([pscustomobject]@{
            Path   = $recordedFrom
            Source = 'known-build.json recordedFrom'
        })
    }

    # 3. A game that is running right now.  Its image path is the install in use, which no
    # stale manifest can contradict.
    try {
        foreach ($process in @(Get-Process -Name 'DarzasDominionGame' -ErrorAction Stop)) {
            $image = $null
            try { $image = $process.Path } catch { }
            if ($image) {
                $candidates.Add([pscustomobject]@{
                    Path   = (Split-Path -Parent $image)
                    Source = "the running game process (pid $($process.Id))"
                })
            }
        }
    } catch {
    }

    # 4. This file's directory and its parents ("unpacked into the game folder"), plus any
    # probes the caller knows about.
    $dir = $script:DarzaHelperRoot
    for ($i = 0; $i -lt 5 -and $dir; $i++) {
        $candidates.Add([pscustomobject]@{ Path = $dir; Source = 'the script directory' })
        $dir = Split-Path -Parent $dir
    }
    foreach ($probe in $AdditionalProbes) {
        if ($probe) {
            $candidates.Add([pscustomobject]@{ Path = $probe; Source = 'a caller-supplied location' })
        }
    }

    # 5. The common library spellings on every fixed drive.  Bounded on purpose: a few
    # Directory.Exists calls per drive, never a recursive search.
    $layouts = @(
        'SteamLibrary',
        'Steam',
        'Games\SteamLibrary',
        'Games\Steam',
        'Program Files (x86)\Steam',
        'Program Files\Steam'
    )
    $driveRoots = New-Object System.Collections.Generic.List[string]
    try {
        foreach ($drive in [System.IO.DriveInfo]::GetDrives()) {
            try {
                if ($drive.DriveType -eq [System.IO.DriveType]::Fixed -and $drive.IsReady) {
                    $driveRoots.Add($drive.RootDirectory.FullName)
                }
            } catch {
            }
        }
    } catch {
    }
    foreach ($driveRoot in $driveRoots) {
        foreach ($layout in $layouts) {
            foreach ($name in @($recordedName, $script:DarzaDefaultDirectoryName)) {
                $candidates.Add([pscustomobject]@{
                    Path   = (Join-Path (Join-Path $driveRoot $layout) ("steamapps\common\$name"))
                    Source = "the common Steam layout on $driveRoot"
                })
            }
        }
    }

    # First occurrence wins, compared on the normalized path rather than the string as given.
    $unique = New-Object System.Collections.Generic.List[object]
    $seen = New-Object System.Collections.Generic.HashSet[string] ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($candidate in $candidates) {
        $normalized = ConvertTo-DarzaPath $candidate.Path
        if (-not $normalized) { continue }
        if ($seen.Add($normalized)) {
            $unique.Add([pscustomobject]@{ Path = $normalized; Source = $candidate.Source })
        }
    }
    return $unique
}

# The install, or a terminating error that lists every probe.  An explicit -GamePath is
# validated and NOT second-guessed: silently replacing a path the operator typed with a
# discovered one would hide the typo they need to see.
function Resolve-DarzaGamePath {
    [CmdletBinding()]
    param(
        [string] $GamePath,
        [string[]] $AdditionalProbes = @()
    )

    if ($GamePath) {
        $direct = Test-DarzaGameDirectory $GamePath
        if ($direct) {
            return [pscustomobject]@{
                Path       = $direct.Path
                Executable = $direct.Executable
                Source     = 'the -GamePath argument'
                Probes     = @()
            }
        }
        throw ("not the game: $GamePath does not hold " +
               ($script:DarzaExecutableNames -join ' or ') +
               ". Pass the directory that contains it (on Steam, usually " +
               "<library>\steamapps\common\Darza's Dominion).")
    }

    $tried = New-Object System.Collections.Generic.List[string]
    foreach ($candidate in (Get-DarzaGameCandidates -AdditionalProbes $AdditionalProbes)) {
        $tried.Add(("  {0}  <- {1}" -f $candidate.Path, $candidate.Source))
        $found = Test-DarzaGameDirectory $candidate.Path
        if ($found) {
            Write-Verbose ("game: {0} (from {1})" -f $found.Path, $candidate.Source)
            return [pscustomobject]@{
                Path       = $found.Path
                Executable = $found.Executable
                Source     = $candidate.Source
                Probes     = @($tried)
            }
        }
    }

    throw ("could not find the game: no candidate directory holds " +
           ($script:DarzaExecutableNames -join ' or ') + ". Looked at:`n" +
           ($tried -join "`n") +
           "`nPass -GamePath <dir> to say where it is.")
}

# The non-throwing form.
function Find-DarzaGamePath {
    [CmdletBinding()]
    param([string[]] $AdditionalProbes = @())
    try {
        return (Resolve-DarzaGamePath -AdditionalProbes $AdditionalProbes)
    } catch {
        return $null
    }
}
