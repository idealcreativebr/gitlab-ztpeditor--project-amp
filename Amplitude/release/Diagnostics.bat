@echo off
rem Starts Project Amp with performance diagnostics. Play the part that runs badly for a minute or
rem two (and try the settings you want to compare - each one gets its own line), then close the game.
rem The summary is project-amp-perf.txt and the full log project-amp.log, in your saves folder:
rem the "userdata" folder next to ProjectAmp.exe (this zip), or %APPDATA%\Project Amp (installed).
start "" "%~dp0ProjectAmp.exe" --diagnostics
