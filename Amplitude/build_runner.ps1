param([string]$Target = "ps2EntryRunner", [string]$Log = "")
# Builds a target in the VS 18 x64 developer environment (RelWithDebInfo; see AMPLITUDE_RECOMP.md 5).
$vcvars = "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
$cmd = "call `"$vcvars`" >nul && cmake --build out\build --config RelWithDebInfo --target $Target -- /m:24 /nr:false /p:UseMultiToolTask=true /p:CL_MPCount=56"
Push-Location "G:\Coding\PS2Recomp"
if ($Log) { & cmd.exe /c $cmd > $Log 2>&1; $code = $LASTEXITCODE; Get-Content $Log -Tail 12 }
else { & cmd.exe /c $cmd; $code = $LASTEXITCODE }
Pop-Location
Write-Output "build exit code: $code"
