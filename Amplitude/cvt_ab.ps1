param([int]$Round = 0, [int]$Seconds = 260, [int]$From = 2200, [int]$To = 2460)
# Session 15. A/B for the CVT.W.S fix (AMPLITUDE_RECOMP.md 4 #136) on ONE binary:
#   -Round 1  restores the old round-to-nearest (PS2X_FPU_CVT_ROUND=1)
#   -Round 0  is the fix (truncation, as the R5900 does)
# Dumps every frame and traces the song position per vsync over [From, To], so a tick in the last
# half-beat of a bar can be compared across the two runs. Attract mode is deterministic per vsync
# tick (4 #130), so the same tick is the same moment of the same song.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$frames = Join-Path $dir "frames_cvt$Round"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
if (Test-Path $frames) { Remove-Item -Recurse -Force $frames }
New-Item -ItemType Directory -Force $frames | Out-Null

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_DUMP_FRAMES = $frames
$env:PS2X_DUMP_FRAMES_EVERY = "1"
$env:PS2X_VSYNC_PEEK = "440D44/158:2"
$env:PS2X_VSYNC_PEEK_FROM = "$From"
$env:PS2X_VSYNC_PEEK_TO = "$To"
if ($Round -ne 0) { $env:PS2X_FPU_CVT_ROUND = "1" } else { Remove-Item Env:PS2X_FPU_CVT_ROUND -ErrorAction SilentlyContinue }

$log = Join-Path $dir "s15cvt_ab$Round.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in @('PS2X_DUMP_FRAMES','PS2X_DUMP_FRAMES_EVERY','PS2X_VSYNC_PEEK','PS2X_VSYNC_PEEK_FROM','PS2X_VSYNC_PEEK_TO','PS2X_FPU_CVT_ROUND','PS2X_ATTRACT_MS')) {
    Remove-Item "Env:$v" -ErrorAction SilentlyContinue
}
Write-Output "round=$Round frames=$((Get-ChildItem $frames -Filter *.png).Count) vpeek=$((Select-String -Path $log -Pattern '^\[vpeek\]').Count)"
