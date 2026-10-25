<#
  Trace-LaunchModules.ps1 -- the module-load timeline of a direct launch.

  The exit code alone cannot distinguish "bailed immediately" from "ran and then
  failed", because both return 0.  Watched modules can: steam_api64.dll is loaded
  by the first P/Invoke into the Steamworks flat API, mgruntime-dx12.dll by the
  graphics backend, libSkiaSharp.dll by the text renderer.  The first sample at
  which each appears locates the bail-out point in time.

  Usage: .\Trace-LaunchModules.ps1 [-AppIdFile 1895130] [-Seconds 6]
#>
[CmdletBinding()]
param(
    [string]$AppIdFile,
    [int]$Seconds = 6,
    [string]$Dir = 'G:\coding\javamapp\drelay\hook\obj\native\launch-test'
)

$ErrorActionPreference = 'Stop'
$appIdPath = Join-Path $Dir 'steam_appid.txt'
if (Test-Path -LiteralPath $appIdPath) { Remove-Item -LiteralPath $appIdPath -Force }
if ($AppIdFile) { Set-Content -LiteralPath $appIdPath -Value $AppIdFile -Encoding ascii -NoNewline }

$watch = @('steam_api64.dll', 'sdkencryptedappticket64.dll', 'mgruntime-dx12.dll', 'libSkiaSharp.dll', 'libHarfBuzzSharp.dll', 'd3d12.dll', 'dxgi.dll', 'dinput8.dll')
$before = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | ForEach-Object Id)

$psi = New-Object Diagnostics.ProcessStartInfo
$psi.FileName = Join-Path $Dir 'DarzasDominionGame.exe'
$psi.WorkingDirectory = $Dir
$psi.UseShellExecute = $false
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = [Diagnostics.Process]::Start($psi)

$firstSeen = @{}
$maxMods = 0
$alive = @{}
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    foreach ($q in @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id })) {
        $alive[$q.Id] = $true
        try {
            $mods = @($q.Modules | ForEach-Object ModuleName)
            if ($mods.Count -gt $maxMods) { $maxMods = $mods.Count }
            foreach ($w in $watch) {
                if (($mods -contains $w) -and -not $firstSeen.ContainsKey($w)) {
                    $firstSeen[$w] = [math]::Round($sw.Elapsed.TotalSeconds, 2)
                }
            }
        } catch { }
    }
    if ($p.HasExited -and $sw.Elapsed.TotalSeconds -gt 1.5) { break }
    Start-Sleep -Milliseconds 40
}
$p.WaitForExit(3000) | Out-Null
$sw.Stop()

Write-Host "appid file    : $(if ($AppIdFile) { $AppIdFile } else { 'none' })"
Write-Host "exit code     : $($p.ExitCode)"
Write-Host "lifetime      : $([math]::Round($sw.Elapsed.TotalSeconds, 2)) s"
Write-Host "max modules   : $maxMods"
Write-Host 'first time each watched module appears:'
foreach ($w in $watch) {
    if ($firstSeen.ContainsKey($w)) { Write-Host ("  {0,-30} {1,5:N2} s" -f $w, $firstSeen[$w]) }
    else { Write-Host ("  {0,-30} never" -f $w) }
}

Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id } | ForEach-Object { $_ | Stop-Process -Force }
if (Test-Path -LiteralPath $appIdPath) { Remove-Item -LiteralPath $appIdPath -Force }
