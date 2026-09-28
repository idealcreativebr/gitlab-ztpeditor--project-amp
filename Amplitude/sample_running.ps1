param([string]$Name = "hot", [int]$Samples = 12, [int]$Gap = 1)
# Takes cdb stack snapshots of the *already running* ps2EntryRunner, for a poor-man's profile.
$cdb = "C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$p = Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $p) { Write-Output "ps2EntryRunner is not running"; exit 1 }
for ($i = 0; $i -lt $Samples; $i++) {
    $stackFile = Join-Path $dir "$Name.stacks$i.txt"
    & $cdb -pv -p $p.Id -y "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo" -c ".lines -e; ~*k 24; qd" > $stackFile 2>&1
    Start-Sleep -Milliseconds ($Gap * 1000)
}
Write-Output "wrote $Samples samples to $dir\$Name.stacks*.txt"
