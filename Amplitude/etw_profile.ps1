param(
    [string]$Name     = "etw",
    [int]$Wait        = 120,    # seconds to let the boot reach the screen you want
    [int]$Seconds     = 20,     # length of the sampled window
    [string]$Elf      = "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58",
    [switch]$SkipMovie,
    [switch]$Attach,            # profile an already-running ps2EntryRunner instead of booting one
    [switch]$KeepRunning,       # leave the process alive after the trace (for a second window)
    [switch]$NoExport,          # capture only; export later with -ExportOnly
    [switch]$ExportOnly,        # re-export an existing <Name>.etl without capturing
    [int]$Tid         = 0,      # restrict the butterfly to one thread (0 = whole process)
    [int]$ProfInt     = 1221,   # sampling interval in 100 ns units. 1221 ~= 8.2 kHz (the minimum)
    [int]$MinHits     = 50,     # butterfly cutoff
    [string[]]$ExtraEnv = @(),  # "NAME=VALUE" pairs set on the child process
    [long]$Affinity   = 0       # optional CPU mask (0xFFFF = the 5950X's CCD0; see game_run.ps1)
)
$env:PS2X_QUIT_CONFIRM = "0" # session 23: closing the window asks first otherwise
# ETW sampling profiler for the runner. xperf's SampledProfile fires per CPU at up to ~8 kHz, so a
# 20 s window yields ~10^5 samples on the guest thread against `profile_run.ps1`'s ~40 - which is
# what diffuse overhead (dozens of small runtime functions) needs and a 40-sample walk cannot give.
#
# Produces:
#   <Name>.etl          merged kernel trace
#   <Name>.stacks.html  `xperf -a stack -butterfly`: per-symbol exclusive/inclusive hits with
#                       callers and callees. Summarise it with tools/etw_stacks.py.
#   <Name>.xperf.txt    xperf's own stdout/stderr
#
# Every named thread prints `[thread] <name> tid=<id>` to stderr at startup (ThreadNaming.h), which
# is where -Tid comes from: `xperf -a process` does NOT list threads.
#
# TRAP, paid for once (session 12): PowerShell 5.1 wraps a native command's stderr in ErrorRecords
# whenever streams are merged, and with $ErrorActionPreference = "Stop" that is a TERMINATING error.
# `xperf -stop` with no session running writes a harmless line to stderr and killed the whole run.
# Every xperf call therefore goes through cmd.exe, which does its own redirection, so PowerShell
# never sees the stderr stream at all.

$wpt = "C:\Program Files (x86)\Windows Kits\10\Windows Performance Toolkit"
$xperf = Join-Path $wpt "xperf.exe"
$exe = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe"
$dir = "G:\Coding\PS2Recomp\Amplitude"
$sym = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo"
$etl = Join-Path $dir "$Name.etl"
$xlog = Join-Path $dir "$Name.xperf.txt"

if (-not (Test-Path $xperf)) { Write-Output "xperf not found at $xperf"; exit 1 }

function Invoke-Xperf([string]$argline) {
    & cmd.exe /c "`"$xperf`" $argline >> `"$xlog`" 2>&1"
    return $LASTEXITCODE
}

# Local symbols only: the question is about our own functions, and pulling OS symbols off the
# network buys nothing here. OS frames stay as `module+0x...`, which still classifies.
$env:_NT_SYMBOL_PATH = $sym
$env:_NT_SYMCACHE_PATH = Join-Path $dir "symcache"
New-Item -ItemType Directory -Force -Path $env:_NT_SYMCACHE_PATH | Out-Null

if (-not $ExportOnly) {
    Remove-Item $xlog -ErrorAction SilentlyContinue
    if ($Attach) {
        $p = Get-Process -Name ps2EntryRunner -ErrorAction SilentlyContinue |
             Sort-Object StartTime -Descending | Select-Object -First 1
        if (-not $p) { Write-Output "no ps2EntryRunner running"; exit 1 }
        Write-Output "attaching to pid $($p.Id)"
    } else {
        $env:PS2X_CD_IMAGE = "G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
        if ($SkipMovie) { $env:PS2X_SKIP_MOVIE = "1" } else { Remove-Item Env:PS2X_SKIP_MOVIE -ErrorAction SilentlyContinue }
        Remove-Item Env:PS2X_DUMP_FRAMES -ErrorAction SilentlyContinue
        foreach ($kv in $ExtraEnv) {
            $i = $kv.IndexOf('=')
            if ($i -gt 0) { Set-Item -Path ("Env:" + $kv.Substring(0, $i)) -Value $kv.Substring($i + 1) }
        }
        $p = Start-Process -FilePath $exe -ArgumentList "`"$Elf`"" `
            -RedirectStandardOutput (Join-Path $dir "$Name.log.out") `
            -RedirectStandardError  (Join-Path $dir "$Name.log") `
            -PassThru -WorkingDirectory $dir
        if ($Affinity -ne 0) { $p.ProcessorAffinity = [IntPtr]$Affinity }
        Write-Output "booted pid $($p.Id); waiting $Wait s to reach the screen"
        Start-Sleep -Seconds $Wait
    }

    $p.Refresh()
    if ($p.HasExited) { Write-Output "process exited before the trace started"; exit 1 }

    [void](Invoke-Xperf "-stop")                       # clear any leftover kernel session
    [void](Invoke-Xperf "-setprofint $ProfInt")
    $rc = Invoke-Xperf "-on PROC_THREAD+LOADER+PROFILE -stackwalk Profile -BufferSize 1024 -MinBuffers 256 -MaxBuffers 1024"
    if ($rc -ne 0) {
        Write-Output "xperf -on failed (exit $rc); see $Name.xperf.txt"
        Get-Content $xlog -Tail 10
        exit 1
    }
    Write-Output "tracing for $Seconds s at $([math]::Round(1e7 / $ProfInt)) Hz"
    Start-Sleep -Seconds $Seconds
    [void](Invoke-Xperf "-stop -d `"$etl`"")
    [void](Invoke-Xperf "-setprofint 10000")           # back to the 1 kHz default
    Write-Output "trace written: $etl ($([math]::Round((Get-Item $etl).Length / 1MB)) MB)"

    if (-not $Attach -and -not $KeepRunning) {
        $p.Refresh()
        if (-not $p.HasExited) {
            Add-Type @"
using System; using System.Runtime.InteropServices;
public class EtwWin { [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
"@
            [void][EtwWin]::PostMessage($p.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
            if (-not $p.WaitForExit(15000)) { $p.Kill() }
        }
    }
}

if ($NoExport) { Write-Output "capture only; re-run with -ExportOnly to symbolise"; exit 0 }

$filter = if ($Tid -ne 0) { "-tid $Tid" } else { "-process ps2EntryRunner.exe" }
$html = Join-Path $dir "$Name.stacks.html"
Write-Output "resolving symbols (the runner's PDB is ~650 MB; this takes a few minutes)"
[void](Invoke-Xperf "-i `"$etl`" -o `"$html`" -symbols -tle -tti -a stack -butterfly $MinHits $filter")
if (Test-Path $html) {
    Write-Output "butterfly: $html ($([math]::Round((Get-Item $html).Length / 1MB)) MB)"
} else {
    Write-Output "export produced nothing; see $Name.xperf.txt"
    Get-Content $xlog -Tail 15
}
