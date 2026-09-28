param([string]$Name = "heapfix", [int]$Seconds = 40, [string]$DumpFrames = "", [int]$DumpEvery = 60, [int]$CallProfile = 0, [switch]$DumpVram, [string]$Elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58", [string]$CdImage = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso")
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Boots the recompiled Amplitude with RPC tracing, closes the window gracefully so stdout flushes.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$elf = $Elf
$dir = "G:\Coding\PS2Recomp\Amplitude"
$err = Join-Path $dir "$Name.log"
$out = "$err.out"
Add-Type @"
using System; using System.Runtime.InteropServices;
public class BootWin { [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
"@
if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
    Write-Output "a ps2EntryRunner is already running (the user?) - not starting"
    exit 1
}
$env:PS2X_RPC_TRACE = "1"
$env:PS2X_CD_IMAGE = $CdImage
if ($DumpVram) { $env:PS2X_DUMP_VRAM = "1" } else { Remove-Item Env:PS2X_DUMP_VRAM -ErrorAction SilentlyContinue }
if ($CallProfile -gt 0) { $env:PS2X_CALL_PROFILE = "$CallProfile" } else { Remove-Item Env:PS2X_CALL_PROFILE -ErrorAction SilentlyContinue }
if ($DumpFrames) { New-Item -ItemType Directory -Force $DumpFrames | Out-Null; $env:PS2X_DUMP_FRAMES = $DumpFrames; $env:PS2X_DUMP_FRAMES_EVERY = "$DumpEvery" } else { Remove-Item Env:PS2X_DUMP_FRAMES -ErrorAction SilentlyContinue }
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" -RedirectStandardOutput $out -RedirectStandardError $err -PassThru -WorkingDirectory $dir
Start-Sleep -Seconds $Seconds
$p.Refresh()
$exitedEarly = $p.HasExited
if (-not $p.HasExited) {
    [void][BootWin]::PostMessage($p.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
    if (-not $p.WaitForExit(10000)) { $p.Kill(); $p.WaitForExit(5000) | Out-Null; Write-Output "had to kill (stdout may be truncated)" }
}
Write-Output "exited early: $exitedEarly  exit code: $($p.ExitCode)"
Write-Output "stderr bytes: $((Get-Item $err).Length)  stdout bytes: $((Get-Item $out).Length)"
