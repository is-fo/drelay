# Inject-Dll.ps1 -- LoadLibraryW injection from the calling shell's own token.
#
# Written because DSH's spawned helper EXEs are denied OpenProcess (error 5) while the
# pwsh host has the rights. Measured working against 5.8.4 on 2026-12-07: the N1 probe
# loaded (thread exit 0x57ED0000) and measured 58.9 Hz. Loaded by the run scripts as
# `-Injector ps` through the same module (Drelay.Inject.psm1), so there is one
# implementation of the injection and not two.
#
# This deliberately does NOT check elevation. If the target is higher integrity than this
# shell, OpenProcess fails and the caller must use an elevated broker the operator started.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][int] $TargetPid,
    [Parameter(Mandatory)][string] $DllPath
)

$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'Drelay.Inject.psm1') -Force
$result = Invoke-DllInjection -TargetPid $TargetPid -DllPath $DllPath
$result.Lines | ForEach-Object { Write-Host $_ }
if (-not $result.Ok) { exit 3 }
exit 0
