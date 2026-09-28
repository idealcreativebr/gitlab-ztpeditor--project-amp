param([int[]]$Threads = @(0, 2, 4, 8, 16), [int]$Seconds = 200)
# Boots the title screen once per PS2X_RASTER_THREADS value and reports the settled frame rate.
# Answers one question: is the raster pool throughput-bound (fps scales with workers) or
# handshake-bound (fps saturates early while the workers sit idle)? See AMPLITUDE_RECOMP.md 4 #64.
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_VU_RECOMP = "1"
Remove-Item Env:PS2X_VU_RECOMP_VERIFY -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue
$env:PS2X_RASTER_STATS = "1"
foreach ($n in $Threads) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
    $env:PS2X_RASTER_THREADS = "$n"
    $name = "sweep_t$n"
    Write-Output "=== PS2X_RASTER_THREADS=$n ==="
    & "G:\Coding\PS2Recomp\Amplitude\run_boot.ps1" -Name $name -Seconds $Seconds | Out-Null
    & python "G:\Coding\PS2Recomp\Amplitude\tools\fps_stat.py" "G:\Coding\PS2Recomp\Amplitude\$name.log" 40
}
Remove-Item Env:PS2X_RASTER_THREADS -ErrorAction SilentlyContinue
