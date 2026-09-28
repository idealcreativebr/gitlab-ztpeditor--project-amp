param([string]$Runner = (Join-Path $PSScriptRoot "..\ps2xRuntime\src\runner"))
# Applies the hand edits kept in Amplitude\patches\runner\*.patch to freshly generated code
# (ps2_recomp's output copied into ps2xRuntime\src\runner). Run it once after every regeneration.
# ps2_recomp writes CRLF; each file about to be patched is converted to LF first, because the
# patches are LF. The build does not care about line endings.
$ErrorActionPreference = "Stop"
$runnerDir = (Resolve-Path $Runner).Path
$patches = @(Get-ChildItem (Join-Path $PSScriptRoot "patches\runner") -Filter *.patch | Sort-Object Name)
if ($patches.Count -eq 0) { throw "no patches found in $PSScriptRoot\patches\runner" }

$latin1 = [Text.Encoding]::GetEncoding(28591)   # byte-for-byte round trip
foreach ($patch in $patches) {
    $target = Join-Path $runnerDir $patch.BaseName   # "<name>.cpp.patch" -> "<name>.cpp"
    if (-not (Test-Path -LiteralPath $target)) { throw "missing $target - copy ps2_recomp's output there first" }
    $text = $latin1.GetString([IO.File]::ReadAllBytes($target))
    [IO.File]::WriteAllBytes($target, $latin1.GetBytes($text.Replace("`r`n", "`n")))
}

Push-Location $runnerDir
try {
    foreach ($patch in $patches) {
        & git -c core.autocrlf=false apply -p1 --whitespace=nowarn $patch.FullName
        if ($LASTEXITCODE -ne 0) { throw "failed to apply $($patch.Name) (already applied, or the generated code changed?)" }
        Write-Output "applied $($patch.Name)"
    }
}
finally { Pop-Location }
