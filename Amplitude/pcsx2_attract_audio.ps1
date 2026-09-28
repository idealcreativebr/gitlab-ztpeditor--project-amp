param(
    [int]$Song = 3,                # attract song index (1-6): dword_3AF88C = Song - 1 via PINE
    [int]$BootWait = 50,
    # Only the memory-card prompts (session 20's "x,x,{DOWN},x"): the intro movie then plays out and
    # the title screen idles into attract mode. (The longer Start/Cross ladder skips the movie and
    # its last press lands in the main menu, where attract never starts.)
    [string]$Sequence = "x,x,{DOWN},x",
    [int]$RecordSeconds = 480,     # ~90 s movie + 120 s title idle + the song + what follows
    [string]$SyncMode = "Disabled", # no time-stretch: the SPU2's samples (and any flat tops) as made
    [string]$Out = "G:\Coding\PS2Recomp\Amplitude\pcsx2_attract3_proc.wav",
    [string]$Iso = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
)
# Session 21. Ground truth for levels and clipping in real gameplay music: PCSX2 plays the SAME
# attract song as our runner does with PS2X_ATTRACT_SONG (the launcher sub_18CEE8 takes
# dword_3AF88C + 1; -1 at boot means a random first pick). Recorded with tools/process_loopback.exe
# - PCSX2's own audio only, in 32-bit float (a device loopback also picks up whatever else the
# machine plays). PCSX2.ini is backed up and restored.
$exe = "W:\Emulators\PCSX2\pcsx2-qt.exe"
$loop = "G:\Coding\PS2Recomp\Amplitude\tools\process_loopback.exe"
$pine = "G:\Coding\PS2Recomp\Amplitude\tools\pine.py"
$ini = "$env:USERPROFILE\Documents\PCSX2\inis\PCSX2.ini"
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
Copy-Item $ini "$ini.s21backup" -Force
$text = Get-Content $ini -Raw
$text = [regex]::Replace($text, '(?m)^SyncMode = .*$', "SyncMode = $SyncMode")
[System.IO.File]::WriteAllText($ini, $text)
try {
    $p = Start-Process -FilePath $exe -ArgumentList '-fastboot', "`"$Iso`"" -PassThru
    Write-Output "pcsx2 pid $($p.Id); booting for $BootWait s"
    $rec = Start-Process -FilePath $loop -ArgumentList "$($p.Id)", "`"$Out`"", "$RecordSeconds" -PassThru -NoNewWindow
    Start-Sleep -Seconds $BootWait
    $p.Refresh()
    foreach ($tok in $Sequence.Split(',')) {
        [Fg2]::SwitchToThisWindow($p.MainWindowHandle, $true)
        Start-Sleep -Milliseconds 200
        [System.Windows.Forms.SendKeys]::SendWait($tok)
        Start-Sleep -Milliseconds 1800
    }
    Write-Output "sequence sent at $([int]((Get-Date) - $p.StartTime).TotalSeconds) s"
    # dword_3AF88C is .data (-1 at load); write it once the game runs, and again before the idle ends.
    Start-Sleep -Seconds 20
    & python $pine write32 0x3AF88C ($Song - 1)
    Start-Sleep -Seconds 120
    & python $pine read32 0x3AF88C
    $rec.WaitForExit()
    & python $pine read32 0x3AF88C
}
finally {
    if ($p -and -not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
    Start-Sleep -Seconds 1
    Copy-Item "$ini.s21backup" $ini -Force
}
