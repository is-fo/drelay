# Read-Memory.ps1 -- read a range of the running game's memory from THIS shell.
#
# The primitive every N2 read needs, and the reason it is a script and not a helper EXE:
# a spawned helper is denied OpenProcess under this harness, while the pwsh host is not
# (docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md section 3.1).  It reads and prints; it never writes.
#
# USAGE
#   .\Read-Memory.ps1 -Pid 1234 -Rva 0x5ce2fc8 -Length 64
#   .\Read-Memory.ps1 -Pid 1234 -Rva 0x5ce2f70 -Length 768 -Dword
#   .\Read-Memory.ps1 -Pid 1234 -Rva 0x5ce2fc8 -Length 4 -Raw
#
# -Rva is an RVA inside DarzasDominionGame.exe; -Va reads an absolute address instead.
# A readable-but-wrong address is the failure mode this script must make visible: it
# reports every non-zero dword with its offset, so a zero field is distinguishable from
# an unreadable one (which fails loudly with the Win32 error).
[CmdletBinding()]
param(
    [Alias("Pid")][Parameter(Mandatory)][int] $ProcessId,
    [string] $Rva = '',
    [string] $Va = '',
    [int] $Length = 64,
    [switch] $Dword,
    [switch] $Qword,
    [switch] $Raw
)

$ErrorActionPreference = 'Stop'

if (-not ('DrelayMemRead' -as [type])) {
    Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class DrelayMemRead {
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint a, bool inh, int pid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool ReadProcessMemory(IntPtr p, IntPtr addr, byte[] buf, UIntPtr size, out UIntPtr read);
  [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
}
"@
}

$proc = Get-Process -Id $ProcessId -ErrorAction Stop
$base = [uint64]$proc.MainModule.BaseAddress.ToInt64()

function Convert-Hex([string] $s) {
    if (-not $s) { return [uint64]0 }
    return [Convert]::ToUInt64(($s -replace '^0x', ''), 16)
}

if ($Va) { $address = Convert-Hex $Va }
elseif ($Rva) { $address = $base + (Convert-Hex $Rva) }
else { throw 'give -Rva or -Va' }

$h = [DrelayMemRead]::OpenProcess(0x1F0FFF, $false, $ProcessId)
if ($h -eq [IntPtr]::Zero) {
    throw "OpenProcess(pid $ProcessId) failed: error $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
}
try {
    $buf = New-Object byte[] $Length
    $n = [UIntPtr]::new([uint32]0)
    $ok = [DrelayMemRead]::ReadProcessMemory($h, [IntPtr][int64]$address, $buf, [UIntPtr]::new([uint32]$Length), [ref]$n)
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    if (-not $ok) { throw ("ReadProcessMemory(0x{0:X}) failed: error {1}" -f $address, $err) }

    Write-Host ("pid {0}, module base 0x{1:X}, read 0x{2:X} ({3} bytes)" -f $ProcessId, $base, $address, $n.ToUInt64())
    if ($Raw) {
        Write-Host ([BitConverter]::ToString($buf))
        return
    }
    if ($Qword) {
        for ($i = 0; $i + 8 -le $Length; $i += 8) {
            $v = [BitConverter]::ToUInt64($buf, $i)
            Write-Host ("  +0x{0:X3}  {1,20}  0x{1:X}" -f $i, $v)
        }
        return
    }
    # Default: dwords, non-zero only unless -Dword asks for every cell.
    for ($i = 0; $i + 4 -le $Length; $i += 4) {
        $v = [BitConverter]::ToInt32($buf, $i)
        if ($Dword -or $v -ne 0) {
            Write-Host ("  +0x{0:X3}  {1}" -f $i, $v)
        }
    }
}
finally {
    [void][DrelayMemRead]::CloseHandle($h)
}

