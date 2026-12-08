# build.ps1 -- builds DrelayState.dll and its offline host.
#
# Same toolchain discovery and warning bar as ../Gate1Probe/build.ps1: this code
# runs inside the game, so /W4 /WX is not negotiable.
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

$common = '/nologo /W4 /WX /MD /O2 /GS /guard:cf /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE'

$objSlash = ($obj -replace '\\', '/') + '/'
$binSlash = ($bin -replace '\\', '/') + '/'
$hereSlash = ($here -replace '\\', '/') + '/'

Invoke-Cl ('cl ' + $common + ' /LD /Fe:"' + $binSlash + 'DrelayState.dll" ' +
           '/Fo:"' + $objSlash + 'state.obj" /Fd:"' + $objSlash + 'state.pdb" /MAP:"' + $objSlash + 'DrelayState.map" ' +
           '"' + $hereSlash + 'StateProbe.cpp" user32.lib') 'probe'

Invoke-Cl ('cl ' + $common + ' /Fe:"' + $binSlash + 'StateHost.exe" ' +
           '/Fo:"' + $objSlash + 'host.obj" /Fd:"' + $objSlash + 'host.pdb" ' +
           '"' + $hereSlash + 'StateHost.c" ws2_32.lib') 'host'

$dll = Get-Item -LiteralPath (Join-Path $bin 'DrelayState.dll')
$exe = Get-Item -LiteralPath (Join-Path $bin 'StateHost.exe')
Write-Host ("built {0} ({1} bytes)" -f $dll.FullName, $dll.Length) -ForegroundColor Green
Write-Host ("built {0} ({1} bytes)" -f $exe.FullName, $exe.Length) -ForegroundColor Green
