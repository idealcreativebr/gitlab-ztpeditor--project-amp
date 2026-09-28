param([int]$Seconds = 210, [string]$Name = "s15giant", [int]$Threshold = 1500, [int]$Recomp = -1, [switch]$Resources)
# Session 15. Chases the user-reported "vertex explosion": a green wash across most of the screen
# when notes are hit and during a song intro. See recordGsGiant() in gs_cpu_backend.cpp for why
# the signature is a primitive spread wide inside the GS's 4096-unit coordinate space rather than
# one that is simply off-screen.
#
# -Threshold 100 is the POSITIVE CONTROL: at that setting every ordinary full-screen quad trips
# the detector, so a zero at 1500 means something only once a run at 100 has shown the path is
# live (4 #123).
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_GS_GIANT = "$Threshold"
if ($Resources) { $env:PS2X_GS_RESOURCES = "1" } else { Remove-Item Env:PS2X_GS_RESOURCES -ErrorAction SilentlyContinue }
if ($Recomp -ge 0) { $env:PS2X_VU_RECOMP = "$Recomp" } else { Remove-Item Env:PS2X_VU_RECOMP -ErrorAction SilentlyContinue }

$log = Join-Path $dir "$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Write-Output "pid $($p.Id) threshold=$Threshold recomp=$Recomp -> $log"
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
Remove-Item Env:PS2X_GS_GIANT -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_GS_RESOURCES -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_VU_RECOMP -ErrorAction SilentlyContinue
Write-Output "--- last [gsgiant] summary ---"
Select-String -Path $log -Pattern '\[gsgiant\] prims=' | Select-Object -Last 1 | ForEach-Object { $_.Line }
