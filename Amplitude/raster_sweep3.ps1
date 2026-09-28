param([int[]]$Threads = @(8, 16, 30), [int]$Seconds = 150)
# Session 13. Same sweep as raster_sweep.ps1, but each boot now also carries the per-window
# [raster] counters added this session, so the sweep reports WHY the frame rate moves and not
# only that it did.
#
# The question: #108 fitted T(n) = 88.7 ms + 279 ms / n over five worker counts and concluded the
# pool's whole parallelisable share is 9.3 ms of a 98 ms frame. The direct per-window measurement
# says the guest is blocked in the pool handshake for ~30 ms of every frame, with 99% of that
# wait being bands that are genuinely drawing. Those two cannot both describe the same pool, so
# this sweep prints poolWaitMs and bandMaxMs alongside fps at each n and lets the scaling decide.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

foreach ($n in $Threads) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
    Start-Sleep -Seconds 3
    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    $env:PS2X_SKIP_MOVIE = "1"
    $env:PS2X_VU_TIME = "1"
    $env:PS2X_RASTER_STATS = "1"
    $env:PS2X_RASTER_THREADS = "$n"
    $name = "s13sw_t$n"
    $log = Join-Path $dir "$name.log"
    $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
        -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
    Write-Output "=== PS2X_RASTER_THREADS=$n  pid $($p.Id) ==="
    Start-Sleep -Seconds $Seconds
    $p.Refresh()
    if (-not $p.HasExited) { $p.Kill() }
    Start-Sleep -Seconds 1
}
Remove-Item Env:PS2X_RASTER_THREADS,Env:PS2X_RASTER_STATS,Env:PS2X_VU_TIME -ErrorAction SilentlyContinue
Write-Output "done; summarise with tools/raster_stat.py s13sw_t*.log"
