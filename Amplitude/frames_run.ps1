param(
    [string]$Name = "run",
    [string[]]$Env = @(),       # "NAME=VALUE" pairs for this run
    [int]$Seconds = 220,
    [string]$Backend = "cpu"
)
# Session 16. One attract run with every frame dumped to frames_<Name>, for tools/frame_md5.py to
# compare against another configuration tick for tick (attract mode is deterministic per vsync
# tick, 4 #130). Generalises vu_native_ab.ps1 to any environment switch.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$frames = Join-Path $dir "frames_$Name"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
if (Test-Path $frames) { Remove-Item -Recurse -Force $frames }
New-Item -ItemType Directory -Force $frames | Out-Null

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_DUMP_FRAMES = $frames
$env:PS2X_DUMP_FRAMES_EVERY = "1"
$env:PS2X_GS_BACKEND = $(if ($Backend -eq "gpu") { "gpu" } else { "cpu" })   # explicit: the runner defaults to gpu since session 16
$set = @()
foreach ($kv in $Env) {
    $i = $kv.IndexOf('=')
    if ($i -gt 0) { $k = $kv.Substring(0, $i); Set-Item -Path "Env:$k" -Value $kv.Substring($i + 1); $set += $k }
}

$log = Join-Path $dir "frames_$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in @('PS2X_DUMP_FRAMES','PS2X_DUMP_FRAMES_EVERY','PS2X_GS_BACKEND','PS2X_ATTRACT_MS') + $set) {
    Remove-Item "Env:$v" -ErrorAction SilentlyContinue
}
Write-Output "$Name frames=$((Get-ChildItem $frames -Filter *.png).Count)"
