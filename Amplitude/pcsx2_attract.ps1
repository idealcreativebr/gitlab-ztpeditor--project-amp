param(
    [int]$BootWait = 50,
    # Clears Amplitude's two memory-card prompts ("unformatted, format?" -> NO, then "72 kb free"
    # -> CONTINUE), then taps Start/Cross enough times to skip the logos and the intro FMV.
    [string]$Sequence = "x,x,{DOWN},x,{ENTER},x,{ENTER},x,{ENTER},x,{ENTER},x,{ENTER},x",
    [int]$IdleWait = 100,       # sit at the title screen with NO input so attract mode starts
    [int]$CaptureSeconds = 150,
    [string]$Iso = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
)
# Session 15. Ground truth for the user-reported "vertex explosion": boots Amplitude in PCSX2,
# reaches the title screen, then stops pressing anything so ATTRACT MODE starts by itself - the
# same scene our runner reaches with PS2X_ATTRACT_MS - and records it.
#
# The point is a single question our own frame dumps cannot answer: when a note is hit, does the
# real thing wash the screen green too? If it does, the geometry is the game's and only its
# blending is ours; if it does not, the geometry is ours.
$exe = "W:\Emulators\PCSX2\pcsx2-qt.exe"
$videos = "$env:USERPROFILE\Documents\PCSX2\videos"
Add-Type -AssemblyName System.Windows.Forms
if (-not ("Fg2" -as [type])) {
    # SetForegroundWindow fails silently unless the caller already owns the foreground;
    # SwitchToThisWindow is not subject to that lock (4 #86).
    Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public class Fg2 {
  [DllImport("user32.dll")] public static extern void SwitchToThisWindow(IntPtr h, bool alt);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
}
"@
}

$before = @(Get-ChildItem $videos -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
Get-Process pcsx2-qt -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
$p = Start-Process -FilePath $exe -ArgumentList '-fastboot', "`"$Iso`"" -PassThru
Write-Output "pcsx2 pid $($p.Id); booting for $BootWait s"
Start-Sleep -Seconds $BootWait

$p.Refresh()
[Fg2]::SwitchToThisWindow($p.MainWindowHandle, $true)
Start-Sleep -Milliseconds 500
foreach ($tok in $Sequence.Split(',')) {
    [Fg2]::SwitchToThisWindow($p.MainWindowHandle, $true)
    Start-Sleep -Milliseconds 200
    [System.Windows.Forms.SendKeys]::SendWait($tok)
    Start-Sleep -Milliseconds 1800
}
Write-Output "sequence sent; idling $IdleWait s with no input so attract mode starts"
Start-Sleep -Seconds $IdleWait

[Fg2]::SwitchToThisWindow($p.MainWindowHandle, $true)
Start-Sleep -Milliseconds 400
[System.Windows.Forms.SendKeys]::SendWait("{F11}")   # ToggleVideoCapture
Write-Output "capturing $CaptureSeconds s"
Start-Sleep -Seconds $CaptureSeconds
[Fg2]::SwitchToThisWindow($p.MainWindowHandle, $true)
Start-Sleep -Milliseconds 400
[System.Windows.Forms.SendKeys]::SendWait("{F11}")
Start-Sleep -Seconds 4
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }

$after = Get-ChildItem $videos -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name }
foreach ($f in $after) { Write-Output "new capture: $($f.FullName)  $([math]::Round($f.Length/1MB,1)) MB" }
