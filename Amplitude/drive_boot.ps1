param(
    [string]$Name = "drive",
    [int]$Seconds = 240,
    [string]$DumpFrames = "",
    [int]$DumpEvery = 10,
    [string]$Keys = "",          # e.g. "120:ENTER,150:X,160:DOWN" - seconds:key
    [switch]$SkipMovie
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Boots the recompiled game like run_boot.ps1 and presses keys at the given times, so the front end
# can be driven (Enter = START, X = Cross, arrows = D-pad; see Stubs/Pad.cpp).
Add-Type -AssemblyName System.Windows.Forms
$sig = @"
[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);
[DllImport("user32.dll")] public static extern bool SetCursorPos(int X, int Y);
[DllImport("user32.dll")] public static extern void mouse_event(uint dwFlags, uint dx, uint dy, uint dwData, UIntPtr dwExtraInfo);
[DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
[DllImport("user32.dll")] public static extern uint MapVirtualKey(uint uCode, uint uMapType);
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left; public int Top; public int Right; public int Bottom; }
"@
Add-Type -Namespace DriveBoot -Name Ui -MemberDefinition $sig

$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$err = Join-Path $dir "$Name.log"
$out = "$err.out"

$env:PS2X_RPC_TRACE = "1"
$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
if ($SkipMovie) { $env:PS2X_SKIP_MOVIE = "1" } else { Remove-Item Env:PS2X_SKIP_MOVIE -ErrorAction SilentlyContinue }
if ($DumpFrames) {
    New-Item -ItemType Directory -Force $DumpFrames | Out-Null
    $env:PS2X_DUMP_FRAMES = $DumpFrames
    $env:PS2X_DUMP_FRAMES_EVERY = "$DumpEvery"
} else {
    Remove-Item Env:PS2X_DUMP_FRAMES -ErrorAction SilentlyContinue
}

$vk = @{ ENTER = 0x0D; X = 0x58; Z = 0x5A; C = 0x43; V = 0x56; UP = 0x26; DOWN = 0x28;
         LEFT = 0x25; RIGHT = 0x27; Q = 0x51; E = 0x45; SELECT = 0xA1 }

$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" -RedirectStandardOutput $out -RedirectStandardError $err -PassThru -WorkingDirectory $dir
$shell = New-Object -ComObject wscript.shell
$started = Get-Date

$plan = @()
foreach ($item in ($Keys -split ',' | Where-Object { $_ })) {
    $parts = $item -split ':'
    $plan += [pscustomobject]@{ At = [double]$parts[0]; Key = $parts[1].ToUpper(); Done = $false }
}

while (((Get-Date) - $started).TotalSeconds -lt $Seconds -and -not $p.HasExited) {
    Start-Sleep -Milliseconds 500
    $elapsed = ((Get-Date) - $started).TotalSeconds
    foreach ($step in $plan) {
        if (-not $step.Done -and $elapsed -ge $step.At) {
            $step.Done = $true
            $p.Refresh()
            $shell.AppActivate($p.Id) | Out-Null
            Start-Sleep -Milliseconds 300
            # a click first: the window only sees keys once it has focus
            $r = New-Object DriveBoot.Ui+RECT
            [DriveBoot.Ui]::GetWindowRect($p.MainWindowHandle, [ref]$r) | Out-Null
            [DriveBoot.Ui]::SetCursorPos([int](($r.Left + $r.Right) / 2), [int](($r.Top + $r.Bottom) / 2)) | Out-Null
            [DriveBoot.Ui]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero)
            Start-Sleep -Milliseconds 60
            [DriveBoot.Ui]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero)
            Start-Sleep -Milliseconds 200
            $code = $vk[$step.Key]
            $scan = [byte][DriveBoot.Ui]::MapVirtualKey($code, 0)
            [DriveBoot.Ui]::keybd_event([byte]$code, $scan, 0x8, [UIntPtr]::Zero)
            Start-Sleep -Milliseconds 700
            [DriveBoot.Ui]::keybd_event([byte]$code, $scan, 0xA, [UIntPtr]::Zero)
            Write-Output ("pressed {0} at t+{1:N0}s" -f $step.Key, $elapsed)
        }
    }
}

$p.Refresh()
if (-not $p.HasExited) {
    Add-Type @"
using System; using System.Runtime.InteropServices;
public class DriveWin { [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
"@
    [void][DriveWin]::PostMessage($p.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
    if (-not $p.WaitForExit(10000)) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
}
Write-Output "exit code: $($p.ExitCode)  stderr bytes: $((Get-Item $err).Length)"
