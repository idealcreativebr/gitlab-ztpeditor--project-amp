param([int]$Seconds = 250, [string]$Name = "s15pd", [string]$Ticks = "2311,2320")
# Session 15. Traps every primitive of the named frames. Only usable because attract mode is
# bit-deterministic per vsync tick (same frame MD5 under the VU1 recompiler and the interpreter),
# so a tick names a reproducible frame.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"

Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | ForEach-Object { try { $_.Kill() } catch {} }
Start-Sleep -Seconds 2
Get-ChildItem $dir -Filter "primdump_*.txt" -ErrorAction SilentlyContinue | Remove-Item -Force

$env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_ATTRACT_MS = "1500"
$env:PS2X_GS_PRIMDUMP = $Ticks

$log = Join-Path $dir "$Name.log"
$p = Start-Process -FilePath $exe -ArgumentList "`"$elf`"" `
    -RedirectStandardOutput "$log.out" -RedirectStandardError $log -PassThru -WorkingDirectory $dir
Write-Output "pid $($p.Id) ticks=$Ticks -> $log"
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(5000) | Out-Null }
Remove-Item Env:PS2X_GS_PRIMDUMP -ErrorAction SilentlyContinue
Remove-Item Env:PS2X_ATTRACT_MS -ErrorAction SilentlyContinue
Select-String -Path $log -Pattern '\[primdump\]' | ForEach-Object { $_.Line }
Get-ChildItem $dir -Filter "primdump_*.txt" -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Name)  $($_.Length) bytes" }
