param(
    [string]$Name = "release",
    [int]$Seconds = 90,
    [string]$Disc = "",            # PS2X_DISC: an image path or drive:<letter>; empty = the setup screen decides
    [string]$UserData = "",        # PS2X_USERDATA (default: a fresh folder in the scratch area)
    [string[]]$Env = @(),          # extra "NAME=VALUE" pairs
    [string[]]$ExeArgs = @(),      # e.g. --choose-disc (not "-Args": that is PowerShell's automatic $args)
    [int[]]$ShotsAt = @(),         # seconds after start to screenshot the window
    [string]$Exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Session 22: boots the RELEASE layout - no ELF argument, the game read from a disc image or drive,
# saves/settings in a user data folder - the way a player's copy starts.
$dir = "G:\Coding\PS2Recomp\Amplitude"
if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
    Write-Output "a ps2EntryRunner is already running - not starting (close it first)"
    exit 1
}
if (-not $UserData) { $UserData = Join-Path $dir "release_userdata_$Name" }
New-Item -ItemType Directory -Force $UserData | Out-Null
$set = @('PS2X_USERDATA', 'PS2X_DISC', 'PS2X_CD_IMAGE')
$env:PS2X_USERDATA = $UserData
if ($Disc) { $env:PS2X_DISC = $Disc } elseif (Test-Path Env:PS2X_DISC) { Remove-Item Env:PS2X_DISC }
if (Test-Path Env:PS2X_CD_IMAGE) { Remove-Item Env:PS2X_CD_IMAGE }
foreach ($kv in $Env) {
    $i = $kv.IndexOf('=')
    if ($i -gt 0) { Set-Item -Path ("Env:" + $kv.Substring(0, $i)) -Value $kv.Substring($i + 1); $set += $kv.Substring(0, $i) }
}
$log = Join-Path $dir "$Name.log"
$startArgs = @{ FilePath = $Exe; RedirectStandardOutput = "$log.out"; RedirectStandardError = $log; PassThru = $true; WorkingDirectory = $dir }
if ($ExeArgs.Count -gt 0) { $startArgs.ArgumentList = $ExeArgs }
$p = Start-Process @startArgs
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class RelWin {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr c);
}
"@
[void][RelWin]::SetProcessDpiAwarenessContext([IntPtr](-4))
$elapsed = 0
foreach ($t in ($ShotsAt | Sort-Object)) {
    Start-Sleep -Seconds ($t - $elapsed); $elapsed = $t
    $p.Refresh()
    if ($p.HasExited) { break }
    $r = New-Object RelWin+RECT
    [void][RelWin]::GetWindowRect($p.MainWindowHandle, [ref]$r)
    $w = $r.R - $r.L; $h = $r.B - $r.T
    if ($w -gt 0 -and $h -gt 0) {
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size)
        $shot = Join-Path $dir "${Name}_$t.png"
        $bmp.Save($shot); $g.Dispose(); $bmp.Dispose()
        Write-Output "saved $shot"
    }
}
if ($Seconds -gt $elapsed) { Start-Sleep -Seconds ($Seconds - $elapsed) }
$p.Refresh()
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in $set) { if (Test-Path "Env:$v") { Remove-Item "Env:$v" } }
Write-Output "$Name done"
