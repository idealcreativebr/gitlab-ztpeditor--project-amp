param(
    [string]$Version = "1.0.0",     # numbers only (the installer's version resource needs them)
    [string]$Label = "",            # optional release label, e.g. RC2 -> Project-Amp-1.0.0-RC2.zip
    [string]$SourceUrl = "",        # where this build's complete source is published (GPL-3.0 requires it)
    [switch]$Zip,
    [switch]$Installer,
    [string]$Out = "G:\Coding\PS2Recomp\Amplitude\dist",
    [string]$Build = "G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo"
)
# Session 22: Project Amp's release. Assembles dist\Project-Amp\ - ProjectAmp.exe, the DLLs it
# needs (their dependency closure in the build folder, via dumpbin), the MSVC runtime app-local,
# README.txt, THIRD_PARTY_NOTICES.txt and the licenses folder, plus an empty userdata folder (which
# makes a copy portable: saves beside the exe). -Zip packs it as Project-Amp-<version>.zip, -Installer
# builds Project-Amp-<version>-Setup.exe with Inno Setup 7 (without the userdata folder: an
# installed copy keeps saves in %APPDATA%\Project Amp). No game data, no saves in either.
$ErrorActionPreference = "Stop"
$release = "G:\Coding\PS2Recomp\Amplitude\release"
$vcvars = "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
$iscc = "C:\Program Files\Inno Setup 7\ISCC.exe"
$name = "Project-Amp"
$dest = Join-Path $Out $name
if ($Version -notmatch '^\d+(\.\d+){0,3}$') { throw "-Version must be numbers (e.g. 1.0.0); put RC2 and the like in -Label" }
$fileVersion = if ($Label) { "$Version-$Label" } else { $Version }
# A userdata folder here may hold someone's saves (the package is playable in place), a captures
# folder someone's performance captures: both kept, never packed.
if (Test-Path $dest) { Get-ChildItem $dest | Where-Object { $_.Name -ne "userdata" -and $_.Name -ne "captures" } | Remove-Item -Recurse -Force }
New-Item -ItemType Directory -Force $dest | Out-Null

function Get-Dependents([string]$file) {
    $text = cmd.exe /c "call `"$vcvars`" >nul 2>nul && dumpbin /nologo /dependents `"$file`"" 2>$null
    return $text | Where-Object { $_ -match '^\s+(\S+\.dll)\s*$' } | ForEach-Object { $Matches[1] }
}

# The CRT folder of the newest installed MSVC redistributable.
$redist = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Redist\MSVC" -Directory |
    Where-Object { $_.Name -match '^\d' } | Sort-Object { [version]$_.Name } | Select-Object -Last 1
$crt = Get-ChildItem (Join-Path $redist.FullName "x64") -Directory | Where-Object { $_.Name -like "Microsoft.VC*.CRT" } | Select-Object -First 1

Copy-Item (Join-Path $Build "ps2EntryRunner.exe") (Join-Path $dest "ProjectAmp.exe")
$queue = New-Object System.Collections.Queue
$queue.Enqueue((Join-Path $Build "ps2EntryRunner.exe"))
$seen = @{}
while ($queue.Count -gt 0) {
    $file = $queue.Dequeue()
    foreach ($dll in (Get-Dependents $file)) {
        $key = $dll.ToLowerInvariant()
        if ($seen.ContainsKey($key)) { continue }
        $seen[$key] = $true
        $local = Join-Path $Build $dll
        $runtime = Join-Path $crt.FullName $dll
        if (Test-Path $local) {
            Copy-Item $local $dest
            $queue.Enqueue($local)
        } elseif (Test-Path $runtime) {
            Copy-Item $runtime $dest
        }
    }
}

Copy-Item (Join-Path $release "README.txt") $dest
Copy-Item (Join-Path $release "Diagnostics.bat") $dest
Copy-Item (Join-Path $release "Capture Performance.bat") $dest # session 32: the performance capture
Copy-Item (Join-Path $release "licenses") (Join-Path $dest "licenses") -Recurse
$notices = [System.IO.File]::ReadAllText((Join-Path $release "THIRD_PARTY_NOTICES.txt"))
if (-not $SourceUrl) {
    Write-Warning "No -SourceUrl: THIRD_PARTY_NOTICES.txt says the source is not yet published. Project Amp is GPL-3.0: publish this build's source and pass its URL before distributing the package."
    $notices = $notices.Replace("{SOURCE_URL}", "[not yet published]")
} else {
    $notices = $notices.Replace("{SOURCE_URL}", $SourceUrl)
}
[System.IO.File]::WriteAllText((Join-Path $dest "THIRD_PARTY_NOTICES.txt"), $notices.Replace("`r`n", "`n").Replace("`n", "`r`n"))
New-Item -ItemType Directory -Force (Join-Path $dest "userdata") | Out-Null

$files = Get-ChildItem $dest -File -Recurse | Where-Object { $_.FullName -notlike (Join-Path $dest "userdata\*") -and
                                                             $_.FullName -notlike (Join-Path $dest "captures\*") }
$files | Where-Object { $_.DirectoryName -eq $dest } | Sort-Object Name | ForEach-Object { "{0,-30} {1,12:N0}" -f $_.Name, $_.Length }
"licenses\                      {0} files" -f ($files | Where-Object { $_.DirectoryName -ne $dest }).Count
"package: $dest ({0:N1} MB)" -f (($files | Measure-Object -Property Length -Sum).Sum / 1MB)

if ($Zip) {
    # Entries written one by one with '/' names (PowerShell 5.1's Compress-Archive and .NET
    # Framework's ZipFile write '\'); the empty userdata folder as a directory entry.
    $zipPath = Join-Path $Out "$name-$fileVersion.zip"
    if (Test-Path $zipPath) { Remove-Item $zipPath }
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $archive = [System.IO.Compression.ZipFile]::Open($zipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in $files) {
            $rel = $f.FullName.Substring($dest.Length + 1).Replace('\', '/')
            [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $f.FullName, "$name/$rel",
                [System.IO.Compression.CompressionLevel]::Optimal)
        }
        [void]$archive.CreateEntry("$name/userdata/")
    } finally { $archive.Dispose() }
    "zip: $zipPath ({0:N1} MB)" -f ((Get-Item $zipPath).Length / 1MB)
}

if ($Installer) {
    Push-Location $release
    & $iscc /Q "/DSourceDir=$dest" "/DAppVersion=$Version" "/DAppLabel=$Label" "/DOutputDir=$Out" "ProjectAmp.iss"
    $code = $LASTEXITCODE
    Pop-Location
    if ($code -ne 0) { throw "Inno Setup failed ($code)" }
    $setup = Join-Path $Out "$name-$fileVersion-Setup.exe"
    "installer: $setup ({0:N1} MB)" -f ((Get-Item $setup).Length / 1MB)
}
