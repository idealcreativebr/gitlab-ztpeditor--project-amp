param(
    [string]$Name = "rep",
    [int]$Runs = 3,
    [int]$Seconds = 120      # long enough to reach the title screen and give ~30 census windows
)
# Boots the SAME binary several times and reports ns/pair and fps for each.
#
# Session 12 found the hard way that two boots of one unchanged binary differ by up to 3.4% on
# frame rate (9.887 vs 9.548) with an identical workload - same prims/frame, same vuinstr/frame,
# same thread count. A one-run-per-build A/B ladder cannot see that, and it is the same size as the
# per-step wins being claimed. Anything under ~4% needs repeats before it is a result.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

# Never touch a runner this script did not start: it may be the user playing (session 18).
for ($i = 1; $i -le $Runs; $i++) {
    Start-Sleep -Seconds 3
    if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
        Write-Output "a ps2EntryRunner is running (the user?) - stopping after $($i - 1) runs"
        break
    }
    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    $env:PS2X_SKIP_MOVIE = "1"
    $env:PS2X_VU_TIME = "1"
    $log = Join-Path $dir "$Name$i.log"
    $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
        -RedirectStandardOutput (Join-Path $dir "$Name$i.log.out") `
        -RedirectStandardError  $log -PassThru -WorkingDirectory $dir
    Write-Output "run $i : pid $($p.Id)"
    Start-Sleep -Seconds $Seconds
    $p.Refresh()
    if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(15000) | Out-Null }
    Remove-Item Env:PS2X_VU_TIME -ErrorAction SilentlyContinue
}
Write-Output "done; summarise with tools/vu_ab.py"
