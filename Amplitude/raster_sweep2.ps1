param([int[]]$Threads = @(16, 24, 30), [int]$Seconds = 200)
# Upper half of the PS2X_RASTER_THREADS sweep on a 32-thread machine, with PS2X_VU_TIME=1 so each
# run also reports how much of the frame VU1 itself consumes.
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_VU_RECOMP = "1"
$env:PS2X_VU_TIME = "1"
Remove-Item Env:PS2X_VU_RECOMP_VERIFY -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_RASTER_STATS -ErrorAction SilentlyContinue
foreach ($n in $Threads) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
    $env:PS2X_RASTER_THREADS = "$n"
    $name = "sweep2_t$n"
    Write-Output "=== PS2X_RASTER_THREADS=$n ==="
    & "G:\Coding\PS2Recomp\Amplitude\run_boot.ps1" -Name $name -Seconds $Seconds | Out-Null
    & python "G:\Coding\PS2Recomp\Amplitude\tools\fps_stat.py" "G:\Coding\PS2Recomp\Amplitude\$name.log" 40
    Get-Content "G:\Coding\PS2Recomp\Amplitude\$name.log" | Select-String "\[vutime\]" | Select-Object -Last 3
}
Remove-Item Env:PS2X_RASTER_THREADS -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_VU_TIME -ErrorAction SilentlyContinue
