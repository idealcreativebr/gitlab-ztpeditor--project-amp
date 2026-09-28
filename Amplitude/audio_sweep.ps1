param([int[]]$Buffers = @(64, 128, 256), [int]$Seconds = 70)
# How small can the audio buffer go before the pull rate stops holding? The machine is under a
# realistic worst case here - 30 raster workers plus the guest - which is when an audio thread is
# most likely to miss its deadline.
$env:PS2X_SKIP_MOVIE = "1"
$env:PS2X_VU_RECOMP = "1"
$env:PS2X_AUDIO_TEST = "1"
$env:PS2X_AUDIO_STATS = "1"
foreach ($b in $Buffers) {
    Get-Process ps2EntryRunner -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Seconds 2
    $env:PS2X_AUDIO_BUFFER = "$b"
    $name = "aud_b$b"
    & "G:\Coding\PS2Recomp\Amplitude\run_boot.ps1" -Name $name -Seconds $Seconds | Out-Null
    $lines = Select-String -Path "G:\Coding\PS2Recomp\Amplitude\$name.log" -Pattern "^\[audio\] pulled" |
             Select-Object -Skip 1
    $rates = $lines | ForEach-Object { if ($_.Line -match "pulled (\d+) frames") { [int]$Matches[1] } }
    if ($rates) {
        $mean = ($rates | Measure-Object -Average).Average
        $min  = ($rates | Measure-Object -Minimum).Minimum
        Write-Output ("buffer {0,4} frames = {1,5:N2} ms : mean {2,6:N0} frames/s, min {3,6:N0}, windows {4}" -f `
                      $b, (1000.0*$b/48000.0), $mean, $min, $rates.Count)
    } else {
        Write-Output ("buffer {0,4} frames : no data" -f $b)
    }
}
Remove-Item Env:PS2X_AUDIO_BUFFER -ErrorAction SilentlyContinue
