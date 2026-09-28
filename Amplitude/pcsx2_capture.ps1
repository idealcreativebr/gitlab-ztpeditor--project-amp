param(
    [int]$BootWait = 55,
    # Tokens sent in order, ~1.8 s apart. Stock Pad1 is a keyboard profile: x = Cross,
    # {ENTER} = Start, {DOWN}/{UP} = d-pad. The default sequence clears Amplitude's two
    # memory-card prompts ("unformatted, format?" -> NO, then "72 kb free" -> CONTINUE) and then
    # taps Cross enough times to skip the logos and the intro FMV.
    [string]$Sequence = "x,x,{DOWN},x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x,x",
    [int]$SettleWait = 20,
    [int]$CaptureSeconds = 70,
    [string]$Iso = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
)
# Boots Amplitude in PCSX2, drives past the memory-card prompts and the logo/FMV sequence, then
# records a video capture (video + audio) of whatever screen it settles on. That capture is the
# reference audio for AMPLITUDE_RECOMP.md 4 #85.
#
# In PCSX2.ini this needs: ToggleVideoCapture bound to F11, EnableVideoCapture/EnableAudioCapture
# true, and an AudioCaptureCodec the bundled avcodec actually has - "Failed to find audio encoder"
# in emulog.txt means that codec is missing (pcm_s16le works, and is lossless).
$exe = "W:\Emulators\PCSX2\pcsx2-qt.exe"
$videos = "$env:USERPROFILE\Documents\PCSX2\videos"
$snaps = "$env:USERPROFILE\Documents\PCSX2\snaps"
Add-Type -AssemblyName System.Windows.Forms
if (-not ("Fg" -as [type])) {
    # SetForegroundWindow on its own fails silently whenever the calling process does not already
    # own the foreground, which is most of the time from a script - and then every key goes
    # somewhere else. SwitchToThisWindow is not subject to that lock.
    Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public class Fg {
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern void SwitchToThisWindow(IntPtr h, bool alt);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
}
"@
}

$before = @(Get-ChildItem $videos -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
$p = Start-Process -FilePath $exe -ArgumentList '-fastboot', "`"$Iso`"" -PassThru
Start-Sleep -Seconds $BootWait
$p.Refresh()
if ($p.HasExited) { Write-Output "pcsx2 exited during boot"; exit 1 }

function Send-Pad([string]$k) {
    $h = $p.MainWindowHandle
    [void][Fg]::ShowWindow($h, 9)          # SW_RESTORE
    [Fg]::SwitchToThisWindow($h, $true)
    [void][Fg]::SetForegroundWindow($h)
    Start-Sleep -Milliseconds 400
    if ([Fg]::GetForegroundWindow() -ne $h) { Write-Output "  (warning: pcsx2 is not foreground)" }
    [System.Windows.Forms.SendKeys]::SendWait($k)
}

foreach ($token in $Sequence.Split(',')) {
    if ($token) { Send-Pad $token; Start-Sleep -Milliseconds 1500 }
}
Start-Sleep -Seconds $SettleWait

Send-Pad "{F8}"    # screenshot: proof of which screen was captured
Start-Sleep -Milliseconds 800
Send-Pad "{F11}"
Write-Output "capture started, recording $CaptureSeconds s"
Start-Sleep -Seconds $CaptureSeconds

Send-Pad "{F11}"
Start-Sleep -Seconds 4

$p.Refresh()
if (-not $p.HasExited) { $p.CloseMainWindow() | Out-Null; if (-not $p.WaitForExit(15000)) { $p.Kill() } }
Get-ChildItem $videos -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name } |
    Select-Object Name, Length, LastWriteTime
Write-Output "screenshot: $((Get-ChildItem $snaps -Filter *.png | Sort-Object LastWriteTime | Select-Object -Last 1).FullName)"
Select-String -Path "$env:USERPROFILE\Documents\PCSX2\logs\emulog.txt" -Pattern "GSCapture|audio encoder" |
    Select-Object -Last 4 | ForEach-Object { $_.Line }
