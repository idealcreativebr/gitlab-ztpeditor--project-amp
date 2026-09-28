param([string]$Runner = (Join-Path $PSScriptRoot "..\ps2xRuntime\src\runner"))
# Applies the hand edits kept in Amplitude\patches\runner\*.patch to freshly generated code
# (ps2_recomp's output copied into ps2xRuntime\src\runner). Run it once after every regeneration.
# - ps2_recomp writes CRLF; each file about to be patched is converted to LF first, and the patches
#   are applied from LF copies too (a checkout may have given them CRLF). The build does not care.
# - git apply is run as a plain "patch" tool: inside a repository it would read the paths as
#   relative to the repository root and silently skip every file of this ignored folder.
# - Every patch is checked afterwards (reverse-applies cleanly = it is really in).
$ErrorActionPreference = "Stop"
$runnerDir = (Resolve-Path $Runner).Path
$patches = @(Get-ChildItem (Join-Path $PSScriptRoot "patches\runner") -Filter *.patch | Sort-Object Name)
if ($patches.Count -eq 0) { throw "no patches found in $PSScriptRoot\patches\runner" }

$latin1 = [Text.Encoding]::GetEncoding(28591)   # byte-for-byte round trip
function ConvertTo-Lf([string]$from, [string]$to) {
    $text = $latin1.GetString([IO.File]::ReadAllBytes($from))
    [IO.File]::WriteAllBytes($to, $latin1.GetBytes($text.Replace("`r`n", "`n")))
}

$work = Join-Path ([IO.Path]::GetTempPath()) ("amp_patches_" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory $work | Out-Null
$oldCeiling = $env:GIT_CEILING_DIRECTORIES
$env:GIT_CEILING_DIRECTORIES = Split-Path $runnerDir -Parent   # git must not find a repository here
Push-Location $runnerDir
try {
    foreach ($patch in $patches) {
        $target = Join-Path $runnerDir $patch.BaseName   # "<name>.cpp.patch" -> "<name>.cpp"
        if (-not (Test-Path -LiteralPath $target)) { throw "missing $target - copy ps2_recomp's output there first" }
        ConvertTo-Lf $target $target
        $lfPatch = Join-Path $work $patch.Name
        ConvertTo-Lf $patch.FullName $lfPatch
        & git -c core.autocrlf=false apply -p1 --whitespace=nowarn $lfPatch
        if ($LASTEXITCODE -ne 0) { throw "failed to apply $($patch.Name) (already applied, or the generated code changed?)" }
        & git -c core.autocrlf=false apply -p1 --reverse --check $lfPatch
        if ($LASTEXITCODE -ne 0) { throw "$($patch.Name) reported success but is not in $target" }
        Write-Output "applied $($patch.Name)"
    }
}
finally {
    Pop-Location
    $env:GIT_CEILING_DIRECTORIES = $oldCeiling
    Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
}
