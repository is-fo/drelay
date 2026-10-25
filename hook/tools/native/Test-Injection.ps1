<#
  Test-Injection.ps1 -- prove the whole late-injection chain offline.

  Chain under test (no game, no Steam, no debugger):
    Host.exe starts and sleeps
      -> NativeInject.exe waits for the process by name
      -> OpenProcess / VirtualAllocEx / WriteProcessMemory
      -> CreateRemoteThread(LoadLibraryW)
      -> probe.dll's DllMain(DLL_PROCESS_ATTACH) writes a line to DRELAY_PROBE_LOG
      -> the module appears in the target's module list
      -> (default) FreeLibraryW runs DllMain(DLL_PROCESS_DETACH) too

  Three witnesses are collected: the remote thread's exit code, the module's base
  in the target, and the DLL's own log file, which the injector never writes.

  Also exercises the failure paths (missing process, missing DLL, dead pid) so the
  exit codes in the report are measured, not documented.

  Usage: .\Test-Injection.ps1
#>
[CmdletBinding()]
param(
    [string]$Bin = 'G:\coding\javamapp\drelay\hook\obj\native\bin',
    [string]$Work = 'G:\coding\javamapp\drelay\hook\obj\native\inject-test'
)

$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $Work | Out-Null
$logPath = Join-Path $Work 'probe.log'
if (Test-Path -LiteralPath $logPath) { Remove-Item -LiteralPath $logPath -Force }

$inject = Join-Path $Bin 'NativeInject.exe'
$hostExe = Join-Path $Bin 'Host.exe'
$dll = Join-Path $Bin 'probe.dll'
foreach ($p in @($inject, $hostExe, $dll)) { if (-not (Test-Path -LiteralPath $p)) { throw "missing $p" } }

function Show-Log {
    param([string]$title)
    Write-Host "--- $title ---"
    if (Test-Path -LiteralPath $logPath) { Get-Content -LiteralPath $logPath | ForEach-Object { Write-Host "  $_" } }
    else { Write-Host '  (no file)' }
    Write-Host ''
}

Write-Host '================================================================'
Write-Host ' TEST 1: inject while the target is already running (--keep)'
Write-Host '================================================================'
$hostOut = Join-Path $Work 'host1.out'
$env:DRELAY_PROBE_LOG = $logPath
$h = Start-Process -FilePath $hostExe -ArgumentList '6' -PassThru -RedirectStandardOutput $hostOut -NoNewWindow
Write-Host "Host.exe pid=$($h.Id) started"
Start-Sleep -Milliseconds 800

& $inject --name 'Host.exe' --dll $dll --timeout 10 --keep 2>&1 | ForEach-Object { Write-Host $_ }
$rc1 = $LASTEXITCODE
Write-Host "NativeInject exit code: $rc1"
Write-Host ''
Write-Host '--- Host.exe stdout ---'
Get-Content -LiteralPath $hostOut -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  $_" }
Write-Host ''
Show-Log 'DRELAY_PROBE_LOG after inject (--keep: expect ATTACH only)'

$h.WaitForExit(15000) | Out-Null
Write-Host "Host.exe exit code: $($h.ExitCode) (expect 42)"
Show-Log 'DRELAY_PROBE_LOG after Host exited (expect DETACH from process teardown)'

Write-Host '================================================================'
Write-Host ' TEST 2: inject, then let the injector FreeLibrary (default)'
Write-Host '================================================================'
if (Test-Path -LiteralPath $logPath) { Remove-Item -LiteralPath $logPath -Force }
$hostOut2 = Join-Path $Work 'host2.out'
$h2 = Start-Process -FilePath $hostExe -ArgumentList '4' -PassThru -RedirectStandardOutput $hostOut2 -NoNewWindow
Start-Sleep -Milliseconds 500
& $inject --pid $h2.Id --dll $dll --timeout 5 2>&1 | ForEach-Object { Write-Host $_ }
$rc2 = $LASTEXITCODE
Write-Host "NativeInject exit code: $rc2"
Show-Log 'DRELAY_PROBE_LOG (expect ATTACH then DETACH from FreeLibrary)'
$h2.WaitForExit(15000) | Out-Null
Write-Host "Host.exe exit code: $($h2.ExitCode) (expect 42 -- still healthy after unload)"

