param([string]$Backend = "gpu", [int]$Seconds = 220, [int]$Attract = 1)
# Session 15. Renders the same run with the CPU backend (the reference) or the GPU backend
# (AMPLITUDE_RECOMP.md 4 #137), dumping every frame, so the two can be diffed tick for tick.
# Attract mode is deterministic per vsync tick within one build (4 #130) and the backend does not
# change what the guest does, so the same tick is the same scene in both runs.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$frames = Join-Path $dir "frames_be_$Backend"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
if (Test-Path $frames) { Remove-Item -Recurse -Force $frames }
New-Item -ItemType Directory -Force $frames | Out-Null

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
if ($Attract -ne 0) { $env:PS2X_ATTRACT_MS = "1500" } else { Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue }
$env:PS2X_DUMP_FRAMES = $frames
$env:PS2X_DUMP_FRAMES_EVERY = "1"
$env:PS2X_GPU_STATS = "1"
$env:PS2X_GS_BACKEND = $(if ($Backend -eq "gpu") { "gpu" } else { "cpu" })   # explicit: the runner defaults to gpu since session 16

$log = Join-Path $dir "s15be_$Backend.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in @('PS2X_DUMP_FRAMES','PS2X_DUMP_FRAMES_EVERY','PS2X_GS_BACKEND','PS2X_ATTRACT_MS','PS2X_GPU_STATS')) {
    Remove-Item "Env:$v" -ErrorAction SilentlyContinue
}
Write-Output "backend=$Backend frames=$((Get-ChildItem $frames -Filter *.png).Count)"
