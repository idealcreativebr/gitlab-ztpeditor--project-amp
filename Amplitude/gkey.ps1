param(
    [string]$Keys = "ENTER,X,X,X",   # comma-separated: ENTER,X,Z,C,V,UP,DOWN,LEFT,RIGHT,Q,E,SELECT
    [int]$GapMs = 25000,             # wait between presses
    [string]$Proc = "ps2EntryRunner"
)
# Sends pad input into an already-running ps2EntryRunner, for a run whose -Keys plan has run out.
# Same mechanism as drive_boot.ps1: focus, click once (raylib only sees keys with focus), then a
# 700 ms scancode press.
Add-Type -AssemblyName System.Windows.Forms
$sig = @"
[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);
[DllImport("user32.dll")] public static extern bool SetCursorPos(int X, int Y);
[DllImport("user32.dll")] public static extern void mouse_event(uint dwFlags, uint dx, uint dy, uint dwData, UIntPtr dwExtraInfo);
[DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
[DllImport("user32.dll")] public static extern uint MapVirtualKey(uint uCode, uint uMapType);
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left; public int Top; public int Right; public int Bottom; }
"@
Add-Type -Namespace GKey -Name Ui -MemberDefinition $sig

$vk = @{ ENTER = 0x0D; X = 0x58; Z = 0x5A; C = 0x43; V = 0x56; UP = 0x26; DOWN = 0x28;
         LEFT = 0x25; RIGHT = 0x27; Q = 0x51; E = 0x45; SELECT = 0xA1 }

$p = Get-Process -Name $Proc -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $p) { Write-Output "no $Proc running"; exit 1 }
$shell = New-Object -ComObject wscript.shell

foreach ($name in ($Keys -split ',' | Where-Object { $_ })) {
    $key = $name.Trim().ToUpper()
    if (-not $vk.ContainsKey($key)) { Write-Output "unknown key $key"; continue }
    $p.Refresh()
    if ($p.HasExited) { Write-Output "process exited"; break }
    $shell.AppActivate($p.Id) | Out-Null
    Start-Sleep -Milliseconds 300
    $r = New-Object GKey.Ui+RECT
    [GKey.Ui]::GetWindowRect($p.MainWindowHandle, [ref]$r) | Out-Null
    [GKey.Ui]::SetCursorPos([int](($r.Left + $r.Right) / 2), [int](($r.Top + $r.Bottom) / 2)) | Out-Null
    [GKey.Ui]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 60
    [GKey.Ui]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 200
    $code = $vk[$key]
    $scan = [byte][GKey.Ui]::MapVirtualKey($code, 0)
    [GKey.Ui]::keybd_event([byte]$code, $scan, 0x8, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 700
    [GKey.Ui]::keybd_event([byte]$code, $scan, 0xA, [UIntPtr]::Zero)
    Write-Output ("pressed {0} at {1:HH:mm:ss}" -f $key, (Get-Date))
    Start-Sleep -Milliseconds $GapMs
}
