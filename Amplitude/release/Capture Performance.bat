@echo off
setlocal
rem Project Amp - performance capture. Starts the game with --capture: while you play it records what
rem a stutter report needs (the PC's hardware and Windows settings, the timing of every frame, CPU /
rem GPU / memory use once a second, the game's log). When the game closes, this window packs it all
rem into one .zip in the "captures" folder next to this file.
title Project Amp - performance capture
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`powershell -NoProfile -Command "Get-Date -Format yyyyMMdd-HHmmss"`) do set "STAMP=%%i"
if not defined STAMP set "STAMP=%RANDOM%%RANDOM%"
set "CAPDIR=%~dp0captures\capture-%STAMP%"
set "PS2X_CAPTURE_WHERE=%TEMP%\project-amp-capture-%STAMP%.txt"
echo.
echo  PROJECT AMP - PERFORMANCE CAPTURE
echo  ---------------------------------
echo  The game starts now with the capture on. Play the parts that stutter or hitch
echo  - a few songs is plenty - and press F9 right after you notice a stutter: that
echo  marks the moment in the capture. Then close the game the normal way.
echo.
echo  What is recorded: this PC's hardware and Windows settings, the timing of every
echo  frame, CPU / GPU / memory use once a second, the game's own log, and the names
echo  of other programs that were busy at the time. Nothing else from the PC.
echo.
echo  Leave this window open - it packs the capture when the game closes.
echo.
start "" /wait "%~dp0ProjectAmp.exe" "--capture=%CAPDIR%"
rem If this folder could not be written, the game put the capture elsewhere and says where.
if exist "%CAPDIR%\system.txt" goto pack
if exist "%PS2X_CAPTURE_WHERE%" set /p CAPDIR=<"%PS2X_CAPTURE_WHERE%"
:pack
if exist "%PS2X_CAPTURE_WHERE%" del "%PS2X_CAPTURE_WHERE%"
echo  The game has closed. Packing the capture...
powershell -NoProfile -Command "Compress-Archive -LiteralPath $env:CAPDIR -DestinationPath ($env:CAPDIR + '.zip') -Force"
if not exist "%CAPDIR%.zip" goto nozip
echo.
echo  Done: %CAPDIR%.zip
echo  Bring that one file back. The folder next to it holds the same files, unpacked.
if not defined PROJECT_AMP_NO_EXPLORER explorer /select,"%CAPDIR%.zip"
goto end
:nozip
echo.
echo  Could not make the .zip - bring this folder instead:
echo  %CAPDIR%
:end
echo.
pause
