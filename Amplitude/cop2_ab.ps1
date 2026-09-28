param([int]$Seconds = 250, [string]$Ticks = "2309,2311,2313")
# Session 15. A/B for PS2X_COP2_PS2FLOAT on ONE binary: does giving the EE's COP2 the PS2 float
# rules VU1 already uses remove the wild ribbon node behind the green wash (AMPLITUDE_RECOMP.md
# 4 #133)?
#
# Clean because attract mode is bit-deterministic per vsync tick (4 #130): the same tick is the
# same frame, so the only thing that can differ between the two runs is the change under test.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

foreach ($mode in @(0, 1)) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
    Start-Sleep -Seconds 2
    Get-ChildItem $dir -Filter "vu*_*.bin" -ErrorAction SilentlyContinue | Remove-Item -Force
    Get-ChildItem $dir -Filter "primdump_*.txt" -ErrorAction SilentlyContinue | Remove-Item -Force

    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    $env:PS2X_SKIP_MOVIE = "1"
    $env:PS2X_ATTRACT_MS = "1500"
    $env:PS2X_GS_PRIMDUMP = $Ticks
    $env:PS2X_VU_INDUMP = "11760"
    $env:PS2X_COP2_PS2FLOAT = "$mode"

    $log = Join-Path $dir "s15cop2_$mode.log"
    $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
        -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
    Write-Output "PS2X_COP2_PS2FLOAT=$mode  pid $($p.Id)"
    Start-Sleep -Seconds $Seconds
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }

    New-Item -ItemType Directory -Force (Join-Path $dir "cop2_$mode") | Out-Null
    Get-ChildItem $dir -Filter "vu*_*.bin" -ErrorAction SilentlyContinue | Move-Item -Destination (Join-Path $dir "cop2_$mode") -Force
    Get-ChildItem $dir -Filter "primdump_*.txt" -ErrorAction SilentlyContinue | Move-Item -Destination (Join-Path $dir "cop2_$mode") -Force
}
foreach ($v in @('PS2X_GS_PRIMDUMP','PS2X_ATTRACT_MS','PS2X_VU_INDUMP','PS2X_COP2_PS2FLOAT')) {
    Remove-Item "Env:$v" -ErrorAction SilentlyContinue
}
Write-Output "done; compare with tools/wildnodes.py cop2_0 cop2_1"
