param([int]$Seconds = 240, [string]$Name = "s15gf", [int]$Threshold = 1500, [int]$Recomp = -1, [int]$DumpEvery = 1)
# Session 15. Dumps every presented frame WHILE recording the per-frame giant-primitive count, so
# the counter can be matched to a frame the glitch is actually visible in. run_boot.ps1 names
# frames frame_<vsync tick>.png and [gsgiantframe] carries the same tick.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$frames = Join-Path $dir "frames_$Name"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
New-Item -ItemType Directory -Force $frames | Out-Null

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_GS_GIANT = "$Threshold"
$env:PS2X_DUMP_FRAMES = $frames
$env:PS2X_DUMP_FRAMES_EVERY = "$DumpEvery"
if ($Recomp -ge 0) { $env:PS2X_VU_RECOMP = "$Recomp" } else { Remove-Item Env:PS2X_VU_RECOMP -ErrorAction SilentlyContinue }

$log = Join-Path $dir "$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Write-Output "pid $($p.Id) -> $log ; frames -> $frames"
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in @('PS2X_GS_GIANT','PS2X_ATTRACT_MS','PS2X_DUMP_FRAMES','PS2X_DUMP_FRAMES_EVERY','PS2X_VU_RECOMP')) {
    Remove-Item "Env:$v" -ErrorAction SilentlyContinue
}
Write-Output "frames dumped: $((Get-ChildItem $frames -Filter *.png -ErrorAction SilentlyContinue).Count)"
Select-String -Path $log -Pattern '\[gsgiant\] prims=' | Select-Object -Last 1 | ForEach-Object { $_.Line }
