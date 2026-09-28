param(
    [string]$Name = "game",
    [int]$Runs = 3,
    [int]$Seconds = 200,    # boot + front end + attract load + ~100 s of the attract stage
    [long]$Affinity = 0,    # optional CPU mask, e.g. 0xFFFF = the 5950X's first CCD (8 cores + SMT)
    [string]$Exe = ""       # another build, e.g. a saved ps2EntryRunner_s18a.exe (session 18)
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Session 16. repeat_run.ps1 for GAMEPLAY: N boots of one binary into the attract-mode stage, with
# the song clock traced so tools/game_fps.py can score every run over the SAME range of song ticks
# (the attract stage is deterministic per tick, but a faster build reaches later, heavier parts of
# the song in the same wall time - so windows are compared by content, not by clock).
# No PS2X_RPC_TRACE: run_boot.ps1 turns it on, and its per-batch MIDI logging costs frames.
# Inherits the caller's environment (PS2X_GS_BACKEND, PS2X_VU_NATIVE, PS2X_VIF1_FAST, ...).
$exe = if ($Exe) { $Exe } else { "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe" }
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

# Never touch a runner this script did not start: it may be the user playing (session 18).
if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
    Write-Output "a ps2EntryRunner is already running - not starting (close it first)"
    exit 1
}
for ($i = 1; $i -le $Runs; $i++) {
    Start-Sleep -Seconds 3
    if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
        Write-Output "a ps2EntryRunner appeared (the user?) - stopping after $($i - 1) runs"
        break
    }
    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    $env:PS2X_SKIP_MOVIE = "1"
    $env:PS2X_ATTRACT_MS = "1500"
    $env:PS2X_VU_TIME = "1"
    $env:PS2X_CLOCK_TRACE = "440D44:158"
    Remove-Item Env:PS2X_RPC_TRACE -ErrorAction SilentlyContinue
    $log = Join-Path $dir "$Name$i.log"
    $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
        -RedirectStandardOutput (Join-Path $dir "$Name$i.log.out") `
        -RedirectStandardError  $log -PassThru -WorkingDirectory $dir
    if ($Affinity -ne 0) { $p.ProcessorAffinity = [IntPtr]$Affinity }
    Write-Output "run $i : pid $($p.Id)"
    Start-Sleep -Seconds $Seconds
    $p.Refresh()
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(15000) | Out-Null }
}
foreach ($v in @('PS2X_ATTRACT_MS','PS2X_VU_TIME','PS2X_CLOCK_TRACE')) { Remove-Item "Env:$v" -ErrorAction SilentlyContinue }
Write-Output "done; score with tools/game_fps.py"
