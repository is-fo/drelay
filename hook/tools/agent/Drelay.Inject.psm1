# Drelay.Inject.psm1 -- LoadLibraryW injection from the calling shell's own token,
# as a FUNCTION, so a run script can use it without spawning anything.
#
# Why this exists (measured 2026-12-07, docs/hook/HANDOFF-AGENT-HOOK-DEV.md section 3):
# a helper EXE spawned by the harness is denied OpenProcess (error 5) while the same
# call from the pwsh host succeeds.  Every run script that shells out to
# NativeInject.exe therefore fails under DSH, with a message that looks like a hook
# fault.  `Invoke-DllInjection` is the same injection the working agent primitive
# does, packaged so `-Injector ps` is a first-class mode of the run scripts.
#
# It deliberately does NOT check elevation.  If the target is a higher integrity than
# this shell, OpenProcess fails and the caller is told the Win32 error -- which is the
# honest answer ("the target is higher integrity"), not a guess about UAC.

$script:DrelayInjectType = $null

function Get-DrelayInjectType {
    if ($script:DrelayInjectType) { return $script:DrelayInjectType }
    if (-not ('DrelayInject' -as [type])) {
        Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class DrelayInject {
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr OpenProcess(uint a, bool inh, int pid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr VirtualAllocEx(IntPtr p, IntPtr addr, IntPtr size, uint type, uint prot);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool WriteProcessMemory(IntPtr p, IntPtr addr, byte[] buf, IntPtr size, out IntPtr written);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr CreateRemoteThread(IntPtr p, IntPtr sa, IntPtr stack, IntPtr start, IntPtr param, uint flags, out uint tid);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool GetExitCodeThread(IntPtr h, out uint code);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr GetModuleHandle(string name);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern IntPtr GetProcAddress(IntPtr m, string name);
  [DllImport("kernel32.dll", SetLastError=true)] public static extern bool VirtualFreeEx(IntPtr p, IntPtr addr, IntPtr size, uint type);
}
"@
    }
    $script:DrelayInjectType = [DrelayInject]
    return $script:DrelayInjectType
}

function Invoke-DllInjection {
    <#
    .SYNOPSIS
        Inject a DLL into a running process with LoadLibraryW + CreateRemoteThread.
    .OUTPUTS
        A pscustomobject with Ok, LoadedBase, Error and Lines (the transcript lines).
    #>
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][int] $TargetPid,
        [Parameter(Mandatory)][string] $DllPath,
        [int] $TimeoutMs = 15000
    )

    $lines = [System.Collections.Generic.List[string]]::new()
    $lines.Add('injector   : ps (LoadLibraryW from this shell''s token)')
    $lines.Add("target     : pid $TargetPid")

    if (-not (Test-Path -LiteralPath $DllPath)) {
        $lines.Add("result: FAIL no such DLL: $DllPath")
        return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = "no such DLL: $DllPath"; Lines = $lines.ToArray() }
    }
    $full = (Resolve-Path -LiteralPath $DllPath).Path
    $lines.Add("dll        : $full")

    $t = Get-DrelayInjectType
    $PROCESS_ALL_ACCESS = 0x1F0FFF
    $MEM_COMMIT_RESERVE = 0x3000
    $PAGE_READWRITE = 0x04

    $proc = $t::OpenProcess($PROCESS_ALL_ACCESS, $false, $TargetPid)
    if ($proc -eq [IntPtr]::Zero) {
        $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        $lines.Add("OpenProcess -> failed, error $err")
        $lines.Add("result: FAIL OpenProcess failed: error $err")
        return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = "OpenProcess failed: error $err"; Lines = $lines.ToArray() }
    }
    $lines.Add('OpenProcess -> handle')

    $remote = [IntPtr]::Zero
    $th = [IntPtr]::Zero
    try {
        $bytes = [Text.Encoding]::Unicode.GetBytes($full + [char]0)
        # SIZE_T parameters are declared IntPtr, not UIntPtr: Windows PowerShell 5.1
        # cannot cast an Int32 to UIntPtr ("Cannot convert the ... value ... to type
        # System.UIntPtr"), while IntPtr is a core type and converts in both 5.1 and 7.
        $remote = $t::VirtualAllocEx($proc, [IntPtr]::Zero, [IntPtr]$bytes.Length, $MEM_COMMIT_RESERVE, $PAGE_READWRITE)
        if ($remote -eq [IntPtr]::Zero) {
            $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            $lines.Add("result: FAIL VirtualAllocEx failed: error $err")
            return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = "VirtualAllocEx failed: error $err"; Lines = $lines.ToArray() }
        }
        $written = [IntPtr]::Zero
        if (-not $t::WriteProcessMemory($proc, $remote, $bytes, [IntPtr]$bytes.Length, [ref]$written)) {
            $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            $lines.Add("result: FAIL WriteProcessMemory failed: error $err")
            return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = "WriteProcessMemory failed: error $err"; Lines = $lines.ToArray() }
        }
        $k32 = $t::GetModuleHandle('kernel32.dll')
        $load = $t::GetProcAddress($k32, 'LoadLibraryW')
        if ($load -eq [IntPtr]::Zero) {
            $lines.Add('result: FAIL GetProcAddress(kernel32!LoadLibraryW) failed')
            return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = 'GetProcAddress failed'; Lines = $lines.ToArray() }
        }
        $tid = 0
        $th = $t::CreateRemoteThread($proc, [IntPtr]::Zero, [IntPtr]::Zero, $load, $remote, 0, [ref]$tid)
        if ($th -eq [IntPtr]::Zero) {
            $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
            $lines.Add("result: FAIL CreateRemoteThread failed: error $err")
            return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = "CreateRemoteThread failed: error $err"; Lines = $lines.ToArray() }
        }
        [void]$t::WaitForSingleObject($th, [uint32]$TimeoutMs)
        $code = [uint32]0
        [void]$t::GetExitCodeThread($th, [ref]$code)
        if ($code -eq 0) {
            $lines.Add('LoadLibraryW -> 0x00000000 (the DLL did not load; see the game''s log)')
            $lines.Add('result: FAIL LoadLibraryW returned 0')
            return [pscustomobject]@{ Ok = $false; LoadedBase = $null; Error = 'LoadLibraryW returned 0'; Lines = $lines.ToArray() }
        }
        $lines.Add(('LoadLibraryW -> 0x{0:X8}' -f $code))
        $lines.Add('result: PASS')
        return [pscustomobject]@{ Ok = $true; LoadedBase = [uint64]$code; Error = $null; Lines = $lines.ToArray() }
    }
    finally {
        if ($remote -ne [IntPtr]::Zero) { [void]$t::VirtualFreeEx($proc, $remote, [IntPtr]0, 0x8000) }
        if ($th -ne [IntPtr]::Zero) { [void]$t::CloseHandle($th) }
        [void]$t::CloseHandle($proc)
    }
}

Export-ModuleMember -Function Invoke-DllInjection, Get-DrelayInjectType
