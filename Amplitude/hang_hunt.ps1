param(
    [string]$Name = "hang",
    [int]$Runs = 6,
    [int]$Seconds = 150,      # per boot: give up on this boot after this long
    [string[]]$Env = @()      # "NAME=VALUE" pairs for every boot
)
# Session 16. Boots attract mode repeatedly and, the moment the watchdog reports a STALL (dispatches
# frozen), snapshots every thread's native stack with cdb (noninvasive) - for hangs that happen in
# one boot out of several. Stops at the first hang. Stacks go to <Name><i>.stacks<k>.txt.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
$cdb = "C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe"
$sym = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo"

for ($i = 1; $i -le $Runs; $i++) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
    Start-Sleep -Seconds 3
    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    $env:PS2X_SKIP_MOVIE = "1"
    $env:PS2X_ATTRACT_MS = "1500"
    $env:PS2X_CLOCK_TRACE = "440D44:158"
    $set = @()
    foreach ($kv in $Env) {
        $k = $kv.IndexOf('=')
        if ($k -gt 0) { Set-Item -Path ("Env:" + $kv.Substring(0, $k)) -Value $kv.Substring($k + 1); $set += $kv.Substring(0, $k) }
    }
    $log = Join-Path $dir "$Name$i.log"
    $p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
        -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
    $start = Get-Date
    $hung = $false
    while (((Get-Date) - $start).TotalSeconds -lt $Seconds -and -not $p.HasExited) {
        Start-Sleep -Seconds 3
        if (Select-String -Path $log -Pattern "^\[wd\] STALL 5 " -Quiet) { $hung = $true; break }
    }
    if ($hung) {
        Write-Output ("run {0}: HUNG at t+{1:N0}s - sampling stacks" -f $i, ((Get-Date) - $start).TotalSeconds)
        for ($s = 0; $s -lt 2; $s++) {
            & $cdb -pv -p $p.Id -y $sym -c ".lines -e; ~*k 50; qd" > (Join-Path $dir "$Name$i.stacks$s.txt") 2>&1
            Start-Sleep -Seconds 4
        }
    } else {
        Write-Output ("run {0}: no hang in {1}s" -f $i, $Seconds)
    }
    $p.Refresh()
    if (-not $p.HasExited) { $p.Kill() }
    foreach ($v in @('PS2X_SKIP_MOVIE','PS2X_ATTRACT_MS','PS2X_CLOCK_TRACE') + $set) { Remove-Item "Env:$v" -ErrorAction SilentlyContinue }
    if ($hung) { break }
}
