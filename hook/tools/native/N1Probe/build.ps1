# build.ps1 -- builds the N1 probe and its synthetic host.
#
# Deliberately separate from hook/build.ps1: that one builds the *hook* (MinHook,
# the managed bootstrap, the launcher) and is not expected to link against 5.8.3.
# The probe is the cheapest experiment in PLAN-NATIVE-HOOK.md §9 and it must stay
# buildable on its own.
#
#   .\build.ps1            # build both, into .\bin
#   .\build.ps1 -Clean
#
# Exit codes: 0 built, 1 build failed, 2 toolchain not found.
[CmdletBinding()]
param([switch] $Clean)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$bin = Join-Path $here 'bin'
$obj = Join-Path $here 'obj'

if ($Clean) {
    foreach ($d in @($bin, $obj)) {
        if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force }
    }
    Write-Host "cleaned"
    return
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path -LiteralPath $vswhere)) {
    Write-Host "vswhere.exe not found: install the Desktop development with C++ workload." -ForegroundColor Red
    exit 2
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { $vsPath = & $vswhere -latest -products * -property installationPath }
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $vcvars)) {
    Write-Host "vcvars64.bat not found under $vsPath" -ForegroundColor Red
    exit 2
}

New-Item -ItemType Directory -Force -Path $bin, $obj | Out-Null

function Invoke-Cl {
    param([string] $Command, [string] $Label)
    $bat = Join-Path $obj ('build-' + $Label + '.cmd')
    Set-Content -LiteralPath $bat -Encoding ASCII -Value @(
        '@echo off',
        ('call "' + $vcvars + '" >nul'),
        $Command,
        'exit /b %errorlevel%'
    )
    & cmd.exe /c $bat
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        Write-Host "$Label failed (exit $code)" -ForegroundColor Red
        exit 1
    }
}

# /W4 /WX on our own code, the same bar as the hook's sources: this runs inside
# another process's frame.
$common = '/nologo /W4 /WX /MD /O2 /GS /guard:cf /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE'

Invoke-Cl ('cl ' + $common + ' /LD /Fe:"' + (Join-Path $bin 'DrelayNativeProbe.dll') + '" ' +
           '/Fo:"' + (Split-Path -Leaf (Join-Path $obj 'probe.obj')) + '" ' +
           '/Fd:"' + (Join-Path $obj 'probe.pdb') + '" "' + (Join-Path $here 'DrelayNativeProbe.cpp') + '" ' +
           'advapi32.lib') 'probe'

Invoke-Cl ('cl ' + $common + ' /Fe:"' + (Join-Path $bin 'ProbeHost.exe') + '" ' +
           '/Fo:"' + (Split-Path -Leaf (Join-Path $obj 'host.obj')) + '" ' +
           '/Fd:"' + (Join-Path $obj 'host.pdb') + '" "' + (Join-Path $here 'ProbeHost.c') + '" ' +
           'ws2_32.lib') 'host'

# Both objects and PDBs land in $obj because /Fo and /Fd are absolute there, but
# cl is invoked from the current directory; move anything it dropped here.
Get-ChildItem -LiteralPath $here -Filter '*.obj' -ErrorAction SilentlyContinue |
    Move-Item -Destination $obj -Force
Get-ChildItem -LiteralPath $here -Filter '*.pdb' -ErrorAction SilentlyContinue |
    Move-Item -Destination $obj -Force

$dll = Get-Item -LiteralPath (Join-Path $bin 'DrelayNativeProbe.dll')
$exe = Get-Item -LiteralPath (Join-Path $bin 'ProbeHost.exe')
Write-Host ("built {0} ({1} bytes)" -f $dll.FullName, $dll.Length) -ForegroundColor Green
Write-Host ("built {0} ({1} bytes)" -f $exe.FullName, $exe.Length) -ForegroundColor Green
