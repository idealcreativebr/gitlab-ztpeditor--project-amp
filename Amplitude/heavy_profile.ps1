param(
    [string]$Name = "heavy",
    [int]$SongFrom = 100000,   # start tracing when the first attract song passes this tick
    [int]$Seconds = 20,
    [long]$Affinity = 0xFFFF,
    [int]$Timeout = 240,
    [string[]]$ExtraEnv = @()  # "NAME=VALUE" pairs set on the child process
)
# Session 18. ETW capture of the first attract song's heavy stretch (song ticks ~100k-170k, 4 #159),
# uncapped and pinned like game_run.ps1: boot, watch the [clock] song trace until it passes
# -SongFrom, then attach etw_profile.ps1 for -Seconds. Export per thread afterwards with
#   etw_profile.ps1 -Name <Name> -ExportOnly -Tid <tid>     (tids are in <Name>.log)
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

# Never touch a runner this script did not start: it may be the user playing (session 18).
if (Get-Process ps2EntryRunner* -ErrorAction SilentlyContinue) {
    Write-Output "a ps2EntryRunner is already running - not starting (close it first)"
    exit 1
}
$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_VU_TIME = "1"
$env:PS2X_CLOCK_TRACE = "440D44:158"
$env:PS2X_UNCAPPED = "1"
Remove-Item Env:PS2X_RPC_TRACE -ErrorAction SilentlyContinue
foreach ($kv in $ExtraEnv) {
    $i = $kv.IndexOf('=')
    if ($i -gt 0) { Set-Item -Path ("Env:" + $kv.Substring(0, $i)) -Value $kv.Substring($i + 1) }
}
$log = Join-Path $dir "$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput (Join-Path $dir "$Name.log.out") `
    -RedirectStandardError $log -PassThru -WorkingDirectory $dir
if ($Affinity -ne 0) { $p.ProcessorAffinity = [IntPtr]$Affinity }
Write-Output "booted pid $($p.Id)"

# Wait for the first attract loop (song goes negative, then counts up) to pass -SongFrom.
$sawNegative = $false
$deadline = (Get-Date).AddSeconds($Timeout)
$ready = $false
while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
    Start-Sleep -Milliseconds 500
    $lines = Get-Content $log -ErrorAction SilentlyContinue | Select-String -Pattern '^\[clock\] song=(-?[\d.]+)'
    foreach ($m in $lines) {
        $s = [double]$m.Matches[0].Groups[1].Value
        if ($s -lt 0) { $sawNegative = $true }
        elseif ($sawNegative -and $s -ge $SongFrom) { $ready = $true }
    }
    if ($ready) { break }
    $p.Refresh()
}
if (-not $ready) { Write-Output "song never reached $SongFrom"; if (-not $p.HasExited) { $p.Kill() }; exit 1 }
Write-Output "song passed $SongFrom; tracing"

& (Join-Path $dir "etw_profile.ps1") -Name $Name -Attach -Seconds $Seconds -NoExport
$p.Refresh()
if (-not $p.HasExited) { $p.Kill() }
foreach ($v in @('PS2X_ATTRACT_MS','PS2X_VU_TIME','PS2X_CLOCK_TRACE','PS2X_UNCAPPED','PS2X_SKIP_MOVIE')) { Remove-Item "Env:$v" -ErrorAction SilentlyContinue }
Get-Content $log | Select-String -Pattern '^\[thread\]'
