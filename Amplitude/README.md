# Project Amp

Project Amp runs **Amplitude** (Harmonix, 2003, PlayStation 2, USA `SCUS-97258`) natively on
Windows. It is a *static recompilation* built on [PS2Recomp](https://github.com/ran-j/PS2Recomp):
the game's MIPS code is translated to C++ ahead of time and compiled into a Windows program, and
this repository adds everything the game needs around it. That covers graphics (CPU and GPU GS
backends, internal resolution, widescreen), the Harmonix synth and a register-level SPU2 with
reverb, VU1 recompilation, video playback, online play, disc/ISO and memory-card handling, save
import, the launcher and the settings menus.

## This repository contains no game data

It holds no disc image, no game executable, no music and no code generated from the game. To build
or play you need **your own copy of Amplitude (USA)**. The build reads the game's executable from
your disc and generates the game code on your own machine.

## Requirements

- Windows 10 or 11, x64
- Visual Studio 2026 (version 18) with the **Desktop development with C++** workload (MSVC + CMake)
- Git and Python 3.12
- Your Amplitude (USA) disc or an ISO of it (7-Zip can copy a file out of an ISO)
- About 15 GB of free disk space for the build

## Build it from your own disc

Run these from the repository root in a **Developer PowerShell / x64 Native Tools prompt for
VS 2026**.

1. Copy `SCUS_972.58` from the root of your disc (or ISO) into `Amplitude\`.

2. Generate the VU1 microcode translations. CMake needs these files before it can configure:

   ```powershell
   python Amplitude\tools\vu_recomp.py --elf Amplitude\SCUS_972.58 --emit ps2xRuntime\src\lib\vu\generated\ps2_vu1_programs.cpp
   python Amplitude\tools\vu_native.py --elf Amplitude\SCUS_972.58
   ```

3. Configure (this downloads raylib, SDL2, Dear ImGui and FFmpeg the first time), then build the
   recompiler:

   ```powershell
   cmake -S . -B out\build -G "Visual Studio 18 2026" -A x64
   cmake --build out\build --config RelWithDebInfo --target ps2_recomp
   ```

4. Generate the game code (writes `Amplitude\output_ida\`), then copy it into the runtime:

   ```powershell
   Push-Location Amplitude
   ..\out\build\ps2xRecomp\RelWithDebInfo\ps2_recomp.exe amplitude_ida.toml
   Pop-Location
   Copy-Item Amplitude\output_ida\*.cpp ps2xRuntime\src\runner\ -Force
   Copy-Item Amplitude\output_ida\*.h   ps2xRuntime\include\    -Force
   ```

   Git will now list `ps2xRuntime/src/runner/register_functions.cpp` as modified. That is expected:
   it is generated code, and it must not be committed.

5. Apply the project's hand edits to the generated code, then run the configure command again so
   CMake picks up the ~13,000 generated files (it lists them when it configures):

   ```powershell
   powershell -ExecutionPolicy Bypass -File Amplitude\apply_runner_patches.ps1
   cmake -S . -B out\build -G "Visual Studio 18 2026" -A x64
   ```

6. Build the game and the tests, then run the tests:

   ```powershell
   cmake --build out\build --config RelWithDebInfo --target ps2EntryRunner -- /m /p:UseMultiToolTask=true
   cmake --build out\build --config RelWithDebInfo --target ps2x_tests     -- /m /p:UseMultiToolTask=true
   out\build\ps2xTest\RelWithDebInfo\ps2x_tests.exe
   ```

7. Play: start `out\build\ps2xRuntime\RelWithDebInfo\ps2EntryRunner.exe`. The first start asks for
   your disc (a DVD drive or an ISO). **F1** opens the settings.

**Build notes**

- Always build **RelWithDebInfo**. `Release` enables whole-program optimisation and the link of
  ~13,000 generated files does not finish.
- Keep `/p:UseMultiToolTask=true`; without it MSBuild compiles one batch at a time.
- The first full build takes 20+ minutes. After that, a runtime change rebuilds in under a minute.
- Linker warning `LNK4088` is expected. If `CL.exe` crashes mid-build (it happens occasionally on
  very large builds), run the same command again.
- Rebuild after regenerating: repeat steps 4-6 whenever `amplitude_ida.toml` or the recompiler
  changes.

## Making a release package

```powershell
Amplitude\make_release.ps1 -Zip              # Amplitude\dist\Project-Amp-<version>.zip
Amplitude\make_release.ps1 -Zip -Installer   # also a Setup.exe (needs Inno Setup 7)
```

## Repository layout

| Folder | What it is |
|---|---|
| `ps2xRecomp/` | The recompiler (EE MIPS -> C++), with this project's fixes (spin-wait detection, hooks, FPU semantics, ...) |
| `ps2xRuntime/` | The runtime: kernel and syscalls, GS (CPU and GPU backends), VU1 (interpreter and recompiled overlays), VIF/GIF, IPU/MPEG, SPU2 mixer and the Harmonix synth, disc, saves, settings, menus and the launcher |
| `ps2xIOP/` | IOP services: synth/softFX, ezNet, USB keyboard, host networking |
| `ps2xTest/` | Unit tests |
| `Amplitude/` | The game's recompiler config (`amplitude_ida.toml`, the `amp_ida.csv` function map), the hand-edit patches, Python analysis tools, test and profiling scripts, and the release packaging |

Many helper scripts in `Amplitude/` were written for the author's machine and contain its paths
(for example `G:\Coding\PS2Recomp` or a Visual Studio Enterprise install). Adjust them before use.

## License

GPL-3.0, like PS2Recomp (see `LICENSE`). Third-party components and their licenses are listed in
`Amplitude/release/THIRD_PARTY_NOTICES.txt` and `Amplitude/release/licenses/`. The SPU2 envelope
follows DuckStation's (GPL-3.0).

*Amplitude* is a trademark of its owners (Harmonix / Sony Interactive Entertainment). This project
is not affiliated with or endorsed by them.
