param([int[]]$Sizes = @(4096, 16384, 65536, 262144), [int]$Seconds = 140, [int]$Warmup = 25)
# Boots the title screen once per PS2X_RASTER_QUEUE value and reports the settled frame rate.
# Answers one question: how much is the guest paying for the flushes that `queueFull` forces?
# At the default 4096 that was the single largest flush cause (1,520 of 4,096 flushes), and each
# forced flush is a full round trip to the raster pool that the guest waits out.
# See AMPLITUDE_RECOMP.md 4 #89.
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_VU_RECOMP = "1"
$env:PS2X_RASTER_STATS = "1"
Remove-Item Env:PS2X_VU_RECOMP_VERIFY -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_AUDIO_RECORD -ErrorAction SilentlyContinue
foreach ($n in $Sizes) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
    $env:PS2X_RASTER_QUEUE = "$n"
    $name = "qsweep_$n"
    Write-Output "=== PS2X_RASTER_QUEUE=$n ==="
    & "G:\Coding\PS2Recomp\Amplitude\run_boot.ps1" -Name $name -Seconds $Seconds | Out-Null
    & python "G:\Coding\PS2Recomp\Amplitude\tools\fps_stat.py" "G:\Coding\PS2Recomp\Amplitude\$name.log" $Warmup
    $last = Select-String -Path "G:\Coding\PS2Recomp\Amplitude\$name.log" -Pattern "^\[raster" | Select-Object -Last 1
    if ($last) { Write-Output ("  " + $last.Line) }
}
Remove-Item Env:PS2X_RASTER_QUEUE -ErrorAction SilentlyContinue
