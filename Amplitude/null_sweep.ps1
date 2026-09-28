param([int]$Runs = 3, [int]$Seconds = 120)
# Session 14. Measures the CEILING a GPU backend approaches, by making the CPU rasterizer do
# nothing. See rasterNullLevel() in gs_cpu_backend.cpp.
#
#   0 = normal
#   1 = DrawPrimitive no-op   (queue + band split + pool handshake still run)
#   2 = Submit no-op          (no queue, no flush, no pool)
#
# #124 puts the GPU backend at 1.44x by arithmetic. A lever estimated from a profile has been
# beaten by a direct measurement five times in this project, so this is the direct measurement.
# Levels 1 and 2 bracket it: a real GPU backend still parses GIF packets and issues draws.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

foreach ($level in @(0, 1, 2)) {
    for ($r = 1; $r -le $Runs; $r++) {
        Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
        Start-Sleep -Seconds 3
        $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
        $env:PS2X_SKIP_MOVIE = "1"
        $env:PS2X_VU_TIME = "1"
        if ($level -eq 0) { Remove-Item Env:PS2X_RASTER_NULL -ErrorAction SilentlyContinue }
        else { $env:PS2X_RASTER_NULL = "$level" }
        $name = "s14null_L${level}_r$r"
        $log = Join-Path $dir "$name.log"
        $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
            -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
        Write-Output "level $level run $r : pid $($p.Id)"
        Start-Sleep -Seconds $Seconds
        $p.Refresh()
        if (-not $p.HasExited) { $p.Kill() }
    }
}
Remove-Item Env:PS2X_RASTER_NULL,Env:PS2X_VU_TIME -ErrorAction SilentlyContinue
Write-Output "done; summarise with tools/boot_stat.py s14null_L*_r*.log"
