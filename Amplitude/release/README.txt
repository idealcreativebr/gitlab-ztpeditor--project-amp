PROJECT AMP
===========

Amplitude (Harmonix, 2003) for PlayStation 2, running natively on Windows: the game's program is
statically recompiled for PC. You play from YOUR OWN COPY of the game - nothing from the game's
disc (music, graphics, video) comes with Project Amp.


WHAT YOU NEED
-------------
* Windows 10 or 11, 64-bit, and a graphics card with OpenGL 3.3.
* Amplitude for PlayStation 2, North American release (SCUS-97258), either
    - the disc itself, in a DVD drive on this PC, or
    - a disc image (.iso) you made from your disc.
  Other regions and other versions are not supported (Project Amp is built from this exact disc).


FIRST START
-----------
Start Project Amp. The first time, it asks where the game is:
* "Play from the disc in a DVD drive" - put the disc in and pick the drive. The game reads the
  disc as the PS2 did, load times included - for nostalgia.
* "Or from a disc image" - pick your .iso file.
The choice is checked and remembered. If the disc is missing or the image has moved, the same
screen comes back.

That first start plays like a console: the loading screen, the Sony logo and the intro movie
(START skips the movie). From then on Project Amp opens at its launcher - the game is already at
its title screen behind it a few seconds later - with Play, Settings and Quit. To see the intro at
every start again, turn off "Skip the intro" (Settings > Game).


BRING YOUR SAVES
----------------
"Import saves..." on the first screen (or F1 > Game > Saves in the game) copies your Amplitude saves -
your FreQs and remixes - from:
* PCSX2: its memory cards are found by themselves (Documents\PCSX2\memcards); folder memory cards
  work too.
* A real PS2: a memory card image from a MemCard PRO (.mc2), SD2PSX (.mcd), Open PS2 Loader
  (.vmc, .bin) or a card dump; or saves copied off the console with uLaunchELF (.psu, or the save
  folder), Action Replay MAX (.max), CodeBreaker (.cbs), SharkPort / X-Port (.sps, .xps), or a PS3
  (.psv). SD cards and USB sticks that are plugged in are searched too; you can also drop a file
  onto the window.
Only Amplitude's saves are copied. A save it replaces is kept in the save_backups folder.


CONTROLS
--------
* A game controller (PlayStation, Xbox, Switch Pro and most others) is the PS2 controller, with
  vibration.
* The PC keyboard is the PS2's USB keyboard: it types wherever the game accepts text (profile
  names, online chat).
* No controller? In F1 > Controls, turn on "Keyboard plays too":
    Arrows or W A S D   directions         X or Space   Cross        C or Esc   Circle
    Z                   Square             V            Triangle
    Q / E               L1 / R1            Left / Right Shift   L2 / R2
    Enter               START              Tab          SELECT
  While the game's on-screen keyboard is open it types instead; F3 switches by hand.
* F1 / F2   Settings - on a controller, hold SELECT (a tap still switches the camera view in a
            song) or press Home / Guide: window / fullscreen, resolution, aspect ratio (Fill
            screen: any monitor shape, or 16:9), volume, audio / video sync (automatic: the
            picture and the sound hit together), controller setup, the launcher, skip the intro,
            the game disc, saves, cheats. Each tab's Advanced section has the rest: the frame
            rate (your display's, or the PS2's 59.94 Hz), VSync, exclusive audio, the sync
            fine-tune and more. The mouse pointer hides in fullscreen until the mouse moves.
* Alt+Enter Fullscreen on / off.
* Esc       Quit (asks first).


YOUR SAVES AND SETTINGS
-----------------------
* The zip (portable): in the "userdata" folder next to ProjectAmp.exe. Keep that folder when you
  update; delete it to use the installed location below instead.
* Installed with the setup program: in %APPDATA%\Project Amp (uninstalling leaves it alone).
Inside:
  mc0\                the memory card (your FreQs, unlocked songs, remixes)
  save_backups\       saves an import replaced
  settings.ini        settings
  project-amp.log     a log of the last run - include it if you report a problem
Back up mc0 to keep your progress. F1 > Game > "Open the saves folder" opens it.


IF IT RUNS SLOWLY
-----------------
* Laptops with two GPUs: Project Amp asks for the NVIDIA / AMD GPU. If it still runs on the
  integrated one, set ProjectAmp.exe to "High performance" in Windows Settings > System > Display >
  Graphics (or in the NVIDIA Control Panel), and play plugged in.
* Lower "Resolution" in F1 > Video - "Match window" on a large screen can mean 4x or more.
* To report a problem: start Diagnostics.bat (installed: the "Project Amp (diagnostics)" shortcut),
  play the part that runs badly for a minute or two - try the settings you want to compare, each
  gets its own line - then close the game and send project-amp-perf.txt (short) and
  project-amp.log from your saves folder.
* Stutter or hitching: start "Capture Performance.bat", play the songs that hitch and press F9
  right after you see a stutter, then close the game. The window packs everything into one .zip
  in the "captures" folder next to ProjectAmp.exe - send that file. It holds this PC's hardware
  and Windows settings, the timing of every frame, CPU / GPU / memory use once a second, the
  game's log and the names of other programs that were busy while you played.


ONLINE
------
Amplitude's online mode connects through the PS Rewired revival service: its DNS server is
preset as online_dns in settings.ini (empty it to use the PC's own).


LICENSES
--------
Project Amp is free software under the GNU GPL, version 3, built on PS2Recomp. It uses raylib,
GLFW, SDL, Dear ImGui, rlImGui, FFmpeg and others: see THIRD_PARTY_NOTICES.txt and the licenses
folder. Amplitude is (c) 2003 Sony Computer Entertainment America / Harmonix Music Systems;
Project Amp is an unofficial fan project, not affiliated with or endorsed by either.
