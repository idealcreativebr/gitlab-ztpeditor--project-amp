param([string]$Name = "stack", [int]$Wait = 115, [int]$Samples = 2, [int]$Gap = 8, [string]$Elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58", [string]$CdImage = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso")
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Boots the recompiled game, then snapshots native stacks of all threads with cdb (noninvasive attach).
# Use it when the guest stalls inside a runtime call (watchdog "STALL" with a fixed live_pc).
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$cdb = "C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe"
$err = Join-Path $dir "$Name.log"
$out = "$err.out"
Add-Type @"
using System; using System.Runtime.InteropServices;
public class StackWin { [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
"@
$env:PS2X_CD_IMAGE = $CdImage
Remove-Item Env:PS2X_DUMP_FRAMES -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_CALL_PROFILE -ErrorAction SilentlyContinue
$p = Start-Process -FilePath $exe -ArgumentList "`"$Elf`"" -RedirectStandardOutput $out -RedirectStandardError $err -PassThru -WorkingDirectory $dir
Start-Sleep -Seconds $Wait
for ($i = 0; $i -lt $Samples; $i++) {
    $stackFile = Join-Path $dir "$Name.stacks$i.txt"
    & $cdb -pv -p $p.Id -y "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo" -c ".lines -e; ~*k 40; qd" > $stackFile 2>&1
    Start-Sleep -Seconds $Gap
}
$p.Refresh()
if (-not $p.HasExited) {
    [void][StackWin]::PostMessage($p.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
    if (-not $p.WaitForExit(10000)) { $p.Kill() }
}
Write-Output "done"
