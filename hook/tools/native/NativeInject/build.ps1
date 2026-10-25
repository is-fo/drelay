<#
  build.ps1 -- build the N0.4 injection test rig.

  NativeInject.exe   the injector: wait for a process, CreateRemoteThread(LoadLibraryW)
  Host.exe           a synthetic target that sleeps
  probe.dll          a DLL whose DllMain appends a line to $env:DRELAY_PROBE_LOG

  The toolset is discovered the same way hook\build.ps1 does it: vswhere finds the
  newest Visual Studio with the x64 C++ tools, and vcvars64.bat sets the
  environment.  The measured toolset is printed, because "which compiler built
  this" belongs in the log and not in someone's memory.

  Output: hook\obj\native\bin\
  Nothing is written outside hook\obj\native\ and hook\tools\native\.

  Usage: .\build.ps1 [-Clean]
#>
[CmdletBinding()]
param([switch]$Clean)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$objRoot = Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $here))) 'obj\native'
$bin = Join-Path $objRoot 'bin'

if ($Clean -and (Test-Path -LiteralPath $bin)) { Remove-Item -LiteralPath $bin -Recurse -Force }
New-Item -ItemType Directory -Force -Path $bin | Out-Null

# --- toolset ---------------------------------------------------------------
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path -LiteralPath $vswhere)) { throw "vswhere.exe not found: $vswhere" }
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { $vsPath = & $vswhere -latest -products * -property installationPath }
if (-not $vsPath) { throw 'no Visual Studio installation found' }
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvars64.bat not found under $vsPath" }
Write-Host "toolset   : $vsPath" -ForegroundColor Cyan

# --- build -----------------------------------------------------------------
$log = Join-Path $objRoot 'build.log'
if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }

# cl.exe is driven from a batch file so that vcvars is in scope; each target is one
# line so a failure names the target that failed.
$targets = @(
    @{ name = 'NativeInject.exe'; args = "/nologo /std:c++17 /EHsc /W4 /O2 /MT /DUNICODE /D_UNICODE NativeInject.cpp /link /SUBSYSTEM:CONSOLE /OUT:$bin\NativeInject.exe" },
    @{ name = 'Host.exe';         args = "/nologo /std:c++17 /EHsc /W4 /O2 /MT /DUNICODE /D_UNICODE Host.cpp /link /SUBSYSTEM:CONSOLE /OUT:$bin\Host.exe" },
    @{ name = 'probe.dll';        args = "/nologo /std:c++17 /EHsc /W4 /O2 /MT /LD /DUNICODE /D_UNICODE probe.cpp /link /DLL /OUT:$bin\probe.dll" }
)

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("pushd `"$here`"")
$lines.Add("call `"$vcvars`" >nul 2>&1 || exit 90")
foreach ($t in $targets) {
    $lines.Add("echo === $($t.name) ===>> `"$log`"")
    $lines.Add("cl.exe $($t.args) >> `"$log`" 2>&1 || exit 91")
}
$lines.Add('popd')
$lines.Add('exit 0')

$bat = Join-Path $objRoot 'build.bat'
Set-Content -LiteralPath $bat -Value ($lines -join "`r`n") -Encoding ascii
Write-Host "build log : $log"
& cmd.exe /c $bat
$rc = $LASTEXITCODE
if ($rc -ne 0) {
    Write-Host "BUILD FAILED (rc=$rc); tail of log:" -ForegroundColor Red
    Get-Content -LiteralPath $log -Tail 40 | ForEach-Object { Write-Host $_ }
    exit 1
}

Write-Host ''
Get-ChildItem -LiteralPath $bin | Select-Object Name, Length | Format-Table -AutoSize
Write-Host 'build OK' -ForegroundColor Green
