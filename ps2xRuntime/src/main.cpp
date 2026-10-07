#include "ps2_runtime.h"
#include "games_database.h"
#include "runtime/ps2_disc.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#include "ps2_disc_setup.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <vector>
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_perf_report.h"
#include "runtime/ps2_capture.h"
#include <ctime>

#if defined(_WIN32)
// Laptops with two GPUs (session 22): the drivers run a program on the discrete NVIDIA / AMD GPU
// when its EXE exports these - otherwise an OpenGL program usually lands on the integrated GPU,
// which keeps up at 2-3x internal resolution and falls apart above.
extern "C"
{
    __declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               capture::finish(); // session 32: the capture's files complete
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();

    try
    {
        // Two layouts (session 22). DEVELOPER: an ELF path on the command line, the extracted disc
        // folder beside it, PS2X_CD_IMAGE for sector reads - as ever. RELEASE: no path - the game
        // comes from the player's own disc (an image, or the disc in a DVD drive), chosen on the
        // first-boot screen and remembered; saves and settings live in the user data folder.
        // "--choose-disc" shows the disc choices even when a remembered disc is fine; "--import-saves"
        // opens the save import first (F2's "Import saves" restarts the game with it).
        // "--diagnostics" turns on the frame/GPU statistics and the pasteable summary (ps2_perf_report.h).
        // "--capture[=<folder>]" (session 32) = --diagnostics + the performance capture
        // (ps2_capture.h): a folder with the machine, every frame, a sample a second and the log.
        bool forceDiscChoice = false;
        bool importSaves = false;
        bool diagnostics = false;
        bool captureOn = false;
        std::string captureFolder;
        std::vector<char *> args(argv, argv + argc);
        for (auto it = args.begin() + (args.empty() ? 0 : 1); it != args.end();)
        {
            const std::string arg = *it != nullptr ? std::string(*it) : std::string();
            if (arg == "--choose-disc" || arg == "--import-saves" || arg == "--diagnostics")
            {
                (arg == "--choose-disc" ? forceDiscChoice : arg == "--import-saves" ? importSaves : diagnostics) = true;
                it = args.erase(it);
            }
            else if (arg == "--capture" || arg.rfind("--capture=", 0) == 0)
            {
                captureOn = diagnostics = true;
                if (arg.size() > 10u)
                {
                    // The wide command line's copy: argv is in the ANSI code page.
                    captureFolder = capture::argumentAfter("--capture=");
                    if (captureFolder.empty())
                        captureFolder = arg.substr(10);
                }
                it = args.erase(it);
            }
            else
                ++it;
        }
        if (const std::string env = capture::environment("PS2X_CAPTURE"); !env.empty() && !captureOn)
        {
            captureOn = diagnostics = true;
            captureFolder = env == "1" ? std::string() : env;
        }
        if (diagnostics)
        {
            for (const char *name : {"PS2X_DIAGNOSTICS", "PS2X_PRESENT_STATS", "PS2X_GPU_STATS", "PS2X_VBLANK_STATS"})
            {
#if defined(_WIN32)
                _putenv_s(name, "1");
#else
                setenv(name, "1", 1);
#endif
            }
        }
        if (captureOn)
        {
            // The audio pull rate and every screen change, into the capture's stamped log. The
            // per-frame timeline and the cheap slow-event lines follow capture::enabled() itself;
            // NOT PS2X_CATCHUP_TRACE, whose per-command timing read the clock twice per primitive
            // (a third of the GS execution time on one PC - the first capture build's own cost).
            for (const char *name : {"PS2X_AUDIO_STATS", "PS2X_SCREEN_LOG"})
            {
#if defined(_WIN32)
                _putenv_s(name, "1");
#else
                setenv(name, "1", 1);
#endif
            }
        }
        argc = static_cast<int>(args.size());
        argv = args.data();
        bool developerLayout = argc >= 2 && argv[1] && argv[1][0] != '\0';
#if defined(PS2X_DEFAULT_BOOT_ELF)
        developerLayout = true;
#endif

        std::string filePathStr;
        std::string elfName;
        std::string userData;
        if (developerLayout)
        {
            std::filesystem::path pathObj = getExecutablePath(argc, argv);
            filePathStr = pathObj.string();
            elfName = pathObj.filename().string();
        }
        else
        {
            elfName = ps2disc::expectedGame().bootElf;
            filePathStr = std::string("cdrom0:\\") + elfName + ";1";
            userData = ps2disc::userDataDirectory();
#if defined(_WIN32)
            // Started from Explorer, a windowed app has nowhere to print: the log goes to the user
            // data folder (a fresh one each run). Output someone redirected stays where it is.
            {
                const std::filesystem::path base(std::u8string(userData.begin(), userData.end()));
                if (_fileno(stderr) < 0)
                    _wfreopen((base / "project-amp.log").c_str(), L"w", stderr);
                if (_fileno(stdout) < 0)
                    _wfreopen((base / "project-amp.out.log").c_str(), L"w", stdout);
            }
#endif
            if (const char *settings = std::getenv("PS2X_SETTINGS"); settings == nullptr || *settings == 0)
            {
                const std::string settingsFile = userData + "\\settings.ini";
#if defined(_WIN32)
                _putenv_s("PS2X_SETTINGS", settingsFile.c_str());
#else
                setenv("PS2X_SETTINGS", settingsFile.c_str(), 1);
#endif
            }
            perfreport::setOutputPath(userData + "\\project-amp-perf.txt");
        }
        if (captureOn)
        {
            // Session 32: the capture's folder - the one asked for, else captures\capture-<time> beside
            // the program (the zip's folder), else in the user data folder.
            char stamp[32] = {};
            const std::time_t now = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &now);
#else
            localtime_r(&now, &tm);
#endif
            std::strftime(stamp, sizeof(stamp), "capture-%Y%m%d-%H%M%S", &tm);
            std::vector<std::string> candidates;
            if (!captureFolder.empty())
                candidates.push_back(captureFolder);
            std::error_code ec;
            std::filesystem::path exeDir = developerLayout ? std::filesystem::current_path(ec) : std::filesystem::path();
            if (!developerLayout)
            {
                const std::string folder = capture::programFolder();
                if (!folder.empty())
                    exeDir = std::filesystem::path(std::u8string(folder.begin(), folder.end()));
            }
            if (!exeDir.empty())
            {
                const std::u8string dir = (exeDir / "captures" / stamp).u8string();
                candidates.emplace_back(dir.begin(), dir.end());
            }
            if (!userData.empty())
                candidates.push_back(userData + "\\captures\\" + stamp);
            bool started = false;
            for (const std::string &candidate : candidates)
                if ((started = capture::start(candidate)))
                {
                    perfreport::setOutputPath(candidate + "\\perf-summary.txt");
                    // "Capture Performance.bat" packs the folder this names when the game closes.
                    if (const std::string where = capture::environment("PS2X_CAPTURE_WHERE"); !where.empty())
                        capture::writeForBatchFile(where, candidate);
                    break;
                }
            if (started)
            {
                const char *settings = std::getenv("PS2X_SETTINGS");
                capture::noteSettingsFile(settings != nullptr && *settings != 0 ? std::string(settings) : "ps2x_settings.ini");
                if (developerLayout)
                    if (const char *image = std::getenv("PS2X_CD_IMAGE"); image != nullptr && *image != 0)
                        capture::noteDisc(false, image);
            }
        }
        // The machine (always logged: GPUs, power, Windows) - the first thing a bug report needs.
        perfreport::logSystem();
        if (perfreport::enabled())
            std::cerr << "[diagnostics] on: frame, GPU and VBlank statistics every 2 s; summary in project-amp-perf.txt"
                      << std::endl;
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (!developerLayout)
        {
            windowTitle = "Project Amp"; // the release's name (session 22)
        }
        else if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

#if (defined(_WIN32) || defined(__linux__)) && !defined(__ANDROID__) && !defined(PLATFORM_VITA)
        // The OpenGL rasterizer is the runner's default since session 16 (AMPLITUDE_RECOMP.md 4
        // #137, #145). It has to be chosen before the runtime - and its GS - is constructed.
        // PS2X_GS_BACKEND=cpu keeps the CPU reference; unit tests and tools that build a GS
        // themselves are unaffected. Without usable GL 3.3 the GPU backend falls back to its
        // internal CPU model by itself.
        if (const char *backend = std::getenv("PS2X_GS_BACKEND"); backend == nullptr || *backend == 0)
        {
#if defined(_WIN32)
            _putenv_s("PS2X_GS_BACKEND", "gpu");
#else
            setenv("PS2X_GS_BACKEND", "gpu", 0);
#endif
        }
#endif
        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!developerLayout)
        {
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
            if (!ps2DiscSetupRun(forceDiscChoice, importSaves))
            {
                perfreport::flush();
                capture::finish();
                std::cout.flush();
                std::cerr.flush();
                std::_Exit(0); // the player closed the window
            }
#else
            {
                std::string error;
                const char *env = std::getenv("PS2X_DISC");
                std::unique_ptr<ps2disc::Disc> disc =
                    ps2disc::openFromSetting(env && *env ? std::string(env) : hostSettings().discSource, error);
                const ps2disc::Identity identity = disc ? disc->identify() : ps2disc::Identity{};
                if (!disc || !identity.matches)
                {
                    std::cerr << "[disc] " << (disc ? identity.message : error) << std::endl;
                    return 1;
                }
                ps2disc::setCurrent(std::move(disc));
            }
#endif
            // Saves, the settings and host: paths in the user data folder; the disc serves cdrom0:.
            PS2Runtime::IoPaths paths;
            const std::filesystem::path base(std::u8string(userData.begin(), userData.end()));
            paths.elfPath = base / elfName;
            paths.elfDirectory = base;
            paths.hostRoot = base;
            paths.cdRoot = base;
            paths.mcRoot = base / "mc0";
            if (ps2disc::current()->kind() == ps2disc::Disc::Kind::Image)
            {
                const std::string &image = ps2disc::current()->description();
                paths.cdImage = std::filesystem::path(std::u8string(image.begin(), image.end()));
            }
            PS2Runtime::setIoPaths(paths);
            capture::noteDisc(ps2disc::current()->kind() == ps2disc::Disc::Kind::Drive, ps2disc::current()->description());
            std::cerr << "[disc] playing from " << ps2disc::current()->description() << "; user data in " << userData
                      << std::endl;
        }

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // The launcher (session 23): the game boots behind it and waits at its title screen until
        // "Play". Every normal start of the release layout - not right after the player went through
        // the disc choices or the save import, nor in the developer layout. PS2X_LAUNCHER=0/1 overrides.
        {
            bool launcher = !developerLayout && hostSettings().launcher && !ps2DiscSetupShown();
            if (const char *env = std::getenv("PS2X_LAUNCHER"); env != nullptr && *env != 0)
                launcher = *env != '0';
            ps2LauncherSetActive(launcher);
            // Session 24: with skip intro on it covers the boot; off, the intro plays in view first.
            ps2LauncherSetBootHidden(launcher && hostSettings().skipIntroMovie);
            // ...and runs at host speed until the title (PS2X_BOOT_TURBO=0: real time).
            {
                const char *turbo = std::getenv("PS2X_BOOT_TURBO");
                if (launcher && hostSettings().skipIntroMovie && !(turbo != nullptr && *turbo == '0'))
                    ps2EeSetTurbo(true);
            }
            if (launcher)
                std::cerr << "[launcher] on: the game waits at its title screen"
                          << (hostSettings().skipIntroMovie ? "" : " (after the intro, in view)") << std::endl;
        }
#endif
        // Session 24: the first start of the release layout plays the whole intro; reaching the title
        // turns skip intro on for every start after it (ps2_runtime.cpp).
        ps2IntroSetFirstBoot(!developerLayout && !hostSettings().introSeen);

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        runtime.run();
        perfreport::flush();
        capture::finish();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }
    capture::finish();

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
