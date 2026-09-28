param([int]$Seconds = 200, [string]$Name = "s15res", [switch]$Title)
# Session 15. Runs PS2X_GS_RESOURCES=1 to size the GPU backend's texture cache and to count the
# CPU sync points it will have to honour. See the [gsres] block in gs_cpu_backend.cpp.
#
# Default drives attract mode, because that is the scene with the real texture working set;
# -Title stays on the title screen for comparison.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_GS_RESOURCES = "1"
if ($Title) { Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue }
else { $env:PS2X_ATTRACT_MS = "1500" }

$log = Join-Path $dir "$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Write-Output "pid $($p.Id), running $Seconds s -> $log"
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
Remove-Item Env:PS2X_GS_RESOURCES -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue
Write-Output "done; last [gsres] block:"
Select-String -Path $log -Pattern '\[gsres\]' | Select-Object -Last 40 | ForEach-Object { $_.Line }
