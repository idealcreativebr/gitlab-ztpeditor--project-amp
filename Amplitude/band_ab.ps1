param([int]$A = 1, [int]$B = 4, [int]$Rounds = 4, [int]$Seconds = 150)
# Session 13. Alternates two PS2X_RASTER_BANDS_PER_WORKER values on ONE binary, A/B/A/B...
#
# #102 settled that one boot per configuration is not a measurement here - the between-boot
# spread is 1.1-2.1% on fps, the same size as the effect being claimed. Alternating rather than
# running all the A boots then all the B boots also cancels any drift in machine state over the
# twenty minutes the comparison takes.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

for ($r = 1; $r -le $Rounds; $r++) {
    foreach ($b in @($A, $B)) {
        Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
        Start-Sleep -Seconds 3
        $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
        $env:PS2X_SKIP_MOVIE = "1"
        $env:PS2X_VU_TIME = "1"
        $env:PS2X_RASTER_STATS = "1"
        $env:PS2X_RASTER_BANDS_PER_WORKER = "$b"
        $name = "s13ab_b${b}_r$r"
        $log = Join-Path $dir "$name.log"
        $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
            -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
        Write-Output "round $r  bands=$b  pid $($p.Id)"
        Start-Sleep -Seconds $Seconds
        $p.Refresh()
        if (-not $p.HasExited) { $p.Kill() }
        Start-Sleep -Seconds 1
    }
}
Remove-Item Env:PS2X_RASTER_BANDS_PER_WORKER,Env:PS2X_RASTER_STATS,Env:PS2X_VU_TIME -ErrorAction SilentlyContinue
Write-Output "done; summarise with tools/boot_stat.py s13ab_b*_r*.log"
