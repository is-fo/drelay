<#
  Watch-GameLaunch.ps1 -- start a copy of the NativeAOT image and watch every
  DarzasDominionGame process that appears (the exe re-launches itself: the parent
  exits 0 while a second, identical image keeps running).

  Reports, per instance and per sample: lifetime, whether a window title appeared,
  loaded-module count, and whether mgruntime-dx12 (the renderer) got loaded.

  Usage:
    .\Watch-GameLaunch.ps1                      # no steam_appid.txt
    .\Watch-GameLaunch.ps1 -AppIdFile 1895130
    .\Watch-GameLaunch.ps1 -SteamAppIdEnv 1895130
    .\Watch-GameLaunch.ps1 -Seconds 20 -NoKill
#>
[CmdletBinding()]
param(
    [string]$AppIdFile,
    [string]$SteamAppIdEnv,
    [switch]$SteamEnv,
    [int]$Seconds = 20,
    [switch]$NoKill,
    [string]$Dir = 'G:\coding\javamapp\drelay\hook\obj\native\launch-test'
)

$ErrorActionPreference = 'Stop'
$exePath = Join-Path $Dir 'DarzasDominionGame.exe'
$appIdPath = Join-Path $Dir 'steam_appid.txt'
if (Test-Path -LiteralPath $appIdPath) { Remove-Item -LiteralPath $appIdPath -Force }

Write-Host "steam running : $(if (Get-Process steam -ErrorAction SilentlyContinue) { 'yes' } else { 'no' })"
if ($SteamAppIdEnv) { Write-Host "env           : SteamAppId=$SteamAppIdEnv" }
elseif ($SteamEnv) {
    Write-Host 'env           : the environment Steam sets on a launched game'
}
elseif ($AppIdFile) {
    Set-Content -LiteralPath $appIdPath -Value $AppIdFile -Encoding ascii -NoNewline
    Write-Host "appid file    : steam_appid.txt = '$((Get-Content -LiteralPath $appIdPath -Raw))'"
} else { Write-Host 'appid file    : none' }
Write-Host ''

$before = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | ForEach-Object Id)
$psi = New-Object Diagnostics.ProcessStartInfo
$psi.FileName = $exePath
$psi.WorkingDirectory = $Dir
$psi.UseShellExecute = $false
if ($SteamAppIdEnv) { $psi.EnvironmentVariables['SteamAppId'] = $SteamAppIdEnv }
if ($SteamEnv) {
    # What Steam passes to a game it launches, as observed in Steam's own launch
    # path: the app identity, the "I was started by the client" flag, and the path
    # steam_api64 uses to find the client.  Values read from HKCU\Software\Valve\Steam.
    $steam = Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue
    $active = Get-ItemProperty 'HKCU:\Software\Valve\Steam\ActiveProcess' -ErrorAction SilentlyContinue
    $extra = [ordered]@{}
    $extra['SteamAppId'] = '1895130'
    $extra['SteamGameId'] = '1895130'
    $extra['SteamClientLaunch'] = '1'
    $extra['SteamOverlayGameId'] = '1895130'
    if ($steam.SteamPath) { $extra['SteamPath'] = $steam.SteamPath }
    if ($active.ActiveUser) { $extra['SteamAppUser'] = '76561198096505168' }
    foreach ($k in $extra.Keys) {
        $psi.EnvironmentVariables[$k] = $extra[$k]
        Write-Host "    $k=$($extra[$k])"
    }
}

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = [Diagnostics.Process]::Start($psi)
$primary = $p.Id
Write-Host "spawned pid $primary"

$info = @{}
$samples = [ordered]@{}
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    $procs = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id })
    foreach ($q in $procs) {
        if (-not $info.ContainsKey($q.Id)) {
            $info[$q.Id] = [pscustomobject]@{ Pid = $q.Id; Born = $sw.Elapsed.TotalSeconds; ExitAt = $null; ExitCode = $null; Title = ''; Mods = 0; Dx12 = $false; Image = $null }
            try { $info[$q.Id].Image = $q.MainModule.FileName } catch { }
        }
        try { $info[$q.Id].Title = $q.MainWindowTitle } catch { }
        try {
            $m = $q.Modules
            $info[$q.Id].Mods = $m.Count
            $info[$q.Id].Dx12 = [bool]($m | Where-Object { $_.ModuleName -like 'mgruntime*' })
        } catch { }
    }
    # note exits
    foreach ($id in @($info.Keys)) {
        if ($info[$id].ExitAt -eq $null -and -not ($procs | Where-Object Id -eq $id)) {
            $info[$id].ExitAt = $sw.Elapsed.TotalSeconds
            if ($id -eq $primary) { try { $info[$id].ExitCode = $p.ExitCode } catch { } }
        }
    }
    $sample = ($procs | ForEach-Object Id | Sort-Object) -join ','
    $key = "$([math]::Round($sw.Elapsed.TotalSeconds,0))"
    if (-not $samples.Contains($key)) { $samples[$key] = $sample }
    Start-Sleep -Milliseconds 200
}

Write-Host ''
Write-Host '--- instances ---'
foreach ($id in $info.Keys) {
    $i = $info[$id]
    $exitText = if ($null -eq $i.ExitAt) { 'alive' } else { "$([math]::Round($i.ExitAt, 2))s" }
    $codeText = if ($null -eq $i.ExitCode) { '-' } else { $i.ExitCode }
    Write-Host ("pid {0,-6} born {1,5:N2}s  exit {2,-7} code {3,-5} mods {4,-4} mgruntime {5,-5} title '{6}'" -f `
            $i.Pid, $i.Born, $exitText, $codeText, $i.Mods, $i.Dx12, $i.Title)
}
Write-Host ''
Write-Host '--- process set over time (pid list per second) ---'
foreach ($k in $samples.Keys) { Write-Host ("  t={0,2}s  [{1}]" -f $k, $samples[$k]) }

Write-Host ''
Write-Host "primary exit code: $(if ($p.HasExited) { $p.ExitCode } else { 'still running' })"

if (-not $NoKill) {
    $left = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id })
    if ($left.Count) {
        Write-Host "cleanup: killing $($left.Count) pid(s): $($left.Id -join ', ')"
        $left | Stop-Process -Force -ErrorAction SilentlyContinue
    } else { Write-Host 'cleanup: nothing left' }
}
if (Test-Path -LiteralPath $appIdPath) { Remove-Item -LiteralPath $appIdPath -Force }
