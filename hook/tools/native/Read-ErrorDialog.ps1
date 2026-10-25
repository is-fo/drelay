<#
  Read-ErrorDialog.ps1 -- launch the scratch copy with steam_appid.txt, wait for
  the second (self-relaunched) instance to put up its window, and dump the text of
  every child control in it. Answers "what is the error dialog actually saying?"
#>
[CmdletBinding()]
param(
    [int]$Seconds = 15,
    [string]$Dir = 'G:\coding\javamapp\drelay\hook\obj\native\launch-test'
)

$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class WinText
{
    delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr p);
    [DllImport("user32.dll")] static extern bool EnumChildWindows(IntPtr parent, EnumProc cb, IntPtr p);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);

    static string Text(IntPtr h)
    {
        var sb = new StringBuilder(4096);
        GetWindowTextW(h, sb, sb.Capacity);
        return sb.ToString();
    }

    static string Cls(IntPtr h)
    {
        var sb = new StringBuilder(256);
        GetClassNameW(h, sb, sb.Capacity);
        return sb.ToString();
    }

    public static List<string> Dump(uint want)
    {
        var outp = new List<string>();
        EnumWindows((h, l) =>
        {
            uint pid;
            GetWindowThreadProcessId(h, out pid);
            if (pid != want) return true;
            outp.Add(string.Format("WINDOW hwnd=0x{0:X} visible={1} class='{2}' text='{3}'",
                h.ToInt64(), IsWindowVisible(h), Cls(h), Text(h)));
            EnumChildWindows(h, (c, l2) =>
            {
                outp.Add(string.Format("   child hwnd=0x{0:X} visible={1} class='{2}' text='{3}'",
                    c.ToInt64(), IsWindowVisible(c), Cls(c), Text(c)));
                return true;
            }, IntPtr.Zero);
            return true;
        }, IntPtr.Zero);
        return outp;
    }
}
'@

$appIdPath = Join-Path $Dir 'steam_appid.txt'
Set-Content -LiteralPath $appIdPath -Value '1895130' -Encoding ascii -NoNewline

$before = @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | ForEach-Object Id)
$psi = New-Object Diagnostics.ProcessStartInfo
$psi.FileName = Join-Path $Dir 'DarzasDominionGame.exe'
$psi.WorkingDirectory = $Dir
$psi.UseShellExecute = $false
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = [Diagnostics.Process]::Start($psi)
Write-Host "spawned pid $($p.Id)"

$dumped = $false
while ($sw.Elapsed.TotalSeconds -lt $Seconds -and -not $dumped) {
    foreach ($q in @(Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id })) {
        $lines = [WinText]::Dump([uint32]$q.Id)
        if ($lines.Count -gt 0 -and ($lines | Where-Object { $_ -match "text='.+" })) {
            Write-Host ''
            Write-Host "--- windows of pid $($q.Id) at t=$([math]::Round($sw.Elapsed.TotalSeconds,2))s ---"
            $lines | ForEach-Object { Write-Host $_ }
            $dumped = $true
            break
        }
    }
    Start-Sleep -Milliseconds 300
}
if (-not $dumped) { Write-Host "no window text observed within $Seconds s" }

Get-Process DarzasDominionGame -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Id } | ForEach-Object {
    Write-Host "cleanup: killing pid $($_.Id)"; $_ | Stop-Process -Force -ErrorAction SilentlyContinue
}
Remove-Item -LiteralPath $appIdPath -Force -ErrorAction SilentlyContinue
