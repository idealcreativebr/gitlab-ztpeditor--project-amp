param(
    [string]$Name = "prof",
    [int]$Wait = 130,       # seconds to let the boot reach the screen you want
    [int]$Samples = 40,
    [string]$Elf = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58",
    [switch]$SkipMovie,
    [switch]$Attach         # profile an already-running process instead of booting one
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# Samples the guest thread's native stack repeatedly with cdb and writes one leaf-frame line per
# sample to <Name>.prof.txt, plus the full stacks to <Name>.prof.raw.txt, then prints a histogram.
# cdb's noninvasive attach costs ~1-2 s a sample, which is slow for a profiler but needs no
# instrumentation. NOTE: cdb output goes to a file with `> file 2>&1`, never into a variable -
# PowerShell 5.1 wraps a native command's stderr in ErrorRecords and the pipeline stalls.
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$cdb = "C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe"
$sym = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo"
$raw  = Join-Path $dir "$Name.prof.raw.txt"
$leaf = Join-Path $dir "$Name.prof.txt"
$tmp  = Join-Path $dir "$Name.prof.tmp.txt"

if ($Attach) {
    $p = Get-Process -Name ps2EntryRunner -ErrorAction SilentlyContinue | Sort-Object StartTime -Descending | Select-Object -First 1
    if (-not $p) { Write-Output "no ps2EntryRunner running"; exit 1 }
} else {
    $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
    if ($SkipMovie) { $env:PS2X_SKIP_MOVIE = "1" } else { Remove-Item Env:PS2X_SKIP_MOVIE -ErrorAction SilentlyContinue }
    Remove-Item Env:PS2X_DUMP_FRAMES -ErrorAction SilentlyContinue
    $p = Start-Process -FilePath $exe -ArgumentList "`"$Elf`"" `
        -RedirectStandardOutput (Join-Path $dir "$Name.log.out") `
        -RedirectStandardError  (Join-Path $dir "$Name.log") `
        -PassThru -WorkingDirectory $dir
    Start-Sleep -Seconds $Wait
}

Remove-Item $raw, $leaf -ErrorAction SilentlyContinue
# The frames worth attributing time to; the first one found walking down the stack wins.
$interesting = 'GSCpuBackend|VU1Interpreter|PixelWriteMask|SampleTexture|GS::|GifArbiter|PS2Memory|PS2Runtime|sub_[0-9A-Fa-f]'
for ($i = 0; $i -lt $Samples; $i++) {
    $p.Refresh()
    if ($p.HasExited) { Write-Output "process exited after $i samples"; break }
    & $cdb -pv -p $p.Id -y $sym -c ".lines -e; ~*k 40; qd" > $tmp 2>&1
    $lines = Get-Content $tmp -ErrorAction SilentlyContinue
    Add-Content $raw "=== sample $i ==="
    if ($lines) { Add-Content $raw $lines }
    $found = $null
    foreach ($l in $lines) {
        if ($l -match 'ps2EntryRunner!([^+\s]+)') {
            $fn = $Matches[1]
            if ($fn -match $interesting) { $found = $fn; break }
        }
    }
    if (-not $found) { $found = "<other>" }
    Add-Content $leaf $found
    if (($i % 10) -eq 0) { Write-Output "sample $i : $found" }
}
Remove-Item $tmp -ErrorAction SilentlyContinue

if (-not $Attach) {
    $p.Refresh()
    if (-not $p.HasExited) {
        Add-Type @"
using System; using System.Runtime.InteropServices;
public class ProfWin { [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
"@
        [void][ProfWin]::PostMessage($p.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
        if (-not $p.WaitForExit(10000)) { $p.Kill() }
    }
}
Write-Output "--- leaf histogram ---"
Get-Content $leaf | Group-Object | Sort-Object Count -Descending | Select-Object Count, Name | Format-Table -AutoSize
