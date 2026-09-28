param([int[]]$Bands = @(1, 2, 4, 8), [int]$Seconds = 150)
# Session 13. Sweeps PS2X_RASTER_BANDS_PER_WORKER on ONE binary.
#
# 1 reproduces the old one-contiguous-band-per-worker behaviour, so this is an A/B on a single
# build rather than an argument. Higher values cut the queued scanline range into more bands than
# there are workers and let each worker claim the next unclaimed one, which shortens the tail the
# guest waits out - but re-runs EnsureClutCache + SetupPixelPipeline once per (primitive, band),
# and a primitive that spans the screen spans every band. #76 flagged exactly this trade and said
# to measure it first.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

foreach ($b in $Bands) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
    Start-Sleep -Seconds 3
    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    $env:PS2X_SKIP_MOVIE = "1"
    $env:PS2X_VU_TIME = "1"
    $env:PS2X_RASTER_STATS = "1"
    $env:PS2X_RASTER_BANDS_PER_WORKER = "$b"
    Remove-Item Env:PS2X_RASTER_THREADS -ErrorAction SilentlyContinue
    $name = "s13bw_b$b"
    $log = Join-Path $dir "$name.log"
    $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
        -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
    Write-Output "=== PS2X_RASTER_BANDS_PER_WORKER=$b  pid $($p.Id) ==="
    Start-Sleep -Seconds $Seconds
    $p.Refresh()
    if (-not $p.HasExited) { $p.Kill() }
    Start-Sleep -Seconds 1
}
Remove-Item Env:PS2X_RASTER_BANDS_PER_WORKER,Env:PS2X_RASTER_STATS,Env:PS2X_VU_TIME -ErrorAction SilentlyContinue
Write-Output "done; summarise with tools/raster_stat.py s13bw_b*.log"
