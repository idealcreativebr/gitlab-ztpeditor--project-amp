param(
    [string]$Name = "shots",
    [int[]]$At = @(80, 95),        # seconds after boot to capture the window
    [string]$Settings = "",        # a ps2x_settings.ini to boot with (copied to a private path)
    [string[]]$ExtraEnv = @(),     # "NAME=VALUE" pairs
    [int]$MaximizeAt = 0,          # seconds after boot to maximise the window (0 = never)
    [string]$ElfPath = ""          # another ELF (its folder is the disc root; PS2X_CD_IMAGE via -ExtraEnv)
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Session 18: boots into attract mode and saves screenshots of the game WINDOW (what the player
# sees - at the internal resolution and aspect the settings choose), unlike PS2X_DUMP_FRAMES,
# which is native-sized by design. Brings the window to the front for each capture.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
if ($ElfPath) { $elf = $ElfPath }
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public class ShotWin {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr c);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
}
"@
# Per-monitor DPI aware, so window rectangles and the screen copy are both physical pixels (a
# DPI-unaware PowerShell gets virtualised coordinates and captures the wrong region).
[void][ShotWin]::SetProcessDpiAwarenessContext([IntPtr](-4))
# Never kills other runners: the user may be playing (session 18 closed one of theirs by doing so).
if (Get-Process ps2EntryRunner -ErrorAction SilentlyContinue) {
    Write-Output "a ps2EntryRunner is already running (the user may be playing) - not starting another"
    exit 1
}
$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
if ($Settings) {
    $private = Join-Path $dir "$Name.settings.ini"
    Copy-Item $Settings $private -Force
    $env:PS2X_SETTINGS = $private
}
foreach ($kv in $ExtraEnv) {
    $i = $kv.IndexOf('=')
    if ($i -gt 0) { Set-Item -Path ("Env:" + $kv.Substring(0, $i)) -Value $kv.Substring($i + 1) }
}
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" -PassThru -WorkingDirectory $dir `
    -RedirectStandardOutput (Join-Path $dir "$Name.log.out") -RedirectStandardError (Join-Path $dir "$Name.log")
$start = Get-Date
foreach ($t in $At) {
    if ($MaximizeAt -gt 0 -and $t -ge $MaximizeAt -and -not $maximized) {
        $mw = $MaximizeAt - ((Get-Date) - $start).TotalSeconds
        if ($mw -gt 0) { Start-Sleep -Seconds $mw }
        [void][ShotWin]::ShowWindow($p.MainWindowHandle, 3)  # SW_MAXIMIZE
        $maximized = $true
        Write-Output "maximised"
    }
    $wait = $t - ((Get-Date) - $start).TotalSeconds
    if ($wait -gt 0) { Start-Sleep -Seconds $wait }
    $p.Refresh()
    if ($p.HasExited) { Write-Output "exited early"; break }
    $h = $p.MainWindowHandle
    [void][ShotWin]::SetForegroundWindow($h)
    Start-Sleep -Milliseconds 400
    $r = New-Object ShotWin+RECT
    [void][ShotWin]::GetClientRect($h, [ref]$r)
    $pt = New-Object ShotWin+POINT
    [void][ShotWin]::ClientToScreen($h, [ref]$pt)
    $w = $r.R - $r.L; $hh = $r.B - $r.T
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($pt.X, $pt.Y, 0, 0, $bmp.Size)
    $out = Join-Path $dir "$Name`_$t.png"
    $bmp.Save($out, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    Write-Output "saved $out ($w x $hh)"
}
$p.Refresh()
if (-not $p.HasExited) {
    [void][ShotWin]::PostMessage($p.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
    if (-not $p.WaitForExit(10000)) { $p.Kill() }
}
foreach ($v in @('PS2X_SKIP_MOVIE','PS2X_ATTRACT_MS','PS2X_SETTINGS')) { Remove-Item "Env:$v" -ErrorAction SilentlyContinue }
