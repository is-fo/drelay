# Launch-Game.ps1 -- start the installed Darza's Dominion client directly.
#
# Why direct: a Steam launch inherits Steam's integrity and (on a machine where Steam runs
# elevated) blocks a medium-integrity injector. A direct launch is the same user's token, and
# the cached Steam session still authenticates. Measured working on 5.8.4, 2026-12-07.
#
# The image is a two-stage self-relaunching launcher: the first process can exit after ~1 s.
# This script waits for the process that actually owns a window titled "Darza's Dominion".
#
# WHERE THE GAME IS.  -GamePath wins when it is given.  Without it the install is discovered
# (Steam registry, library list, app manifest, the pinned record, a running client, the
# common library layouts) by `..\Find-GamePath.ps1` -- the PowerShell counterpart of the
# launcher's own discovery, because a pinned `E:\SteamLibrary\...` is correct on exactly one
# machine and raises `DriveNotFoundException` on the next.
[CmdletBinding()]
param(
    [string] $GamePath,
    [string] $SteamAppId = '1895130',
    [int] $TimeoutSeconds = 45,
    [switch] $KillExisting
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
. (Join-Path (Split-Path -Parent $here) 'Find-GamePath.ps1')

$game = Resolve-DarzaGamePath -GamePath $GamePath
$GamePath = $game.Path
$exe = $game.Executable
Write-Host "game: $GamePath  (from $($game.Source))"

if ($KillExisting) {
    Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 1
}

$env:SteamAppId = $SteamAppId
$started = Start-Process -FilePath $exe -WorkingDirectory $GamePath -PassThru
Write-Host "started pid=$($started.Id); waiting for a window..."

$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
while ((Get-Date) -lt $deadline) {
    $p = Get-Process DarzasDominionGame -ErrorAction SilentlyContinue |
         Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
    if ($p) {
        Start-Sleep -Milliseconds 800   # let the scene settle
        Write-Host "window: pid=$($p.Id) hwnd=$($p.MainWindowHandle) title='$($p.MainWindowTitle)'"
        [pscustomobject]@{
            Id = $p.Id; Handle = $p.MainWindowHandle; Process = $p
            Exe = $exe; GamePath = $GamePath
        }
        return
    }
    Start-Sleep -Milliseconds 400
}
throw "no DarzasDominionGame window appeared within $TimeoutSeconds s"
