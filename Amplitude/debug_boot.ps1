param([string]$Name = "cdbrun", [int]$Seconds = 240, [string]$Script = "G:\Coding\PS2Recomp\Amplitude\cdb_crash.txt")
# Runs the recompiled game under cdb with the boot environment and logs what the script prints.
$cdb = "C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe"
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$log = Join-Path $dir "$Name.cdb.txt"
$env:PS2X_RPC_TRACE = "1"
$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$p = Start-Process -FilePath $cdb -ArgumentList "-G -cf `"$Script`" `"$exe`" `"$elf`"" -RedirectStandardOutput $log -RedirectStandardError "$log.err" -PassThru -WorkingDirectory $dir
if (-not $p.WaitForExit($Seconds * 1000)) {
    Write-Output "no crash within $Seconds s; stopping"
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | Stop-Process -Force
    # cdb exits on its own once the game is gone, so it may already be closing here.
    if (-not $p.WaitForExit(10000)) { try { $p.Kill() } catch {} }
}
Write-Output "cdb exit: $($p.ExitCode)  log bytes: $((Get-Item $log).Length)"
