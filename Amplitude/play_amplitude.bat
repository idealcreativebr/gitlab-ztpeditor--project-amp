@echo off
rem Launches the recompiled Amplitude with the session-16 defaults (GPU backend, native VU1/VU0,
rem VIF1 worker thread). Session 20: play with a controller (DualSense, DualShock 4, Xbox, Switch
rem   Pro...), which also vibrates when the game rumbles. The PC keyboard is the PS2's USB keyboard:
rem   it types wherever the game accepts text. F1 debugger, F2 settings (Vibration on/off, and
rem   "Keyboard also works as a controller" for the old keyboard-as-pad mapping).
rem Session 21: F2 also has Audio (volume, mute in the background). The sound is the PS2's SPU2
rem   modelled register for register (2 x 24 voices, SYNTH_S's own voice stealing and levels).
rem The runtime logs a lot; it goes to play.log instead of this window (printing to a console
rem would slow the game down).
setlocal
set "PS2X_CD_IMAGE=G:\Coding\PS2Recomp\Amplitude\Amplitude (USA).iso"
rem TEMP (session 21): audio levels, voices per core, stolen voices and clipping every 2 s in
rem play.log - checks the new SPU2 model in real play. Cheap; remove when the audio work is closed.
set "PS2X_AUDIO_STATS=1"
rem Uncomment to skip the intro movie:
rem set "PS2X_SKIP_MOVIE=1"
cd /d "G:\Coding\PS2Recomp\Amplitude"
rem Keep the previous session's log as play_prev.log(.out).
if exist play.log move /y play.log play_prev.log >nul
if exist play.log.out move /y play.log.out play_prev.log.out >nul
echo Amplitude is running - close its window to quit. Log: %CD%\play.log
"G:\Coding\PS2Recomp\out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe" "G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58" > play.log.out 2> play.log
