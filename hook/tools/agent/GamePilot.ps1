# GamePilot.ps1 -- focus, capture and drive the client's window with SendInput.
#
# Verified on 5.8.4 (2026-12-07): Escape -> main menu, PLAY -> character select,
# select + Play -> Nexus, WASD movement. A portal is entered by walking onto it;
# clicking it does nothing (measured).
#
# This is a primitive, not the pilot: there is no state estimation here. Use
# `%LOCALAPPDATA%\RippleStudio\Darza\logs\darza.log` ([Scene] Set to: ...) as the
# cheap state channel, and see docs/hook/aot/HANDOFF-AGENT-HOOK-DEV.md section 6.
[CmdletBinding()]
param(
    [string] $ProcessName = 'DarzasDominionGame',
    [switch] $Focus,
    [string] $Key,
    [int] $KeyHoldMs = 80,
    [switch] $Click,
    [int] $ClickX = 0,
    [int] $ClickY = 0,
    [switch] $ClickClient,      # ClickX/Y are client-area coords (1296x759 at the default window size)
    [switch] $Virtual,
    [int] $MoveX = 0,
    [int] $MoveY = 0,
    [string] $Shot,
    [int] $ShotDelayMs = 0
)

$ErrorActionPreference = 'Stop'
# Idempotent: a session that runs this script twice (or another script that does) must not
# die on "the type name 'DrelayGamePilot' already exists".  The dodge path no longer calls
# this script -- the autododge actuator needs no focus or synthetic input -- so this is a
# standalone capture/menu/drive primitive.
if (-not ('DrelayGamePilot' -as [type])) {
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class DrelayGamePilot {
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool f);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
  [DllImport("user32.dll")] public static extern short VkKeyScan(char c);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
  [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left,Top,Right,Bottom; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk; public ushort wScan; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Sequential)] public struct MOUSEINPUT { public int dx; public int dy; public uint mouseData; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Explicit)] public struct UNION { [FieldOffset(0)] public KEYBDINPUT ki; [FieldOffset(0)] public MOUSEINPUT mi; }
  [StructLayout(LayoutKind.Sequential)] public struct INPUT { public uint type; public UNION u; }
  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, INPUT[] inputs, int size);

  public static void Key(ushort vk, bool up) {
    INPUT[] a = new INPUT[1];
    a[0].type = 1;
    a[0].u.ki.wVk = vk;
    a[0].u.ki.wScan = (ushort)MapVirtualKey(vk, 0);
    a[0].u.ki.dwFlags = up ? 2u : 0u;
    SendInput(1, a, Marshal.SizeOf(typeof(INPUT)));
  }
  public static void Mouse(int dx, int dy, uint flags) {
    INPUT[] a = new INPUT[1];
    a[0].type = 0; a[0].u.mi.dx = dx; a[0].u.mi.dy = dy; a[0].u.mi.dwFlags = flags;
    SendInput(1, a, Marshal.SizeOf(typeof(INPUT)));
  }
  public static void MouseAbsVirtual(int x, int y) {
    int vx = GetSystemMetrics(76), vy = GetSystemMetrics(77);
    int vw = GetSystemMetrics(78), vh = GetSystemMetrics(79);
    int ax = (int)Math.Round((x - vx) * 65535.0 / (vw - 1));
    int ay = (int)Math.Round((y - vy) * 65535.0 / (vh - 1));
    Mouse(ax, ay, 0x8001u | 0x4000u);   // MOVE|ABSOLUTE|VIRTUALDESK
  }
}
"@
}

# Physical pixels throughout.  At 200 % display scaling a DPI-unaware pwsh sees
# GetWindowRect in logical units while CopyFromScreen/SetCursorPos use the desktop
# ones, so a capture of the game window silently showed the window *behind* it and
# clicks landed in the wrong place.  Measured on the 2026-12-08 machine (2880x1800,
# 1304x784 window).  Declaring awareness makes every coordinate physical and
# consistent; the game's client area is 1296x759 at this window size.
[void][DrelayGamePilot]::SetProcessDPIAware()

$p = Get-Process $ProcessName -ErrorAction Stop | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if (-not $p) { throw "no $ProcessName with a window" }
$h = $p.MainWindowHandle

if ($Focus) {
    $fg = [DrelayGamePilot]::GetForegroundWindow()
    $fpid = 0; $ftid = [DrelayGamePilot]::GetWindowThreadProcessId($fg, [ref]$fpid)
    $cur = [DrelayGamePilot]::GetCurrentThreadId()
    [DrelayGamePilot]::AttachThreadInput($cur, $ftid, $true) | Out-Null
    [DrelayGamePilot]::ShowWindow($h, 9) | Out-Null
    [DrelayGamePilot]::BringWindowToTop($h) | Out-Null
    [DrelayGamePilot]::SetForegroundWindow($h) | Out-Null
    [DrelayGamePilot]::AttachThreadInput($cur, $ftid, $false) | Out-Null
    Start-Sleep -Milliseconds 300
}

if ($MoveX -ne 0 -or $MoveY -ne 0) {
    [DrelayGamePilot]::Mouse($MoveX, $MoveY, 1)   # MOUSEEVENTF_MOVE
    Start-Sleep -Milliseconds 100
}

if ($Click) {
    $cx = $ClickX; $cy = $ClickY
    if ($ClickClient) {
        $q0 = New-Object DrelayGamePilot+POINT
        $q0.X = $ClickX; $q0.Y = $ClickY
        [DrelayGamePilot]::ClientToScreen($h, [ref]$q0) | Out-Null
        $cx = $q0.X; $cy = $q0.Y
    }
    if ($Virtual) {
        [DrelayGamePilot]::MouseAbsVirtual($cx, $cy)
    } else {
        [DrelayGamePilot]::SetCursorPos($cx, $cy) | Out-Null
    }
    Start-Sleep -Milliseconds 200
    $q = New-Object DrelayGamePilot+POINT
    [DrelayGamePilot]::GetCursorPos([ref]$q) | Out-Null
    Write-Host "cursor at $($q.X),$($q.Y)"
    [DrelayGamePilot]::Mouse(0, 0, 2)   # LEFTDOWN
    Start-Sleep -Milliseconds 100
    [DrelayGamePilot]::Mouse(0, 0, 4)   # LEFTUP
}

if ($Key) {
    $vk = ([DrelayGamePilot]::VkKeyScan([char]$Key)) -band 0xFF
    [DrelayGamePilot]::Key([ushort]$vk, $false)
    Start-Sleep -Milliseconds $KeyHoldMs
    [DrelayGamePilot]::Key([ushort]$vk, $true)
    Write-Host "sent key '$Key' vk=$vk"
}

if ($Shot) {
    if ($ShotDelayMs -gt 0) { Start-Sleep -Milliseconds $ShotDelayMs }
    Add-Type -AssemblyName System.Drawing
    $r = New-Object DrelayGamePilot+RECT
    [DrelayGamePilot]::GetWindowRect($h, [ref]$r) | Out-Null
    $w = $r.Right - $r.Left; $ht = $r.Bottom - $r.Top
    $bmp = New-Object System.Drawing.Bitmap $w, $ht
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($r.Left, $r.Top, 0, 0, $bmp.Size)
    $bmp.Save($Shot, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    Write-Host "saved $Shot ($w x $ht at $($r.Left),$($r.Top))"
}
