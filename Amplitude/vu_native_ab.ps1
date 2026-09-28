param([int]$Native = 1, [int]$Seconds = 220, [string]$Backend = "cpu")
# Session 16. The same attract run with the native VU1 overlays (PS2X_VU_NATIVE=1) or the
# call-per-instruction ones (=0), every frame dumped, so tools/frame_md5.py can compare them tick for
# tick. Attract mode is bit-deterministic per vsync tick (4 #130), and the two paths are verified
# bit-exact per program (PS2X_VU_RECOMP_VERIFY), so every common tick should hash the same.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$frames = Join-Path $dir ("frames_vu_" + $(if ($Native -ne 0) { "nat" } else { "old" }))

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
if (Test-Path $frames) { Remove-Item -Recurse -Force $frames }
New-Item -ItemType Directory -Force $frames | Out-Null

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_DUMP_FRAMES = $frames
$env:PS2X_DUMP_FRAMES_EVERY = "1"
$env:PS2X_VU_NATIVE = "$Native"
$env:PS2X_GS_BACKEND = $(if ($Backend -eq "gpu") { "gpu" } else { "cpu" })   # explicit: the runner defaults to gpu since session 16

$log = Join-Path $dir ("s16vuab_" + $(if ($Native -ne 0) { "nat" } else { "old" }) + ".log")
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in @('PS2X_DUMP_FRAMES','PS2X_DUMP_FRAMES_EVERY','PS2X_GS_BACKEND','PS2X_ATTRACT_MS','PS2X_VU_NATIVE')) {
    Remove-Item "Env:$v" -ErrorAction SilentlyContinue
}
Write-Output "native=$Native frames=$((Get-ChildItem $frames -Filter *.png).Count)"