Write-Host '================================================================'
Write-Host ' TEST 3: the target relaunches itself (the game''s actual shape)'
Write-Host '================================================================'
# Host.exe with DRELAY_HOST_RELAUNCH=1 spawns an identical second instance with the
# same command line and exits 0 in ~200 ms, exactly like DarzasDominionGame.exe.
# Two processes therefore share the image name; --settle must pick the survivor.
if (Test-Path -LiteralPath $logPath) { Remove-Item -LiteralPath $logPath -Force }
$env:DRELAY_HOST_RELAUNCH = '1'
$hostOut3 = Join-Path $Work 'host3.out'
$h3 = Start-Process -FilePath $hostExe -ArgumentList '12' -PassThru -RedirectStandardOutput $hostOut3 -NoNewWindow
Start-Sleep -Milliseconds 400
Write-Host 'Host instances now running (both named Host.exe):'
Get-Process Host -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  pid $($_.Id) started $($_.StartTime.ToString('HH:mm:ss.fff'))" }
Write-Host ''
Write-Host '--- 3a CONTROL: no --settle, so the first name match wins (the launcher) ---'
& $inject --name 'Host.exe' --dll $dll --timeout 10 --keep 2>&1 | ForEach-Object { Write-Host $_ }
Write-Host "NativeInject exit code: $LASTEXITCODE  (a PASS here is the hazard: the module"
Write-Host '  loaded into a process that exits ~1 s later, so the hook would silently vanish)'
Write-Host ''
Write-Host '--- 3b with --settle 1500: only the surviving stage is accepted ---'
& $inject --name 'Host.exe' --dll $dll --timeout 10 --settle 1500 --keep 2>&1 | ForEach-Object { Write-Host $_ }
Write-Host "NativeInject exit code: $LASTEXITCODE"
Write-Host ''
Write-Host '--- Host stage-1 stdout ---'
Get-Content -LiteralPath $hostOut3 -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "  $_" }
Show-Log 'DRELAY_PROBE_LOG (ATTACH pid = the surviving stage, not the launcher)'
Remove-Item Env:\DRELAY_HOST_RELAUNCH -ErrorAction SilentlyContinue
Get-Process Host -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "cleanup: killing Host $($_.Id)"; $_ | Stop-Process -Force }

Write-Host '================================================================'
Write-Host ' TEST 4: failure paths'
Write-Host '================================================================'
& $inject --name 'NoSuchProcess-xyz.exe' --dll $dll --timeout 2 2>&1 | ForEach-Object { Write-Host $_ }
Write-Host "  -> exit code $LASTEXITCODE (expect 2)"
Write-Host ''
& $inject --name 'Host.exe' --dll 'C:\does\not\exist.dll' 2>&1 | ForEach-Object { Write-Host $_ }
Write-Host "  -> exit code $LASTEXITCODE (expect 1)"
Write-Host ''
$dead = (Start-Process -FilePath 'cmd.exe' -ArgumentList '/c exit' -PassThru -WindowStyle Hidden)
$dead.WaitForExit()
& $inject --pid $dead.Id --dll $dll --timeout 2 2>&1 | ForEach-Object { Write-Host $_ }
Write-Host "  -> exit code $LASTEXITCODE (expect 2 -- pid never becomes alive)"
Write-Host ''

Write-Host '================================================================'
Write-Host ' cleanup'
Write-Host '================================================================'
foreach ($p in @($h, $h2)) { if ($p -and -not $p.HasExited) { Write-Host "killing leftover $($p.Id)"; $p.Kill() } }
Get-Process Host -ErrorAction SilentlyContinue | ForEach-Object { Write-Host "killing stray Host $($_.Id)"; $_ | Stop-Process -Force }
if (Test-Path -LiteralPath $logPath) { Remove-Item -LiteralPath $logPath -Force }
Remove-Item Env:\DRELAY_PROBE_LOG -ErrorAction SilentlyContinue
Write-Host 'done'


