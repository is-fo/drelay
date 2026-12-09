<#
  Test-DirectLaunch.ps1 -- measure what a direct (non-Steam) launch of the
  NativeAOT image actually does.

  Runs a COPY of the game directory (never the install), optionally dropping a
  steam_appid.txt next to the copy, waits at most -TimeoutSeconds, and reports:
    * the child's exit code (or "still running" if the timeout fired)
    * whether the child ever created a visible window
    * any *foreign* DarzasDominionGame process that appeared during the run
      (SteamAPI_RestartAppIfNecessary relaunches through steam://run/<appid>,
       which would start the real install -- those are killed immediately so
       this probe never leaves a game running)

  Usage:
    .\Test-DirectLaunch.ps1                       # no steam_appid.txt
    .\Test-DirectLaunch.ps1 -AppIdFile 1895130    # write steam_appid.txt
    .\Test-DirectLaunch.ps1 -SteamAppIdEnv 1895130
#>
[CmdletBinding()]
param(
    [int]$TimeoutSeconds = 30,
    [string]$AppIdFile,
    [string]$SteamAppIdEnv,
    [string]$Dir = 'G:\coding\javamapp\drelay\hook\obj\native\launch-test',
    [string]$Exe = 'DarzasDominionGame.exe'
)

$ErrorActionPreference = 'Stop'
$exePath = Join-Path $Dir $Exe
if (-not (Test-Path -LiteralPath $exePath)) { throw "not found: $exePath" }

$appIdPath = Join-Path $Dir 'steam_appid.txt'
if (Test-Path -LiteralPath $appIdPath) { Remove-Item -LiteralPath $appIdPath -Force }

Write-Host "dir       : $Dir"
Write-Host "exe       : $exePath"
if ($SteamAppIdEnv) {
    Write-Host "env       : SteamAppId=$SteamAppIdEnv"
} elseif ($AppIdFile) {
    Set-Content -LiteralPath $appIdPath -Value $AppIdFile -Encoding ascii -NoNewline
    Write-Host "appid file: $appIdPath = '$((Get-Content -LiteralPath $appIdPath -Raw))'"
} else {
    Write-Host "appid file: none"
}
Write-Host "steam     : $(if (Get-Process steam -ErrorAction SilentlyContinue) { 'running' } else { 'NOT running' })"
Write-Host ''

$before = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | ForEach-Object Id)
Write-Host "pre-existing game pids: [$($before -join ', ')]"

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $exePath
$psi.WorkingDirectory = $Dir
$psi.UseShellExecute = $false
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
if ($SteamAppIdEnv) { $psi.EnvironmentVariables['SteamAppId'] = $SteamAppIdEnv }

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$p = [System.Diagnostics.Process]::Start($psi)
Write-Host "spawned   : pid $($p.Id)"

$sawWindow = $false
$foreign = New-Object System.Collections.Generic.List[int]
$stdout = $null
$stderr = $null

# Drain the pipes on background tasks so a chatty child cannot deadlock on a full buffer.
$outTask = $p.StandardOutput.ReadToEndAsync()
$errTask = $p.StandardError.ReadToEndAsync()

$exited = $false
while ($sw.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
    if ($p.HasExited) { $exited = $true; break }
    try { if ($p.MainWindowHandle -ne 0) { $sawWindow = $true } } catch { }
    $now = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | ForEach-Object Id)
    foreach ($id in $now) {
        if ($id -ne $p.Id -and $before -notcontains $id -and -not $foreign.Contains($id)) {
            $foreign.Add($id)
            Write-Host "  FOREIGN game process appeared: pid $id -- killing (Steam relaunch guard)"
            try { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue } catch { }
        }
    }
    Start-Sleep -Milliseconds 100
}
$sw.Stop()

if (-not $exited -and -not $p.HasExited) {
    Write-Host ''
    Write-Host "RESULT    : still running after $TimeoutSeconds s -- killing"
    try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch { }
    $p.WaitForExit(5000) | Out-Null
} else {
    $p.WaitForExit(5000) | Out-Null
}

if ($outTask.Wait(3000)) { $stdout = $outTask.Result }
if ($errTask.Wait(3000)) { $stderr = $errTask.Result }

Write-Host ''
Write-Host '--- result ---'
Write-Host "exit code : $($p.ExitCode)"
Write-Host "elapsed   : $([math]::Round($sw.Elapsed.TotalSeconds, 2)) s"
Write-Host "window    : $(if ($sawWindow) { 'appeared' } else { 'never' })"
Write-Host "foreign   : [$($foreign -join ', ')]"
Write-Host "stdout    : $(if ([string]::IsNullOrEmpty($stdout)) { '<empty>' } else { '' })"
if (-not [string]::IsNullOrEmpty($stdout)) { Write-Host $stdout }
Write-Host "stderr    : $(if ([string]::IsNullOrEmpty($stderr)) { '<empty>' } else { '' })"
if (-not [string]::IsNullOrEmpty($stderr)) { Write-Host $stderr }

if (Test-Path -LiteralPath $appIdPath) { Remove-Item -LiteralPath $appIdPath -Force }

# leftovers
$left = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id })
if ($left.Count) {
    Write-Host "leftovers : killing $($left.Count): $($left.Id -join ', ')"
    $left | Stop-Process -Force -ErrorAction SilentlyContinue
} else {
    Write-Host 'leftovers : none'
}
