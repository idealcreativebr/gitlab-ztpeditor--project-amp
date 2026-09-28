param(
    [string]$Name = "scripted",
    [string]$Script = "",          # PS2X_PAD_SCRIPT (ticks:BUTTON, see Kernel/Stubs/Pad.cpp)
    [int]$Seconds = 120,
    [int]$DumpEvery = 0,           # >0: dump every Nth frame to frames_<Name>
    [switch]$RecordAudio,          # write the mixer output to <Name>.wav
    [switch]$SkipMovie,
    [string[]]$Env = @(),          # extra "NAME=VALUE" pairs
    [string]$Exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe",  # another build to compare (session 17)
    [long]$Affinity = 0            # optional CPU mask: a smaller machine (session 20: 0x55 = 4 cores, 0xF = 2 cores + SMT)
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Session 16. Drives the game through menus with PS2X_PAD_SCRIPT (presses timed in guest vsync
# ticks, injected inside the runtime) instead of drive_boot.ps1's window focus + synthetic keys,
# which collide with a user at the machine. No attract timeout: the script is in charge.
$exe = $Exe
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

# Never touch a runner this script did not start: it may be the user playing (session 18).
if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
    Write-Output "a ps2EntryRunner is already running - not starting (close it first)"
    exit 1
}
$set = @('PS2X_CD_IMAGE', 'PS2X_PAD_SCRIPT', 'PS2X_SKIP_MOVIE', 'PS2X_DUMP_FRAMES', 'PS2X_DUMP_FRAMES_EVERY', 'PS2X_AUDIO_RECORD')
$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_PAD_SCRIPT = $Script
if ($SkipMovie) { $env:PS2X_SKIP_MOVIE = "1" }
if ($DumpEvery -gt 0) {
    $frames = Join-Path $dir "frames_$Name"
    if (Test-Path $frames) { Remove-Item -Recurse -Force $frames }
    New-Item -ItemType Directory -Force $frames | Out-Null
    $env:PS2X_DUMP_FRAMES = $frames
    $env:PS2X_DUMP_FRAMES_EVERY = "$DumpEvery"
}
if ($RecordAudio) { $env:PS2X_AUDIO_RECORD = Join-Path $dir "$Name.wav" }
foreach ($kv in $Env) {
    $i = $kv.IndexOf('=')
    if ($i -gt 0) { Set-Item -Path ("Env:" + $kv.Substring(0, $i)) -Value $kv.Substring($i + 1); $set += $kv.Substring(0, $i) }
}
$log = Join-Path $dir "$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
if ($Affinity -ne 0) { $p.ProcessorAffinity = [IntPtr]$Affinity }
Start-Sleep -Seconds $Seconds
$p.Refresh()
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
foreach ($v in $set) { if (Test-Path "Env:$v") { Remove-Item "Env:$v" } }
Write-Output "$Name done"
