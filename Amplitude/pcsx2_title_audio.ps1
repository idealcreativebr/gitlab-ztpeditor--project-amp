param(
    [int]$BootWait = 50,
    # pcsx2_attract.ps1's sequence: the memory-card prompts, then Start/Cross through the logos and
    # the intro FMV - it ends at the title screen.
    [string]$Sequence = "x,x,{DOWN},x,{ENTER},x,{ENTER},x,{ENTER},x,{ENTER},x,{ENTER},x",
    [int]$SettleSeconds = 5,
    [int]$RecordSeconds = 50,
    [string]$Out = "G:\Coding\PS2Recomp\Amplitude\pcsx2_title.wav",
    [string]$Iso = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
)
# Session 20 (#182). Ground truth for the SPU2 effects: boots Amplitude in PCSX2 to the title screen
# and records what the audio device plays (tools/wasapi_loopback.exe) while the front-end music runs
# - core 1's DELAY echo is on it. Compare with our runner at the same screen (-SkipMovie, recorded
# with PS2X_AUDIO_RECORD) with PS2X_SPU2_FX=1 and =0: tools/fx_ab.py.
$exe = "W:\Emulators\PCSX2\pcsx2-qt.exe"
$loop = "G:\Coding\PS2Recomp\Amplitude\tools\wasapi_loopback.exe"
Add-Type -AssemblyName System.Windows.Forms
if (-not ("Fg2" -as [type])) {
    Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public class Fg2 {
  [DllImport("user32.dll")] public static extern void SwitchToThisWindow(IntPtr h, bool alt);
}
"@
}
if (Get-Process ps2EntryRunner -ErrorAction SilentlyContinue) { Write-Output "a ps2EntryRunner is running - not starting"; exit 1 }
Get-Process pcsx2-qt -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
$p = Start-Process -FilePath $exe -ArgumentList '-fastboot', "`"$Iso`"" -PassThru
Write-Output "pcsx2 pid $($p.Id); booting for $BootWait s"
Start-Sleep -Seconds $BootWait
$p.Refresh()
foreach ($tok in $Sequence.Split(',')) {
    [Fg2]::SwitchToThisWindow($p.MainWindowHandle, $true)
    Start-Sleep -Milliseconds 200
    [System.Windows.Forms.SendKeys]::SendWait($tok)
    Start-Sleep -Milliseconds 1800
}
Start-Sleep -Seconds $SettleSeconds
Write-Output "recording $RecordSeconds s -> $Out"
& $loop $Out $RecordSeconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
