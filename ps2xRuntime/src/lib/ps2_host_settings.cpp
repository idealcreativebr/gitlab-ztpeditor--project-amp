#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_capture.h"
#include "runtime/ps2_audio_mixer.h"
#include "runtime/ps2_harmonix_synth.h"
#include "runtime/ps2_audio_wasapi.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "ps2x/iop/host_net.h"

#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstdio>
#include <utility>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h> // DWM_TIMING_INFO only; the function is looked up at run time
#endif

void hostEnableDpiAwareness()
{
#if defined(_WIN32)
    // Looked up at run time: SetProcessDpiAwarenessContext is Windows 10 1703+.
    using SetContext = BOOL(WINAPI *)(HANDLE);
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll"))
    {
        if (auto set = reinterpret_cast<SetContext>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")))
            set(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4))); // PER_MONITOR_AWARE_V2
    }
#endif
}

float hostWindowDpiScale(void *nativeWindow)
{
#if defined(_WIN32)
    using GetDpi = UINT(WINAPI *)(HWND);
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll"))
    {
        if (auto get = reinterpret_cast<GetDpi>(GetProcAddress(user32, "GetDpiForWindow")))
        {
            const UINT dpi = nativeWindow != nullptr ? get(static_cast<HWND>(nativeWindow)) : 0u;
            if (dpi != 0u)
                return static_cast<float>(dpi) / 96.0f;
        }
    }
#endif
    (void)nativeWindow;
    return 1.0f;
}

namespace
{
    HostSettings g_settings;
    std::atomic<float> g_widescreenFactor{1.0f};

    // PS2X_SETTINGS=<path> overrides the file (tests, side-by-side builds; the release layout sets it
    // to the user data folder). UTF-8, so a folder under a non-ASCII user name opens too.
    std::filesystem::path settingsPath()
    {
        const char *path = std::getenv("PS2X_SETTINGS");
        const std::string text = path != nullptr && *path != 0 ? std::string(path) : std::string("ps2x_settings.ini");
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
    }
}

bool hostCpuThreadsFewer()
{
    // The game thread, the main thread, the VIF1 worker and the GIF worker are all busy every
    // frame: on four logical processors or fewer they cannot each have one (session 32).
    const unsigned n = std::thread::hardware_concurrency();
    return n != 0u && n <= 4u;
}

// Session 33: Windows handles most device interrupts on logical processor 0 (and 1, its SMT sibling).
// In an uncapped run on a 16-core desktop CPU 0 spent ~20% of its time in the GPU's interrupt handler
// and DPCs (dxgkrnl, nvlddmkm), CPU 1 ~6% (USB), every other CPU under 1% (ETW s33_bm1) - and the game
// thread lost that time whenever the scheduler put it there. So the hot threads leave those two out of
// their affinity - only when the process has more than 4 logical processors (with fewer, each one is
// needed). PS2X_AVOID_CPU0=0 turns it off.
void hostPlaceHotThread(const char *name)
{
#if defined(_WIN32)
    static const bool s_enabled = []()
    {
        const char *value = std::getenv("PS2X_AVOID_CPU0");
        return value == nullptr || *value == 0 || *value != '0';
    }();
    if (!s_enabled)
        return;
    DWORD_PTR processMask = 0, systemMask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask))
        return;
    const DWORD_PTR mask = processMask & ~static_cast<DWORD_PTR>(3);
    if (std::popcount(static_cast<uint64_t>(processMask)) <= 4 || std::popcount(static_cast<uint64_t>(mask)) < 4)
        return;
    if (SetThreadAffinityMask(GetCurrentThread(), mask) != 0)
        std::fprintf(stderr, "[threads] %s kept off logical processors 0-1\n", name ? name : "thread");
#else
    (void)name;
#endif
}

void hostLogThreadStack(const char *name)
{
#if defined(_WIN32)
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    const unsigned long long kb = static_cast<unsigned long long>(high - low) / 1024ull;
    std::fprintf(stderr, "[threads] %s stack: %llu KB%s\n", name ? name : "thread", kb,
                 kb < 4096ull ? " - TOO SMALL: big guest functions (online) overflow it" : "");
#else
    (void)name;
#endif
}

HostSettings &hostSettings()
{
    return g_settings;
}

void hostSettingsLoad()
{
    hostDefaultKeyBindings(g_settings.keyBindings);
    struct ApplyAfter
    {
        ~ApplyAfter() { ps2wasapi::setExclusive(g_settings.audioExclusive); } // before the audio opens
    } applyAfter;
    std::ifstream in(settingsPath());
    if (!in)
        return;
    int version = 1; // a file without settings_version
    struct Migrate
    {
        int &version;
        ~Migrate()
        {
            // Session 35: RC7-RC9 (version 2) made the PS2's frame rate the default; "match the display"
            // is the default again - such a file takes it once.
            if (version == 2)
                g_settings.frameRate = 0;
        }
    } migrate{version};
    std::string line;
    while (std::getline(in, line))
    {
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line.empty() || line[0] == '#' || line[0] == ';')
            continue;
        std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1u);
        key.erase(std::remove_if(key.begin(), key.end(), [](char c) { return c == ' ' || c == '\t'; }), key.end());
        const int number = std::atoi(value.c_str());
        HostSettings &s = g_settings;
        if (key == "settings_version")
            version = number;
        else if (key == "internal_scale")
            s.internalScale = std::clamp(number, 0, 8);
        else if (key == "aspect")
            s.aspect = static_cast<HostSettings::Aspect>(std::clamp(number, 0, 2));
        else if (key == "widescreen_camera")
            s.widescreenCamera = number != 0;
        else if (key == "window_mode")
            s.windowMode = static_cast<HostSettings::WindowMode>(std::clamp(number, 0, 2));
        else if (key == "bilinear")
        {
            s.bilinear = number != 0;
            s.scaleFilter = s.bilinear ? std::max(1, s.scaleFilter) : 0;
        }
        else if (key == "cpu_threads")
        {
            s.cpuThreads = std::clamp(number, 0, 2);
        }
        else if (key == "frame_rate")
        {
            s.frameRate = std::clamp(number, 0, 1);
        }
        else if (key == "scale_filter")
        {
            s.scaleFilter = std::clamp(number, 0, 2);
            s.bilinear = s.scaleFilter != 0;
        }
        else if (key == "vsync")
            s.vsync = number != 0;
        else if (key == "window_width")
            s.windowWidth = std::max(0, number);
        else if (key == "window_height")
            s.windowHeight = std::max(0, number);
        else if (key == "keyboard_controls")
            s.keyboardAsController = number != 0;
        else if (key == "vibration")
            s.vibration = number != 0;
        else if (key == "pad_driver")
            s.padDriver = std::clamp(number, 0, 2);
        else if (key == "pad_order")
        {
            std::string order = value;
            order.erase(std::remove_if(order.begin(), order.end(), [](char c) { return c == ' ' || c == '\t' || c == '\r'; }), order.end());
            s.padOrder = order;
        }
        else if (key == "multitap")
            s.multitap = std::clamp(number, 0, 2);
        else if (key == "keyboard_player")
            s.keyboardPlayer = std::clamp(number - 1, 0, 3);
        else if (key == "rumble_delay_ms")
            s.rumbleDelayMs = std::clamp(number, -1, 100);
        else if (key == "select_menu")
            s.selectOpensMenu = number != 0;
        else if (key.rfind("key_", 0) == 0)
        {
            for (int b = 0; b < HostSettings::kKeyBindButtons; ++b)
            {
                if (key.compare(4, std::string::npos, kKeyBindNames[b]) != 0)
                    continue;
                const size_t comma = value.find(',');
                s.keyBindings[b][0] = std::clamp(std::atoi(value.c_str()), 0, 511);
                s.keyBindings[b][1] = comma != std::string::npos ? std::clamp(std::atoi(value.c_str() + comma + 1), 0, 511) : 0;
            }
        }
        else if (key == "volume")
            s.volume = std::clamp(number, 0, 100);
        else if (key == "mute_unfocused")
            s.muteUnfocused = number != 0;
        else if (key == "audio_exclusive")
            s.audioExclusive = number != 0;
        else if (key == "av_sync")
            s.avSync = number != 0;
        else if (key == "av_offset_ms")
            s.avOffsetMs = std::clamp(number, HostSettings::kAvOffsetMinMs, HostSettings::kAvOffsetMaxMs);
        else if (key == "skip_intro")
            s.skipIntroMovie = number != 0;
        else if (key == "intro_seen")
            s.introSeen = number != 0;
        else if (key == "launcher")
            s.launcher = number != 0;
        else if (key == "disc")
        {
            std::string disc = value;
            while (!disc.empty() && (disc.back() == '\r' || disc.back() == ' ' || disc.back() == '\t'))
                disc.pop_back();
            s.discSource = disc;
        }
        else if (key == "online_dns")
        {
            std::string dns = value;
            dns.erase(std::remove_if(dns.begin(), dns.end(), [](char c) { return c == ' ' || c == '\t' || c == '\r'; }), dns.end());
            s.onlineDns = dns;
        }
    }
}

int hostRumbleDelayMs()
{
    if (g_settings.rumbleDelayMs >= 0)
        return g_settings.rumbleDelayMs;
    // The music: the synth plays each note ps2SynthCompensationMs() early (at most path - 1) and
    // the console's own DAC/TV take ~1 ms, so it is heard (path - early - 1) ms after a console's.
    const double path = ps2AudioMixer().outputPathLatencyMs() + ps2wasapi::extraDelayMs(); // + the sync's hold-back
    const double early = ps2SynthCompensationMs();
    const double musicLate = std::max(0.0, path - early - 1.0);
    // The motors: libpad hands the actuator bytes to padman, which sends them with the next SIO2
    // transfer at VBlank - the game sets them ~2.5 ms after one VBlank, so ~14 ms later. Here they
    // reach the controller within the PadPoll thread's 1 ms.
    constexpr double kConsolePadSendMs = 14.0;
    return static_cast<int>(std::lround(std::clamp(musicLate + kConsolePadSendMs - 1.0, 0.0, 100.0)));
}

namespace
{
    // Flip -> on screen, the last ~2 s of frames; its median, refreshed every 30 frames.
    int64_t g_videoSamples[120] = {};
    uint32_t g_videoCount = 0;
    std::atomic<double> g_videoMs{-1.0};
    double g_videoMedians[40] = {}; // the last 20 s of those medians (session 35)
    uint32_t g_videoMedianCount = 0;
}

void hostDisplayNoteVideoLatency(int64_t flipToShownNs)
{
    if (flipToShownNs <= 0 || flipToShownNs > 100000000)
        return;
    g_videoSamples[g_videoCount % 120u] = flipToShownNs;
    ++g_videoCount;
    if (g_videoCount % 30u != 0u || g_videoCount < 60u)
        return;
    const uint32_t n = std::min<uint32_t>(g_videoCount, 120u);
    int64_t sorted[120];
    std::copy(g_videoSamples, g_videoSamples + n, sorted);
    std::nth_element(sorted, sorted + n / 2u, sorted + n);
    const double median = static_cast<double>(sorted[n / 2u]) * 1e-6;
    // Session 35: at the PS2's 59.94 Hz on a 60 Hz display the frames slide past the display's
    // refreshes - the picture's delay saws between ~27 and ~37 ms every ~15 s (each repeat). The
    // sync follows the mean of the last 20 s of medians then, not every swing.
    g_videoMedians[g_videoMedianCount % 40u] = median;
    ++g_videoMedianCount;
    double value = median;
    if (hostFrameRateFixed() && g_videoMedianCount >= 4u)
    {
        const uint32_t m = std::min<uint32_t>(g_videoMedianCount, 40u);
        double sum = 0.0;
        for (uint32_t i = 0; i < m; ++i)
            sum += g_videoMedians[i];
        value = sum / m;
    }
    g_videoMs.store(value, std::memory_order_relaxed);
}

void hostDisplayResetVideoLatency()
{
    g_videoCount = 0;
    g_videoMedianCount = 0;
    g_videoMs.store(-1.0, std::memory_order_relaxed);
}

namespace
{
    std::atomic<int> g_pictureDelayFrames{0}; // hostAvSyncUpdate's choice

    // One picture-delay frame, ms: the locked frame period, else the game's own.
    double pictureFrameMs()
    {
        const int64_t locked = hostDisplayPeriodNs();
        return static_cast<double>(locked > 0 ? locked : hostGuestFramePeriodNs()) * 1e-6;
    }
}

void hostAvSyncUpdate()
{
    static int s_pending = 0;            // a different delay wanted ...
    static int64_t s_pendingSinceNs = 0; // ... since then
    const int current = g_pictureDelayFrames.load(std::memory_order_relaxed);
    const double measured = g_videoMs.load(std::memory_order_relaxed);
    const double audio = ps2AudioMixer().outputPathLatencyMs();
    int want = current;
    if (!g_settings.avSync)
        want = 0;
    else if (measured >= 0.0 && audio > 0.0) // not measured (yet): keep what there is
    {
        // How much later than the picture the sound arrives (both against a console's: its CRT ~1.4 ms
        // after the flip, its DAC ~1 ms after a note is due), and how early the notes can be played.
        const double trail = (audio - 1.0) - (measured + static_cast<double>(g_settings.avOffsetMs) - 1.4);
        const double early = std::min(ps2SynthLookaheadMs(), std::clamp(audio - 1.0, 0.0, 10.0));
        const double frame = pictureFrameMs();
        // The fewest frames that leave the sound at most kTolerance behind what the early notes cover:
        // a few ms nobody sees are not worth a whole frame more of delay on the picture.
        constexpr double kTolerance = 6.0;
        const double over = trail - early - kTolerance;
        want = over > 0.0 ? static_cast<int>(std::ceil(over / frame)) : 0;
        // Keep the current delay while it still covers the sound (1.5 ms slack) and one frame fewer
        // would not clearly do (1.5 ms margin): measurement noise never moves the picture.
        const bool currentCovers = over - current * frame <= 1.5;
        const bool fewerCovers = current > 0 && over - (current - 1) * frame <= -1.5;
        if (currentCovers && !fewerCovers)
            want = current;
        want = std::clamp(want, 0, kMaxPictureDelayFrames);
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (want == current)
        s_pending = current;
    else if (want != s_pending)
    {
        s_pending = want;
        s_pendingSinceNs = now;
    }
    else if (!g_settings.avSync || now - s_pendingSinceNs >= 2000000000ll)
    {
        g_pictureDelayFrames.store(want, std::memory_order_relaxed);
        GSGpuBackendSetPictureDelay(want);
        std::fprintf(stderr, "[avsync] picture delay %d -> %d frames (%.1f ms)\n", current, want, want * pictureFrameMs());
    }
}

HostAvSync hostAvSync()
{
    HostAvSync av;
    av.audioMs = ps2AudioMixer().outputPathLatencyMs();
    const double measured = g_videoMs.load(std::memory_order_relaxed);
    if (!g_settings.avSync || measured < 0.0 || av.audioMs <= 0.0)
        return av; // the old rule: notes as early as the look-ahead allows, nothing held back
    av.known = true;
    av.pictureDelayFrames = g_pictureDelayFrames.load(std::memory_order_relaxed);
    av.pictureDelayMs = av.pictureDelayFrames * pictureFrameMs();
    av.videoMs = measured + static_cast<double>(g_settings.avOffsetMs) + av.pictureDelayMs;
    // Both as late as on a console: its CRT starts showing a frame ~1.4 ms after the flip, its DAC
    // plays a note ~1 ms after it is due.
    const double need = (av.videoMs - 1.4) - (av.audioMs - 1.0);
    av.earlyCapMs = need < 0.0 ? -need : 0.0;
    av.holdBackMs = need > 0.0 ? std::round(need * 2.0) * 0.5 : 0.0; // 0.5 ms steps: no endless gliding
    return av;
}

void hostSettingsApplyNetwork()
{
    const char *overrideDns = std::getenv("PS2X_ONLINE_DNS");
    ps2x::net::setDnsServer(overrideDns != nullptr ? std::string(overrideDns) : g_settings.onlineDns);
}

void hostSettingsSave()
{
    std::ofstream out(settingsPath(), std::ios::trunc);
    if (!out)
        return;
    const HostSettings &s = g_settings;
    out << "# PS2Recomp host settings (F1 in the game window)\n"
        << "settings_version=" << HostSettings::kVersion << "\n"
        << "# internal_scale: 0 = match window, 1..8 = N x the PS2's resolution\n"
        << "internal_scale=" << s.internalScale << "\n"
        << "# aspect: 0 = 4:3, 1 = 16:9, 2 = fill the window; widescreen_camera=1 widens the 3D view to it\n"
        << "# (2 + 1 = \"Fill screen - wider view\": any monitor shape, menus keep their shape)\n"
        << "aspect=" << static_cast<int>(s.aspect) << "\n"
        << "widescreen_camera=" << (s.widescreenCamera ? 1 : 0) << "\n"
        << "# window_mode: 0 = windowed, 1 = borderless fullscreen, 2 = exclusive fullscreen\n"
        << "window_mode=" << static_cast<int>(s.windowMode) << "\n"
        << "bilinear=" << (s.scaleFilter != 0 ? 1 : 0) << "\n"
        << "# scale_filter: 0 = sharp (nearest), 1 = bilinear, 2 = area\n"
        << "scale_filter=" << s.scaleFilter << "\n"
        << "vsync=" << (s.vsync ? 1 : 0) << "\n"
        << "window_width=" << s.windowWidth << "\n"
        << "window_height=" << s.windowHeight << "\n"
        << "# vibration: the game's rumble on the controller (1 = on)\n"
        << "vibration=" << (s.vibration ? 1 : 0) << "\n"
        << "# keyboard_controls: 0 = the keyboard is the PS2's USB keyboard only; 1 = it also works as a pad\n"
        << "keyboard_controls=" << (s.keyboardAsController ? 1 : 0) << "\n"
        << "# keyboard_player: the player the keyboard plays as with keyboard_controls=1 (1..4)\n"
        << "keyboard_player=" << (s.keyboardPlayer + 1) << "\n"
        << "# key_<button>: the keyboard's keys for a PS2 button, two raylib key codes (0 = none)\n";
    for (int b = 0; b < HostSettings::kKeyBindButtons; ++b)
        out << "key_" << kKeyBindNames[b] << "=" << s.keyBindings[b][0] << "," << s.keyBindings[b][1] << "\n";
    out << "# pad_driver: how controllers are read - 0 = automatic, 1 = XInput, 2 = DirectInput\n"
        << "pad_driver=" << s.padDriver << "\n"
        << "# pad_order: the controllers' player order as last arranged (GUIDs, ';'-separated)\n"
        << "pad_order=" << s.padOrder << "\n"
        << "# multitap: 0 = plugged in when a third player is there, 1 = always, 2 = never\n"
        << "multitap=" << s.multitap << "\n"
        << "# rumble_delay_ms: motor changes this much later (-1 = automatic: with the music as heard)\n"
        << "rumble_delay_ms=" << s.rumbleDelayMs << "\n"
        << "# select_menu: 1 = holding a controller's SELECT opens the menu (a tap still reaches the game)\n"
        << "select_menu=" << (s.selectOpensMenu ? 1 : 0) << "\n"
        << "# volume: 0..100, applied after the PS2's own mix (100 = the console's level)\n"
        << "volume=" << s.volume << "\n"
        << "# mute_unfocused: 1 = silent while the game window is in the background\n"
        << "mute_unfocused=" << (s.muteUnfocused ? 1 : 0) << "\n"
        << "# audio_exclusive: 1 = the audio device in exclusive mode (other programs silent; its latency depends\n"
        << "# on the device - shorter on many audio interfaces, longer on many laptops)\n"
        << "audio_exclusive=" << (s.audioExclusive ? 1 : 0) << "\n"
        << "# av_sync: 1 = sound and picture kept together automatically (whichever is faster waits); av_offset_ms:\n"
        << "# the display's (or the audio device's) own delay the PC cannot see - ms the picture is later than\n"
        << "# measured, negative when the sound is (-150..150)\n"
        << "av_sync=" << (s.avSync ? 1 : 0) << "\n"
        << "av_offset_ms=" << s.avOffsetMs << "\n"
        << "# online_dns: DNS server for online play (PS Rewired: 67.222.156.250; empty = the PC's own)\n"
        << "online_dns=" << s.onlineDns << "\n"
        << "# skip_intro: 1 = start at the title screen - no logos, no intro movie (turned on after the first start)\n"
        << "skip_intro=" << (s.skipIntroMovie ? 1 : 0) << "\n"
        << "# intro_seen: 1 = the first start's full intro has played (skip_intro was then turned on, once)\n"
        << "intro_seen=" << (s.introSeen ? 1 : 0) << "\n"
        << "# launcher: 1 = start at the launcher, the game waiting at its title screen behind it\n"
        << "launcher=" << (s.launcher ? 1 : 0) << "\n"
        << "# cpu_threads: 0 = automatic, 1 = fewer threads (PCs with 2-4 logical processors), 2 = more threads\n"
        << "cpu_threads=" << s.cpuThreads << "\n"
        << "# frame_rate: 0 = match the display's refresh (default), 1 = the PS2's 59.94 Hz\n"
        << "frame_rate=" << s.frameRate << "\n"
        << "# disc: the game disc - a disc image path, or drive:<letter> for a DVD drive (empty = ask)\n"
        << "disc=" << s.discSource << "\n";
}

namespace
{
    std::atomic<int64_t> g_lastVideoFrameNs{0};

    int64_t steadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}

void hostNoteFullscreenVideoFrame()
{
    g_lastVideoFrameNs.store(steadyNs(), std::memory_order_relaxed);
}

void hostEndFullscreenVideo()
{
    g_lastVideoFrameNs.store(0, std::memory_order_relaxed);
}

bool hostFullscreenVideo()
{
    const int64_t last = g_lastVideoFrameNs.load(std::memory_order_relaxed);
    return last != 0 && steadyNs() - last < 250000000;
}

float hostDisplayAspect(int windowWidth, int windowHeight)
{
    const bool video = hostFullscreenVideo();
    static bool s_lastVideo = false; // main thread
    if (video != s_lastVideo)
    {
        s_lastVideo = video;
        std::fprintf(stderr, "[display] %s\n", video ? "full-screen video: shown 4:3" : "full-screen video ended");
    }
    if (video)
        return 4.0f / 3.0f;
    switch (g_settings.aspect)
    {
    case HostSettings::Aspect::Widescreen:
        return 16.0f / 9.0f;
    case HostSettings::Aspect::Stretch:
    {
        const float window = windowHeight > 0 && windowWidth > 0
                                 ? static_cast<float>(windowWidth) / static_cast<float>(windowHeight)
                                 : 4.0f / 3.0f;
        // Session 29, "Fill screen" (with the wider view): any shape wider than 4:3 shows more at
        // the sides; a narrower window (portrait, 5:4) shows the whole 4:3 picture with bars above
        // and below - a narrower view would cut the menus off at the sides.
        if (g_settings.widescreenCamera)
            return std::max(window, 4.0f / 3.0f);
        return window;
    }
    case HostSettings::Aspect::Standard:
    default:
        return 4.0f / 3.0f;
    }
}

namespace
{
    // The PS2's NTSC field rate; a display is lockable when a whole number of its refreshes is
    // within 3% of this.
    constexpr double kGuestFrameNs = 1.0e9 / 59.94;
    // Where the guest VBlank sits on the display's refresh grid: this long after a refresh. It was
    // a fixed 1 ms (session 18): the host saw the tick, presented ~6 ms later and the frame then
    // waited ~10 ms for the NEXT refresh - 15 ms from the game's flip to scan-out, where a PS2 on
    // a CRT starts scanning the new frame ~1.4 ms after it. Session 23: the "lead" (flip -> the
    // refresh that shows it = period - offset) follows the host's own flip -> swap time, its 98th
    // percentile over the last 4 s plus a margin, so the frame is handed over just in time.
    // PS2X_PRESENT_LEAD_MS=<ms> fixes the lead; PS2X_PRESENT_LEAD_MS=0 = the old fixed 1 ms offset.
    std::atomic<int64_t> g_lockOffsetNs{1000000};
    std::atomic<bool> g_directFlip{false};
    std::atomic<int64_t> g_displayChangedNs{0}; // when direct flip / the lock last changed

    struct LeadControl
    {
        std::vector<int64_t> work; // flip -> swap, ns (ring)
        size_t next = 0;
        bool active = false;       // the adaptive lead is steering the lock (session 28)
        uint64_t gpuChecks = 0;    // frames whose GPU progress was checked before their refresh
        uint32_t okStreak = 0;     // checks in a row that found the frame done in time
        std::vector<int64_t> seen; // flip -> the GPU seen done with the frame, ns (ring, ~30 s)
        size_t seenNext = 0;
        uint32_t quietFrames = 0;  // after a widening: the queue settles before anything counts
        int64_t peakNs = 0;        // the latest GPU finish seen, forgotten slowly (0.5 ms per 10 s)
        int64_t peakAtNs = 0;      // when peakNs was last decayed
        uint32_t sinceUpdate = 0;
        int64_t leadNs = 0;        // current lead (0 = not yet chosen)
        uint32_t holdFrames = 0;   // after a near miss: no shrinking for a while
        uint64_t nearMisses = 0;
    };
    LeadControl g_lead;

    // Session 34: COMPOSED presentation - a window DWM composes (windowed, or borderless the driver
    // does not flip). DWM takes each window's newest frame shortly after each refresh, so a frame
    // handed over close to that moment is shown a refresh early or late at random: a game frame on
    // screen twice and the next one never. Read back from the desktop (Desktop Duplication, the
    // guest tick drawn into a corner - s34_tools), the old lock (VBlank 1 ms after DWM's vblank,
    // swap ~2 ms later) put the swap ~0.7 ms before DWM's cutoff on a 3-monitor test PC: 7-8 of
    // every 60 frames never shown. Now the main thread holds each finished frame until a fixed time
    // after its VBlank (the hold: the 95th percentile of VBlank -> drawn over ~4 s + 1 ms, so a
    // heavy frame does not move the swap; it keeps executing GS work meanwhile), and the VBlank sits
    // where VBlank + hold lands at the aim: half a refresh (+ a quarter, at most 2 ms) after DWM's
    // vblank when the copy is made at once (swap interval 0), 1.5 ms after the vblank when the
    // driver holds the swap for one (it needs it some time before that vblank). Also for direct
    // flips at 120 Hz and up. PS2X_COMPOSED_TIMING=old = the old arrangement.
    struct ComposedTiming
    {
        std::vector<int64_t> work; // VBlank -> drawn, ns (ring)
        size_t next = 0;
        uint32_t sinceUpdate = 0;
        int64_t holdNs = 0;        // current hold (0 = not active)
        int64_t wantHoldNs = 0;    // where it is heading
        double offsetNs = 0.0;     // the VBlank's offset after DWM's vblank, unwrapped
        bool active = false;
    };
    ComposedTiming g_composed;
    std::atomic<int64_t> g_composedHoldNs{0};
    std::atomic<bool> g_swapImmediate{false}; // hostDisplaySetSwapImmediate

    // Session 34: the frame_rate setting, mirrored for the EE thread (refreshed by the main thread in
    // hostDisplayClockUpdate; first read from the settings).
    std::atomic<int> g_frameRateSetting{-1};
    int frameRateSetting()
    {
        int value = g_frameRateSetting.load(std::memory_order_relaxed);
        if (value < 0)
        {
            value = std::clamp(hostSettings().frameRate, 0, 1);
            g_frameRateSetting.store(value, std::memory_order_relaxed);
        }
        return value;
    }

    bool composedTimingOn()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_COMPOSED_TIMING");
            return !(value != nullptr && std::strcmp(value, "old") == 0);
        }();
        return s_on;
    }

    // One present's step of the hold (main thread): its VBlank -> drawn time into the window, the
    // target (p95 + 1 ms, at most a period - 3 ms) re-read every 30 frames - wider at once, narrower
    // 0.25 ms per 0.5 s - and the hold moved toward it by at most 0.5 ms.
    void stepComposedHold(ComposedTiming &c, int64_t workNs, int64_t period)
    {
        constexpr size_t kWindow = 240; // ~4 s
        const int64_t work = std::clamp<int64_t>(workNs, 0, period);
        if (c.work.size() < kWindow)
            c.work.push_back(work);
        else
            c.work[c.next++ % kWindow] = work;
        const int64_t maxHold = period - 3000000;
        if (!c.active)
        {
            c.active = true;
            c.holdNs = 0;
            c.wantHoldNs = 3000000;
            c.offsetNs = static_cast<double>(g_lockOffsetNs.load(std::memory_order_relaxed));
            c.sinceUpdate = 0;
        }
        if (++c.sinceUpdate >= 30 && c.work.size() >= 30)
        {
            c.sinceUpdate = 0;
            std::vector<int64_t> sorted = c.work;
            std::sort(sorted.begin(), sorted.end());
            const int64_t p95 = sorted[static_cast<size_t>(static_cast<double>(sorted.size() - 1) * 0.95)];
            const int64_t target = std::clamp<int64_t>(p95 + 1000000, 1000000, maxHold);
            if (target > c.wantHoldNs)
                c.wantHoldNs = target;                                    // wider at once
            else
                c.wantHoldNs = std::max(target, c.wantHoldNs - 250000); // narrower by 0.25 ms per 0.5 s
        }
        constexpr int64_t kStep = 500000;
        c.holdNs += std::clamp<int64_t>(c.wantHoldNs - c.holdNs, -kStep, kStep);
    }

    double fixedLeadMs()
    {
        static const double s_ms = []()
        {
            const char *value = std::getenv("PS2X_PRESENT_LEAD_MS");
            return (value != nullptr && *value != 0) ? std::atof(value) : -1.0;
        }();
        return s_ms;
    }
    constexpr size_t kFitWindow = 240; // swaps in the fit (~4 s)

    std::atomic<bool> g_lockOn{false};
    std::atomic<int64_t> g_lockPhaseNs{0};
    std::atomic<int64_t> g_lockPeriodNs{0};
    // Session 24: the display's own refresh period. On a 120/240 Hz panel a guest frame is 2/4
    // refreshes (g_lockPeriodNs); each VBlank is snapped to the nearest REFRESH, so it keeps the
    // refresh slot it is on. The phase the clocks report is just "a" refresh - DWM's last one, or
    // the real clock's oldest in its window - which moves by one refresh at a time; snapped to the
    // whole guest period, that made the grid hop between the four slots of a 240 Hz panel: frames
    // of 12.5 / 20.8 / 25 ms, the game speeding up and slowing down (the user's 240 Hz laptop in
    // exclusive fullscreen).
    std::atomic<int64_t> g_lockRefreshNs{0};

    // Session 24: a clock the lock cannot trust. When the VBlanks keep being moved by more than
    // 1 ms (the clock jumps under the lock - a variable-refresh panel whose "vblanks" follow the
    // game's own frames, a clock flapping between two sources), the lock stands down for a while:
    // the game keeps its own steady 60 Hz, which is never worse than a lock that moves it.
    // PS2X_LOCK_STEADY_GUARD=0 turns this off.
    std::atomic<int64_t> g_unsteadyUntilNs{0};
    std::atomic<bool> g_unsteadyFlag{false}; // set by the EE thread, logged by the main thread
    int64_t g_guardMoves[4] = {0, 0, 0, 0};  // EE thread: the last four big moves, newest first
    int g_guardTrips = 0;                    // EE thread

    // Main thread only: swap-return times with their index on the guest-frame grid.
    struct DisplayFit
    {
        int n = 0;                 // display refreshes per guest frame
        double nominal = 0.0;      // n / refresh rate, ns
        int64_t origin = 0;        // first sample's time (keeps the fit numerically small)
        int64_t lastIndex = 0;
        int64_t lastTime = 0;
        double period = 0.0;       // current estimate
        double phase = 0.0;        // relative to origin
        std::vector<std::pair<int64_t, double>> samples; // (grid index, time - origin)
    };
    DisplayFit g_fit;
}

namespace
{
#if defined(_WIN32)
    // The display's own refresh clock from the compositor: the QPC time of the last vblank and the
    // refresh period. MSVC's steady_clock counts QPC ticks the same way (ticks / freq, in ns), so
    // the two share a timeline. Loaded at run time (no link dependency on dwmapi).
    bool dwmVblank(int64_t &vblankNs, int64_t &periodNs)
    {
        using GetTiming = HRESULT(WINAPI *)(HWND, DWM_TIMING_INFO *);
        static GetTiming s_get = []() -> GetTiming
        {
            HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
            return dwm ? reinterpret_cast<GetTiming>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) : nullptr;
        }();
        static const int64_t s_freq = []()
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return static_cast<int64_t>(f.QuadPart);
        }();
        if (s_get == nullptr || s_freq <= 0)
            return false;
        DWM_TIMING_INFO info{};
        info.cbSize = sizeof(info);
        if (FAILED(s_get(nullptr, &info)) || info.qpcRefreshPeriod == 0u || info.qpcVBlank == 0u)
            return false;
        auto toNs = [](int64_t qpc)
        {
            return (qpc / s_freq) * 1000000000ll + (qpc % s_freq) * 1000000000ll / s_freq;
        };
        vblankNs = toNs(static_cast<int64_t>(info.qpcVBlank));
        periodNs = toNs(static_cast<int64_t>(info.qpcRefreshPeriod));
        return true;
    }
#endif
}

// ---- The display's own vertical blank (session 23) --------------------------------------------
// DwmGetCompositionTimingInfo is the COMPOSITOR's clock. In exclusive fullscreen (and with
// independent flip) the frames go straight to the display, whose refreshes need not sit on that
// grid: with the guest VBlank placed 0.5 ms after DWM's "vblank", the previous frame's fence still
// signalled ~3.5 ms after our VBlank (PS2X_LATENCY_STATS). D3DKMTWaitForVerticalBlankEvent (gdi32,
// any GPU) returns at the display's own vblank interrupt; a thread timestamps those, and the
// earliest arrival in a sliding window (a late wake-up only ever adds delay) gives the phase.
namespace
{
    std::atomic<void *> g_vbWindow{nullptr};
    std::atomic<bool> g_vbRun{false};
    std::thread g_vbThread;
    std::atomic<int64_t> g_realPhaseNs{0};    // a display vblank, steady_clock ns
    std::atomic<int64_t> g_realPeriodNs{0};
    std::atomic<int64_t> g_realUpdatedNs{0};  // when the phase was last confirmed
    std::atomic<bool> g_variableRefresh{false}; // refreshes follow the frames (VRR), not a fixed grid

#if defined(_WIN32)
    struct KmtOpenFromHdc
    {
        HDC hDc;
        UINT hAdapter;
        LUID adapterLuid;
        UINT vidPnSourceId;
    };
    struct KmtWaitVblank
    {
        UINT hAdapter;
        UINT hDevice;
        UINT vidPnSourceId;
    };
    struct KmtClose
    {
        UINT hAdapter;
    };

    void vblankThread()
    {
        capture::nameThisThread("VBlankClock");
        HMODULE gdi = LoadLibraryW(L"gdi32.dll");
        using OpenFn = LONG(APIENTRY *)(KmtOpenFromHdc *);
        using WaitFn = LONG(APIENTRY *)(const KmtWaitVblank *);
        using CloseFn = LONG(APIENTRY *)(const KmtClose *);
        auto open = gdi ? reinterpret_cast<OpenFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromHdc")) : nullptr;
        auto wait = gdi ? reinterpret_cast<WaitFn>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent")) : nullptr;
        auto close = gdi ? reinterpret_cast<CloseFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
        if (open == nullptr || wait == nullptr || close == nullptr)
            return;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        HMONITOR current = nullptr;
        KmtOpenFromHdc adapter{};
        bool opened = false;
        std::vector<int64_t> recent; // the last ~2 s of vblank arrivals
        int64_t lastArrival = 0;
        double modePeriodNs = 0.0;   // the monitor mode's refresh period (240 Hz = 4.17 ms)
        int64_t fixedSinceNs = 0;    // refreshes on the mode's grid since then
        auto lastMonitorCheck = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        while (g_vbRun.load(std::memory_order_acquire))
        {
            if (std::chrono::steady_clock::now() - lastMonitorCheck > std::chrono::seconds(1))
            {
                lastMonitorCheck = std::chrono::steady_clock::now();
                HWND hwnd = static_cast<HWND>(g_vbWindow.load(std::memory_order_acquire));
                HMONITOR monitor = hwnd != nullptr ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                                                   : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
                if (monitor != current || !opened)
                {
                    if (opened)
                    {
                        KmtClose c{adapter.hAdapter};
                        close(&c);
                        opened = false;
                    }
                    MONITORINFOEXW info{};
                    info.cbSize = sizeof(info);
                    if (GetMonitorInfoW(monitor, &info))
                    {
                        DEVMODEW mode{};
                        mode.dmSize = sizeof(mode);
                        modePeriodNs = (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1u)
                                           ? 1.0e9 / static_cast<double>(mode.dmDisplayFrequency)
                                           : 0.0;
                        HDC dc = CreateDCW(nullptr, info.szDevice, nullptr, nullptr);
                        if (dc != nullptr)
                        {
                            adapter = KmtOpenFromHdc{};
                            adapter.hDc = dc;
                            opened = open(&adapter) == 0;
                            DeleteDC(dc);
                        }
                    }
                    current = monitor;
                    recent.clear();
                    lastArrival = 0;
                }
            }
            if (!opened)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
            KmtWaitVblank w{adapter.hAdapter, 0u, adapter.vidPnSourceId};
            if (wait(&w) != 0)
            {
                KmtClose c{adapter.hAdapter};
                close(&c);
                opened = false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            const int64_t t = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
            if (lastArrival != 0 && t - lastArrival > 100000000ll)
                recent.clear(); // a gap (display off, mode change): start over
            lastArrival = t;
            recent.push_back(t);
            if (recent.size() > 120u)
                recent.erase(recent.begin());
            if (recent.size() < 30u)
                continue;
            // Each arrival's refresh number from the median interval (a missed interrupt is then just a
            // gap); period = the least-squares slope; phase = the grid through the EARLIEST arrival.
            std::vector<int64_t> gaps;
            gaps.reserve(recent.size());
            for (size_t i = 1; i < recent.size(); ++i)
                gaps.push_back(recent[i] - recent[i - 1]);
            std::nth_element(gaps.begin(), gaps.begin() + gaps.size() / 2, gaps.end());
            const double guess = static_cast<double>(gaps[gaps.size() / 2]);
            if (!(guess > 2.0e6 && guess < 50.0e6))
                continue;
            // Session 24: intervals that are no whole number of the median. A fixed-refresh panel's
            // interrupts sit on its grid (a late wake-up of this HIGHEST-priority thread is tens of
            // microseconds); a panel that refreshes when frames arrive but keeps ticking at its mode's
            // rate in between restarts that tick at every frame - a 240 Hz grid re-phased 60 times a
            // second - and many intervals fall between.
            size_t offGrid = 0;
            for (const int64_t gap : gaps)
            {
                const double r = static_cast<double>(gap) / guess;
                if (std::fabs(r - std::round(r)) > 0.2)
                    ++offGrid;
            }
            const bool irregular = offGrid * 100u > gaps.size() * 15u;
            // Variable refresh (G-SYNC / FreeSync / adaptive sync): the panel refreshes when a frame
            // arrives, so refreshes come far apart than its mode allows - a 240 Hz panel refreshing
            // every ~16.7 ms. Locking the game to that clock locks it to its own presents (the user's
            // RTX laptop: the game "ramped the speed up and down" with VSync on). Held for 5 s once
            // the refreshes are back on the mode's grid.
            if ((modePeriodNs > 0.0 && guess > 1.5 * modePeriodNs) || irregular)
            {
                fixedSinceNs = 0;
                g_variableRefresh.store(true, std::memory_order_relaxed);
            }
            else
            {
                if (fixedSinceNs == 0)
                    fixedSinceNs = t;
                if (t - fixedSinceNs > 5000000000ll)
                    g_variableRefresh.store(false, std::memory_order_relaxed);
            }
            const int64_t origin = recent.front();
            const double n = static_cast<double>(recent.size());
            double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
            for (const int64_t r : recent)
            {
                const double y = static_cast<double>(r - origin);
                const double x = std::round(y / guess);
                sx += x;
                sy += y;
                sxx += x * x;
                sxy += x * y;
            }
            const double period = (n * sxy - sx * sy) / (n * sxx - sx * sx);
            if (!(period > 2.0e6 && period < 50.0e6))
                continue;
            double earliest = 1e30;
            for (const int64_t r : recent)
            {
                const double y = static_cast<double>(r - origin);
                earliest = std::min(earliest, y - period * std::round(y / period));
            }
            // PS2X_VBLANK_CLOCK_LOG=1 (diag, session 28): arrivals off the fitted grid and phase moves.
            {
                static const bool s_log = []()
                {
                    const char *value = std::getenv("PS2X_VBLANK_CLOCK_LOG");
                    return value != nullptr && *value != 0 && *value != '0';
                }();
                if (s_log)
                {
                    const double y = static_cast<double>(t - origin);
                    const double residual = y - period * std::round(y / period);
                    static int64_t s_lastPhase = 0;
                    const int64_t phase = origin + static_cast<int64_t>(earliest);
                    int64_t move = 0;
                    if (s_lastPhase != 0)
                    {
                        move = (phase - s_lastPhase) % static_cast<int64_t>(period);
                        if (move > static_cast<int64_t>(period / 2))
                            move -= static_cast<int64_t>(period);
                        if (move < -static_cast<int64_t>(period / 2))
                            move += static_cast<int64_t>(period);
                    }
                    s_lastPhase = phase;
                    if (std::fabs(residual - earliest) > 1.0e6 || std::llabs(move) > 300000)
                        std::fprintf(stderr, "[vbclock] arrival %+.2f ms off the earliest-grid, phase moved %+.2f ms, period %.4f ms\n",
                                     (residual - earliest) * 1e-6, static_cast<double>(move) * 1e-6, period * 1e-6);
                }
            }
            g_realPeriodNs.store(static_cast<int64_t>(period), std::memory_order_relaxed);
            g_realPhaseNs.store(origin + static_cast<int64_t>(earliest), std::memory_order_relaxed);
            g_realUpdatedNs.store(t, std::memory_order_release);
        }
        if (opened)
        {
            KmtClose c{adapter.hAdapter};
            close(&c);
        }
    }
#endif
}

void hostVblankClockStart(void *nativeWindow)
{
    g_vbWindow.store(nativeWindow, std::memory_order_release);
#if defined(_WIN32)
    static const bool s_on = []()
    {
        const char *value = std::getenv("PS2X_VBLANK_CLOCK");
        return !(value != nullptr && *value == '0');
    }();
    if (s_on && !g_vbRun.exchange(true, std::memory_order_acq_rel))
        g_vbThread = std::thread(vblankThread);
#endif
}

double hostVblankPhaseDiffMs()
{
#if defined(_WIN32)
    int64_t real = 0, realPeriod = 0, dwm = 0, dwmPeriod = 0;
    if (!hostRealVblank(real, realPeriod) || !dwmVblank(dwm, dwmPeriod) || realPeriod <= 0)
        return -1.0;
    int64_t d = (dwm - real) % realPeriod;
    if (d < 0)
        d += realPeriod;
    return static_cast<double>(d) * 1e-6;
#else
    return -1.0;
#endif
}

void hostVblankClockStop()
{
    if (g_vbRun.exchange(false, std::memory_order_acq_rel) && g_vbThread.joinable())
        g_vbThread.join();
}

bool hostRealVblank(int64_t &vblankNs, int64_t &periodNs)
{
    const int64_t updated = g_realUpdatedNs.load(std::memory_order_acquire);
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    if (updated == 0 || now - updated > 200000000ll)
        return false;
    vblankNs = g_realPhaseNs.load(std::memory_order_relaxed);
    periodNs = g_realPeriodNs.load(std::memory_order_relaxed);
    return periodNs > 0;
}

void hostDisplayClockReset()
{
    g_fit = DisplayFit{};
    g_lockOn.store(false, std::memory_order_relaxed);
    g_lockPeriodNs.store(0, std::memory_order_relaxed);
    g_lockRefreshNs.store(0, std::memory_order_relaxed);
}

namespace
{
    bool steadyGuardOn()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_LOCK_STEADY_GUARD");
            return !(value != nullptr && *value == '0');
        }();
        return s_on;
    }

    // PS2X_TEST_DISPLAY_SUBDIVIDE=<n> (test, session 24): pretend the display refreshes n times as
    // often as it does, and report a different one of those pretend refreshes each time - what a
    // 120/240 Hz panel's clock looks like to the lock (its "last vblank" is any of the n slots of a
    // guest frame). On a 60 Hz monitor this shows whether the lock keeps its slot: VBlanks must stay
    // 16.7 ms apart (PS2X_VBLANK_STATS). PS2X_LOCK_SNAP=period = the session 18-23 rule (snap to the
    // whole guest period), for the A/B.
    void testSubdivide(int64_t &vblankNs, int64_t &refreshNs)
    {
        static const int s_n = []()
        {
            const char *value = std::getenv("PS2X_TEST_DISPLAY_SUBDIVIDE");
            return value != nullptr ? std::max(1, std::atoi(value)) : 1;
        }();
        if (s_n <= 1 || refreshNs <= 0)
            return;
        static uint32_t s_turn = 0; // main thread
        refreshNs /= s_n;
        vblankNs += static_cast<int64_t>(s_turn++ % static_cast<uint32_t>(s_n)) * refreshNs;
    }

    bool snapToPeriod()
    {
        static const bool s_old = []()
        {
            const char *value = std::getenv("PS2X_LOCK_SNAP");
            return value != nullptr && std::strcmp(value, "period") == 0;
        }();
        return s_old;
    }

    int64_t steadyNowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}

bool hostDisplayClockUnsteady()
{
    return steadyNowNs() < g_unsteadyUntilNs.load(std::memory_order_acquire);
}

void hostDisplayClockUpdate(int64_t t, double refreshHz, bool vsyncOn, bool directFlip)
{
    // Session 34: the frame_rate setting (the menu may have changed it) - the PS2's 59.94 Hz keeps the
    // game on its own clock, so nothing below locks it to the display.
    g_frameRateSetting.store(std::clamp(hostSettings().frameRate, 0, 1), std::memory_order_relaxed);
    const bool fixedRate = hostFrameRateFixed();
    {
        static int s_lastFixed = -1;
        if (static_cast<int>(fixedRate) != s_lastFixed)
        {
            s_lastFixed = fixedRate ? 1 : 0;
            std::fprintf(stderr, "[display] game frame rate: %s\n",
                         !fixedRate ? "match the display" : "the PS2's 59.94 Hz (own clock, not locked to the display)");
        }
    }
    {
        static int s_lastDirect = -1;
        g_directFlip.store(directFlip, std::memory_order_relaxed);
        if (static_cast<int>(directFlip) != s_lastDirect)
        {
            g_displayChangedNs.store(t, std::memory_order_relaxed);
            s_lastDirect = directFlip ? 1 : 0;
            std::fprintf(stderr, "[display] frame lock follows %s\n",
                         directFlip ? "the display's own vblank (direct flip)" : "the compositor's clock (DWM)");
        }
    }
    const bool variable = g_variableRefresh.load(std::memory_order_relaxed);
    {
        static int s_lastVariable = -1;
        if (static_cast<int>(variable) != s_lastVariable)
        {
            s_lastVariable = variable ? 1 : 0;
            if (variable)
                std::fprintf(stderr, "[display] variable refresh (G-SYNC / FreeSync) - the game keeps its own steady clock\n");
            else if (s_lastVariable == 0 && t != 0)
                std::fprintf(stderr, "[display] fixed refresh\n");
        }
    }
    const bool unsteady = hostDisplayClockUnsteady();
    if (g_unsteadyFlag.exchange(false, std::memory_order_acq_rel))
        std::fprintf(stderr, "[display] the display clock keeps moving under the frame lock (variable refresh?) - "
                             "the game keeps its own steady clock for %.0f s\n",
                     static_cast<double>(g_unsteadyUntilNs.load(std::memory_order_relaxed) - steadyNowNs()) * 1e-9);
    {
        // Session 24: what the lock is doing, whenever that changes (the field reports' first question).
        static int s_lastLock = -1;
        static int64_t s_lastPeriod = 0, s_lastRefresh = 0;
        const bool locked = g_lockOn.load(std::memory_order_relaxed);
        const int64_t period = g_lockPeriodNs.load(std::memory_order_relaxed);
        const int64_t refresh = g_lockRefreshNs.load(std::memory_order_relaxed);
        const bool changed = static_cast<int>(locked) != s_lastLock ||
                             (locked && (std::llabs(period - s_lastPeriod) > 50000 || std::llabs(refresh - s_lastRefresh) > 50000));
        if (changed)
        {
            const bool wasLocked = s_lastLock == 1;
            s_lastLock = locked ? 1 : 0;
            s_lastPeriod = period;
            s_lastRefresh = refresh;
            if (locked && refresh > 0)
                std::fprintf(stderr, "[display] frame lock on: %.3f Hz display, a game frame every %lld refresh(es) (%.3f Hz), %s clock\n",
                             1.0e9 / static_cast<double>(refresh), static_cast<long long>(std::llround(static_cast<double>(period) / static_cast<double>(refresh))),
                             1.0e9 / static_cast<double>(period), directFlip ? "the display's own" : "the compositor's");
            else if (!locked && wasLocked)
                std::fprintf(stderr, "[display] frame lock off%s\n", !vsyncOn ? " (vsync off)" : fixedRate ? " (frame rate setting)"
                                                                     : variable ? " (variable refresh)" : unsteady ? " (unsteady clock)" : "");
        }
    }
    if (!vsyncOn || !(refreshHz >= 30.0) || variable || unsteady || fixedRate)
    {
        if (g_fit.n != 0 || g_lockOn.load(std::memory_order_relaxed))
        {
            hostDisplayClockReset();
            g_displayChangedNs.store(t, std::memory_order_relaxed);
        }
        return;
    }
#if defined(_WIN32)
    // Preferred: the compositor's vblank clock. Swap-return times are NOT refresh times on drivers
    // that queue frames ahead instead of blocking in SwapBuffers (NVIDIA GL does) - a lock fitted to
    // them chased its own presents and dropped out in 30 of 74 windows.
    {
        // Session 23: which clock the frames are taken on - the display's own vblank for a direct
        // flip, the compositor's otherwise (its grid sat 5 ms (borderless) to 11 ms (exclusive) off
        // the display's here). Either one falls back to the other.
        int64_t vblank = 0, refreshNs = 0;
        // PS2X_COMPOSED_CLOCK=real (test, session 29): the display's own vblank for a composed
        // window too.
        static const bool s_composedReal = []()
        {
            const char *value = std::getenv("PS2X_COMPOSED_CLOCK");
            return value != nullptr && std::strcmp(value, "real") == 0;
        }();
        bool fromReal = false;
        bool have = false;
        if (directFlip || s_composedReal)
        {
            fromReal = hostRealVblank(vblank, refreshNs);
            have = fromReal || dwmVblank(vblank, refreshNs);
        }
        else
        {
            have = dwmVblank(vblank, refreshNs);
            if (!have)
                have = fromReal = hostRealVblank(vblank, refreshNs);
        }
        {
            // Session 34: which clock the lock takes, whenever that changes (switches counted, logged
            // at most once a second) - the two can differ by a few us a frame and 0-16 ms in phase.
            static int s_lastSource = -1;
            static uint32_t s_switches = 0;
            static int64_t s_loggedAt = 0;
            static bool s_unlogged = false;
            const int source = have ? (fromReal ? 1 : 0) : -1;
            if (source != s_lastSource)
            {
                ++s_switches;
                s_lastSource = source;
                s_unlogged = true;
            }
            if (s_unlogged && t - s_loggedAt > 1000000000ll)
            {
                std::fprintf(stderr, "[display] lock clock: %s, period %.4f ms (%u change(s))\n",
                             source == 1 ? "the display's vblank" : source == 0 ? "DWM's" : "none",
                             static_cast<double>(refreshNs) * 1e-6, s_switches);
                s_loggedAt = t;
                s_switches = 0;
                s_unlogged = false;
            }
        }
        if (have)
            testSubdivide(vblank, refreshNs);
        if (have && refreshNs > 2000000 && refreshNs < 40000000)
        {
            const int n = std::max(1, static_cast<int>(std::lround(kGuestFrameNs / static_cast<double>(refreshNs))));
            const double period = static_cast<double>(n) * static_cast<double>(refreshNs);
            // Within 1% of a PS2 frame (was 3%): a wrong display estimate must never be able to change
            // the game's speed noticeably (session 23).
            const bool lockable = std::fabs(period - kGuestFrameNs) <= 0.01 * kGuestFrameNs;
            if (lockable)
            {
                g_lockPhaseNs.store(vblank, std::memory_order_relaxed);
                g_lockPeriodNs.store(static_cast<int64_t>(period), std::memory_order_relaxed);
                g_lockRefreshNs.store(refreshNs, std::memory_order_relaxed);
            }
            if (g_lockOn.exchange(lockable, std::memory_order_acq_rel) != lockable)
                g_displayChangedNs.store(t, std::memory_order_relaxed);
            return;
        }
    }
#endif
    const double refresh = 1.0e9 / refreshHz;
    const int n = std::max(1, static_cast<int>(std::lround(kGuestFrameNs / refresh)));
    const double nominal = n * refresh;
    if (std::fabs(nominal - kGuestFrameNs) > 0.01 * kGuestFrameNs)
    {
        // 75, 144, 165 Hz...: no whole number of refreshes makes a PS2 frame. Only a variable-
        // refresh display can be smooth there; leave the guest on its own clock.
        if (g_fit.n != 0)
            hostDisplayClockReset();
        return;
    }
    DisplayFit &f = g_fit;
    if (f.n != n)
    {
        hostDisplayClockReset();
        f.n = n;
        f.nominal = nominal;
        f.period = nominal;
        f.origin = t;
        f.lastTime = t;
        f.lastIndex = 0;
        f.samples.emplace_back(0, 0.0);
        return;
    }
    // Which grid slot this swap belongs to: a frame shown twice, or a swap that took two
    // refreshes, advances the index by more than one.
    const double dt = static_cast<double>(t - f.lastTime);
    const int64_t step = std::max<int64_t>(1, std::llround(dt / f.period));
    f.lastIndex += step;
    f.lastTime = t;
    f.samples.emplace_back(f.lastIndex, static_cast<double>(t - f.origin));
    if (f.samples.size() > kFitWindow)
        f.samples.erase(f.samples.begin());
    if (f.samples.size() < 60)
        return;

    // Least squares, time = phase + index * period, twice: the second pass leaves out swaps more
    // than 2 ms off the first line. A swap that came back late (the host loop missed a refresh in a
    // heavy frame, or the OS preempted it) is not a refresh; it must not bend the grid - and must
    // not unlock it, which put the game back on its own clock for seconds at a time.
    double period = f.period, phase = f.phase;
    double residual = 0.0;
    size_t used = 0;
    for (int pass = 0; pass < 2; ++pass)
    {
        double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0, count = 0.0;
        for (const auto &s : f.samples)
        {
            const double x = static_cast<double>(s.first);
            if (pass == 1 && std::fabs(s.second - (phase + period * x)) > 2.0e6)
                continue;
            sx += x;
            sy += s.second;
            sxx += x * x;
            sxy += x * s.second;
            count += 1.0;
        }
        const double denom = count * sxx - sx * sx;
        if (count < 30.0 || denom <= 0.0)
            return;
        period = (count * sxy - sx * sy) / denom;
        phase = (sy - period * sx) / count;
        used = static_cast<size_t>(count);
    }
    for (const auto &s : f.samples)
    {
        const double e = s.second - (phase + period * static_cast<double>(s.first));
        if (std::fabs(e) <= 2.0e6)
            residual += e * e;
    }
    residual = std::sqrt(residual / static_cast<double>(used));
    // Locked when most swaps sit on a refresh grid near the nominal rate; once locked, it takes a
    // clearly wrong fit to let go (hysteresis), not one noisy window.
    const bool wasLocked = g_lockOn.load(std::memory_order_relaxed);
    const double inliers = static_cast<double>(used) / static_cast<double>(f.samples.size());
    const bool fits = std::fabs(period - f.nominal) < 0.01 * f.nominal;
    const bool good = fits && (wasLocked ? (inliers > 0.5 && residual < 2.0e6)
                                         : (inliers > 0.8 && residual < 0.5e6));
    if (good)
    {
        f.period = period;
        f.phase = phase;
        g_lockPhaseNs.store(f.origin + static_cast<int64_t>(phase), std::memory_order_relaxed);
        g_lockPeriodNs.store(static_cast<int64_t>(period), std::memory_order_relaxed);
        g_lockRefreshNs.store(static_cast<int64_t>(period / static_cast<double>(f.n)), std::memory_order_relaxed);
    }
    g_lockOn.store(good, std::memory_order_release);
}

void hostDisplayNotePresent(int64_t workNs, int64_t fenceWaitNs)
{
    const int64_t flipToSwapNs = workNs; // the controller follows the host's own work
    const double fixedMs = fixedLeadMs();
    const int64_t period = g_lockPeriodNs.load(std::memory_order_relaxed);
    // With a compositor in between (borderless, windowed) what it shows, and when, cannot be seen
    // from here - a lead it misses is a repeat no counter of ours would catch. Keep the known-good
    // arrangement there unless asked (PS2X_PRESENT_LEAD_COMPOSED=1); the short lead is for the
    // direct flip of exclusive fullscreen, where the display's own vblank clock checks it.
    static const bool s_composedToo = []()
    {
        const char *value = std::getenv("PS2X_PRESENT_LEAD_COMPOSED");
        return value != nullptr && *value == '1';
    }();
    // Session 23: the short, adaptive lead was opt-in - frames placed 5-12 ms ahead of the refresh
    // still missed it now and then. Session 28 found why: it followed the CPU's flip -> swap (~0.2 ms)
    // while the GPU was still drawing, and one miss left every later frame a refresh behind (the
    // catch-up's fixed 6 ms test never fired with a short lead): 20.7 ms flip -> scan-out for whole
    // songs. Now the GPU's own progress steers it: a fence after each frame's last draw is checked
    // 1.5 ms before the refresh meant to show it (hostDisplayNoteFrameDone) - not done there widens
    // the lead at once, a second of frames all done in time tightens it - and a missed refresh widens
    // it too (hostDisplayNoteMissedRefresh). Still OPT-IN (PS2X_PRESENT_LEAD=adaptive): here the GPU
    // finishes a frame 3.5-6.5 ms after the flip whatever the internal resolution (3x as 5x - the
    // driver queues it behind the previous flip), with ~12-14 ms spikes; Komputer Kontroller at 4K
    // gained 1.4-1.7 ms flip -> scan-out (13.0-13.4 vs 14.7) for 1-3 skipped frames a song, where
    // the long lead skipped none.
    static const bool s_adaptiveOn = hostDisplayAdaptiveLead();
    const int64_t refreshRaw = g_lockRefreshNs.load(std::memory_order_relaxed);
    const int64_t refresh = refreshRaw > 0 && refreshRaw <= period ? refreshRaw : period;
    const bool composed = !g_directFlip.load(std::memory_order_relaxed);
    // A direct flip on a 120/240 Hz panel too: VBlank 1 ms after a refresh put the swap 1-2 ms before
    // the next one (4.2 ms apart at 240 Hz) - now and then a refresh late: frames of 12.5 / 20.8 ms
    // (a 240 Hz laptop, borderless: 42 in 163 s). At 60 Hz a direct flip has ~13 ms to spare.
    const bool highRefreshFlip = !composed && refresh * 4 <= period * 3;
    if (composedTimingOn() && fixedMs < 0.0 && !s_adaptiveOn && hostFrameRateFixed() && !hostDisplayLocked())
    {
        // Session 34: the game on its own fixed clock (the PS2's 59.94 Hz) - no VBlank to place, but each
        // frame still goes over a fixed time after its VBlank: on a fixed-refresh display the frames
        // then slide past its refreshes one repeat at a time, not in bursts wherever the swap's jitter
        // straddles a refresh; a recorder at the same rate sees evenly spaced frames.
        stepComposedHold(g_composed, workNs, hostGuestFramePeriodNs());
        g_composedHoldNs.store(g_composed.holdNs, std::memory_order_relaxed);
        g_lockOffsetNs.store(1000000, std::memory_order_relaxed);
        g_lead.leadNs = 0;
        g_lead.active = false;
        return;
    }
    if (composedTimingOn() && fixedMs < 0.0 && !s_adaptiveOn && (composed || highRefreshFlip) && hostDisplayLocked() &&
        period > 0)
    {
        // Session 34: composed presentation (see ComposedTiming).
        ComposedTiming &c = g_composed;
        // The hold and the VBlank move together, at most 0.5 ms a frame: the swap stays where it is
        // aimed, and the lock's guard (moves of more than 1 ms) is never tripped.
        constexpr int64_t kStep = 500000;
        stepComposedHold(c, workNs, period);
        const double refreshD = static_cast<double>(refresh);
        // The swap, after the clock's vblank. A copy made at once (a plain window, swap interval 0):
        // mid-slot from DWM's composition, which comes a few ms after the vblank it reports (~4.4 ms
        // measured on one PC). A swap the driver holds for a vblank (a flip, or a composed window with
        // interval 1): early in the slot - the driver needs it some time before the next vblank, and
        // AMD's composed borderless at 120 Hz missed it (a whole refresh blocked in the swap: 25 + 8 ms
        // frames, ~3 a second) with the swap 2 ms before the vblank.
        const bool immediate = g_swapImmediate.load(std::memory_order_relaxed) && composed;
        const double aim = immediate ? refreshD / 2.0 + std::min(2.0e6, refreshD / 4.0) : std::min(1.5e6, refreshD / 2.0);
        double want = aim - static_cast<double>(c.holdNs);
        want += std::round((c.offsetNs - want) / refreshD) * refreshD; // the same refresh slot, nearest
        c.offsetNs += std::clamp(want - c.offsetNs, -static_cast<double>(kStep), static_cast<double>(kStep));
        g_lockOffsetNs.store(static_cast<int64_t>(std::llround(c.offsetNs)), std::memory_order_relaxed);
        g_composedHoldNs.store(c.holdNs, std::memory_order_relaxed);
        g_lead.leadNs = 0;
        g_lead.active = false;
        return;
    }
    if (g_composed.active)
        g_composed = ComposedTiming{};
    g_composedHoldNs.store(0, std::memory_order_relaxed);
    const bool adaptive = (s_adaptiveOn && (g_directFlip.load(std::memory_order_relaxed) || s_composedToo)) || fixedMs > 0.0;
    if (fixedMs == 0.0 || !adaptive || !hostDisplayLocked() || period <= 0)
    {
        g_lockOffsetNs.store(1000000, std::memory_order_relaxed);
        g_lead.leadNs = 0;
        g_lead.active = false;
        return;
    }
    LeadControl &c = g_lead;
    c.active = true;
    constexpr size_t kWindow = 240;           // ~4 s of frames
    constexpr int64_t kMarginNs = 3000000;    // CPU-only steering: GPU completion + OS jitter
    const int64_t maxLead = period - 500000;  // never less than the old arrangement's slack
    const int64_t minLead = 5000000;
    if (c.leadNs == 0)
        c.leadNs = period - 1000000; // start where the fixed 1 ms offset was
    if (fixedMs > 0.0)
        c.leadNs = std::clamp<int64_t>(static_cast<int64_t>(fixedMs * 1e6), 1000000, maxLead);
    else
    {
        if (c.work.size() < kWindow)
            c.work.push_back(flipToSwapNs);
        else
            c.work[c.next++ % kWindow] = flipToSwapNs;
        if (c.holdFrames > 0)
            --c.holdFrames;
        if (c.quietFrames > 0)
            --c.quietFrames;
        (void)fenceWaitNs; // a queue wait is the symptom of a wrong phase, not work: never a reason to widen
        if (flipToSwapNs > c.leadNs - 1000000 && c.leadNs < maxLead)
        {
            // Less than 1 ms to spare: this frame may have missed its refresh. Widen at once, and
            // do not tighten again for ~10 s.
            c.leadNs = std::min(maxLead, flipToSwapNs + 2 * kMarginNs);
            c.holdFrames = 600;
            ++c.nearMisses;
            std::fprintf(stderr, "[present] frame handed over %.2f ms after the flip - lead widened to %.2f ms\n",
                         flipToSwapNs * 1e-6, c.leadNs * 1e-6);
        }
        else if (++c.sinceUpdate >= 60 && c.work.size() >= 120)
        {
            c.sinceUpdate = 0;
            std::vector<int64_t> sorted = c.work;
            std::sort(sorted.begin(), sorted.end());
            const int64_t p98 = sorted[static_cast<size_t>(static_cast<double>(sorted.size() - 1) * 0.98)];
            if (c.gpuChecks > 0u)
                c.leadNs = std::max(c.leadNs, std::min(maxLead, p98 + 1500000)); // the CPU's part, a floor
            else
            {
                const int64_t target = std::clamp<int64_t>(p98 + kMarginNs, minLead, maxLead);
                if (target > c.leadNs)
                    c.leadNs = target;                                        // widen at once
                else if (c.holdFrames == 0)
                    c.leadNs = std::max<int64_t>(target, c.leadNs - 500000); // tighten 0.5 ms a second
            }
        }
    }
    g_lockOffsetNs.store(period - c.leadNs, std::memory_order_relaxed);
}

namespace
{
    void storeLead(LeadControl &c, int64_t period)
    {
        g_lockOffsetNs.store(period - c.leadNs, std::memory_order_relaxed);
    }
}

namespace
{
    std::atomic<bool> g_windowFlips{false};
    bool g_windowFlipsDecided = false;        // main thread: a first verdict since the last reset
    int g_flipSamples = 0, g_flipAligned = 0; // main thread
}

void hostDisplayNoteSwapFenceDone(int64_t doneNs)
{
    int64_t vblank = 0, period = 0;
    if (!hostRealVblank(vblank, period) || period <= 0)
        return;
    int64_t phase = (doneNs - vblank) % period;
    if (phase < 0)
        phase += period;
    // At (or, seen by a poll, up to 2.5 ms after) a vblank of the display itself.
    const bool aligned = phase < 2500000 || phase > period - 700000;
    ++g_flipSamples;
    g_flipAligned += aligned ? 1 : 0;
    if (g_flipSamples < 120)
        return;
    const bool was = g_windowFlips.load(std::memory_order_relaxed);
    const bool flips = was ? g_flipAligned >= 60 : g_flipAligned >= 96; // 80% to switch, 50% to stay
    if (!g_windowFlipsDecided && !flips) // session 35: say so the first time too (captures)
        std::fprintf(stderr, "[display] the window's frames are composed (%d of %d at the display's vblank)\n", g_flipAligned,
                     g_flipSamples);
    g_windowFlipsDecided = true;
    if (flips != was)
    {
        g_windowFlips.store(flips, std::memory_order_relaxed);
        std::fprintf(stderr, flips ? "[display] the window's frames are flipped straight to the display (%d of %d at its vblank) - "
                                     "frame lock on the display's own clock\n"
                                   : "[display] the window's frames are composed again (%d of %d at the display's vblank)\n",
                     g_flipAligned, g_flipSamples);
    }
    g_flipSamples = g_flipAligned = 0;
}

bool hostDisplayWindowFlips()
{
    return g_windowFlips.load(std::memory_order_relaxed);
}

bool hostDisplayWindowFlipsDecided()
{
    return g_windowFlipsDecided;
}

void hostDisplayResetWindowFlips()
{
    g_windowFlips.store(false, std::memory_order_relaxed);
    g_windowFlipsDecided = false;
    g_flipSamples = g_flipAligned = 0;
}

bool hostDisplayAdaptiveLead()
{
    static const bool s_on = []()
    {
        const char *value = std::getenv("PS2X_PRESENT_LEAD");
        return value != nullptr && std::strcmp(value, "adaptive") == 0;
    }();
    return s_on;
}

void hostDisplayNoteFrameDoneSeen(int64_t sinceFlipNs)
{
    LeadControl &c = g_lead;
    // Longer than a frame is a stall (loading, a readback), not the GPU's usual finish: not kept.
    if (!c.active || c.quietFrames > 0 || sinceFlipNs < 0 || sinceFlipNs > g_lockPeriodNs.load(std::memory_order_relaxed) - 500000)
        return;
    constexpr size_t kSeenWindow = 1800; // ~30 s
    c.peakNs = std::max(c.peakNs, sinceFlipNs);
    if (c.seen.size() < kSeenWindow)
        c.seen.push_back(sinceFlipNs);
    else
        c.seen[c.seenNext++ % kSeenWindow] = sinceFlipNs;
}

void hostDisplayNoteFrameDone(bool inTime)
{
    LeadControl &c = g_lead;
    const int64_t period = g_lockPeriodNs.load(std::memory_order_relaxed);
    if (!c.active || c.leadNs <= 0 || period <= 0 || fixedLeadMs() >= 0.0)
        return;
    ++c.gpuChecks;
    const int64_t maxLead = period - 500000;
    constexpr int64_t kMinLead = 3000000;
    if (!inTime)
    {
        c.okStreak = 0;
        if (c.quietFrames == 0 && c.leadNs < maxLead)
        {
            c.leadNs = std::min(maxLead, c.leadNs + 2000000);
            c.holdFrames = 1800; // ~30 s before tightening again
            c.quietFrames = 30;
            ++c.nearMisses;
            storeLead(c, period);
            std::fprintf(stderr, "[present] the GPU was not done 1.5 ms before the refresh - lead widened to %.2f ms\n",
                         c.leadNs * 1e-6);
        }
        return;
    }
    // Once a second: the lead the frames have needed - the latest GPU finish seen (+0.5 ms: the flip
    // is taken at the refresh), remembered and forgotten only slowly (0.5 ms per 10 s: a heavy
    // moment comes back - Komputer Kontroller at 4K has ~12 ms spikes about once a minute, which a
    // 30 s memory let through as skipped frames), or the last ~30 s' 99th percentile + 1.5 ms,
    // whichever is later. Wider at once; narrower by at most 0.25-0.5 ms a second, not while held.
    // Only the GPU's own finishing times count: a CPU stall (a loading screen, a readback) or a
    // missed refresh widens for a while but is not remembered.
    if (++c.okStreak < 60 || c.seen.size() < 120)
        return;
    c.okStreak = 0;
    std::vector<int64_t> sorted = c.seen;
    std::sort(sorted.begin(), sorted.end());
    const int64_t p99 = sorted[static_cast<size_t>(static_cast<double>(sorted.size() - 1) * 0.99)];
    const int64_t now = steadyNowNs();
    const int64_t forget = c.peakAtNs != 0 ? (now - c.peakAtNs) / 20000 : 0; // 0.05 ms a second
    c.peakAtNs = now;
    c.peakNs = std::max(sorted.back(), c.peakNs - forget);
    const int64_t target = std::clamp<int64_t>(std::max(c.peakNs + 500000, p99 + 1500000), kMinLead, maxLead);
    if (target > c.leadNs)
        c.leadNs = target;
    else if (c.holdFrames == 0)
        c.leadNs = std::max(target, c.leadNs - (c.leadNs > 8000000 ? 500000 : 250000));
    storeLead(c, period);
}

void hostDisplayNoteMissedRefresh()
{
    LeadControl &c = g_lead;
    const int64_t period = g_lockPeriodNs.load(std::memory_order_relaxed);
    if (!c.active || c.leadNs <= 0 || period <= 0 || fixedLeadMs() >= 0.0)
        return;
    c.okStreak = 0;
    c.leadNs = std::min(period - 500000, c.leadNs + 3000000);
    c.holdFrames = 1800;
    c.quietFrames = 60;
    storeLead(c, period);
    std::fprintf(stderr, "[present] a frame missed its refresh - lead widened to %.2f ms\n", c.leadNs * 1e-6);
}

namespace
{
    std::mutex g_wakeMutex;
    std::condition_variable g_wakeCv;
    bool g_wakePending = false;
}

void hostLoopWake()
{
    {
        std::lock_guard<std::mutex> lock(g_wakeMutex);
        g_wakePending = true;
    }
    g_wakeCv.notify_one();
}

void hostLoopWait(int64_t maxNs)
{
    std::unique_lock<std::mutex> lock(g_wakeMutex);
    g_wakeCv.wait_for(lock, std::chrono::nanoseconds(maxNs), []() { return g_wakePending; });
    g_wakePending = false;
}

bool hostDisplayDirectFlipSettled(int64_t nowNs)
{
    return g_directFlip.load(std::memory_order_relaxed) && hostDisplayLocked() &&
           nowNs - g_displayChangedNs.load(std::memory_order_relaxed) > 5000000000ll;
}

void hostDisplayWidenLead()
{
    const int64_t period = g_lockPeriodNs.load(std::memory_order_relaxed);
    if (period <= 0)
        return;
    g_lead.leadNs = period - 500000;
    g_lead.holdFrames = 600;
    g_lockOffsetNs.store(period - g_lead.leadNs, std::memory_order_relaxed);
}

bool hostDisplayLockGrid(int64_t &vblankNs, int64_t &refreshNs)
{
    if (!hostDisplayLocked())
        return false;
    vblankNs = g_lockPhaseNs.load(std::memory_order_relaxed);
    const int64_t refresh = g_lockRefreshNs.load(std::memory_order_relaxed);
    refreshNs = refresh > 0 ? refresh : g_lockPeriodNs.load(std::memory_order_relaxed);
    return refreshNs > 0;
}

bool hostDisplayComposedGrid(int64_t &vblankNs, int64_t &refreshNs)
{
    if (hostDisplayLockGrid(vblankNs, refreshNs))
        return true;
#if defined(_WIN32)
    return dwmVblank(vblankNs, refreshNs) && refreshNs > 0;
#else
    return false;
#endif
}

int64_t hostGuestFramePeriodNs()
{
    // 1001 / 60000 s: NTSC's 59.94 Hz; else the 16,667 us the scheduler has always used (the display
    // lock places the VBlanks itself).
    return frameRateSetting() == 1 ? 16683333 : 16667000;
}

namespace
{
    int64_t g_fixedSnapPrevNs = 0; // main thread: the last frame's swap slot (hostDisplayFixedRateSwapNs)
}

int64_t hostDisplayFixedRateSwapNs(int64_t idealNs)
{
    // The display's refresh grid: a vblank and the refresh period - its own for a flip, DWM's for a
    // composed window. None (or variable refresh, where the display follows the frames): as ideal.
    int64_t vblank = 0, refresh = 0;
    const bool flip = g_directFlip.load(std::memory_order_relaxed);
    const bool wanted = hostFrameRateFixed() && composedTimingOn() && !g_variableRefresh.load(std::memory_order_relaxed);
    const bool have = wanted && (flip ? (hostRealVblank(vblank, refresh) || dwmVblank(vblank, refresh))
                                      : (dwmVblank(vblank, refresh) || hostRealVblank(vblank, refresh)));
    if (!have || refresh < 2000000 || refresh > 40000000)
    {
        g_fixedSnapPrevNs = 0;
        return idealNs;
    }
    // Slots: where in a refresh a swap goes, as the locked timing aims (mid-slot for a copy made at
    // once, early for one the driver holds for a vblank).
    const double r = static_cast<double>(refresh);
    const bool immediate = g_swapImmediate.load(std::memory_order_relaxed) && !flip;
    const double origin = static_cast<double>(vblank) + (immediate ? r / 2.0 + std::min(2.0e6, r / 4.0) : std::min(1.5e6, r / 2.0));
    const double ideal = static_cast<double>(idealNs);
    const double period = static_cast<double>(hostGuestFramePeriodNs());
    const int perFrame = std::max(1, static_cast<int>(std::lround(period / r)));
    auto firstSlotFrom = [&](double t) { return origin + std::ceil((t - origin) / r) * r; };
    double target = 0.0;
    if (g_fixedSnapPrevNs == 0)
        target = firstSlotFrom(ideal - 0.1 * r);
    else
    {
        // The slot after the last frame's; the game's clock slides past the display's, and one way
        // only - frames slower than the refreshes only ever move on a slot (a frame shown once more),
        // faster ones only back (one frame not shown) - so jitter never makes it flip back and forth.
        const double prev = static_cast<double>(g_fixedSnapPrevNs);
        target = origin + std::round((prev + perFrame * r - origin) / r) * r;
        if (std::fabs(ideal - target) > 2.5 * r)
            target = firstSlotFrom(ideal - 0.1 * r); // a stall, a new display: start over
        else if (period > perFrame * r)
        {
            while (target < ideal - 0.1 * r)
                target += r;
        }
        else
        {
            while (target > ideal + 0.9 * r && target - r >= prev - 1.0) // the last frame's slot at most
                target -= r;
        }
    }
    g_fixedSnapPrevNs = static_cast<int64_t>(target);
    return g_fixedSnapPrevNs;
}

bool hostFrameRateFixed()
{
    return frameRateSetting() != 0;
}

void hostDisplaySetSwapImmediate(bool immediate)
{
    g_swapImmediate.store(immediate, std::memory_order_relaxed);
}

int64_t hostDisplayComposedHoldNs()
{
    return hostDisplayLocked() || hostFrameRateFixed() ? g_composedHoldNs.load(std::memory_order_relaxed) : 0;
}

void hostSleepUntilNs(int64_t targetNs)
{
    auto now = []()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
#if defined(_WIN32)
    // One timer per thread (CREATE_WAITABLE_TIMER_HIGH_RESOLUTION: Windows 10 1803+; else a plain one).
    thread_local HANDLE t_timer = []()
    {
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                              TIMER_ALL_ACCESS);
        return timer != nullptr ? timer : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }();
    const int64_t ahead = targetNs - now();
    if (t_timer != nullptr && ahead > 400000)
    {
        LARGE_INTEGER due;
        due.QuadPart = -((ahead - 300000) / 100); // relative, 100 ns units
        if (SetWaitableTimerEx(t_timer, &due, 0, nullptr, nullptr, nullptr, 0))
            WaitForSingleObject(t_timer, static_cast<DWORD>(ahead / 1000000 + 2));
    }
#else
    const int64_t ahead = targetNs - now();
    if (ahead > 1500000)
        std::this_thread::sleep_for(std::chrono::nanoseconds(ahead - 1000000));
#endif
    while (now() < targetNs)
        std::this_thread::yield();
}

int64_t hostDisplayPresentLeadNs()
{
    return hostDisplayLocked() ? g_lockPeriodNs.load(std::memory_order_relaxed) - g_lockOffsetNs.load(std::memory_order_relaxed) : 0;
}

bool hostCompositorVblank(int64_t &vblankNs, int64_t &periodNs)
{
#if defined(_WIN32)
    if (hostRealVblank(vblankNs, periodNs))
        return true;
    return dwmVblank(vblankNs, periodNs);
#else
    (void)vblankNs;
    (void)periodNs;
    return false;
#endif
}

bool hostDisplayLocked()
{
    return g_lockOn.load(std::memory_order_acquire);
}

int64_t hostDisplayPeriodNs()
{
    return hostDisplayLocked() ? g_lockPeriodNs.load(std::memory_order_relaxed) : 0;
}

int64_t hostDisplayLockedDeadline(int64_t previousNs, int64_t nominalNs)
{
    if (!hostDisplayLocked())
        return previousNs + nominalNs;
    const int64_t period = g_lockPeriodNs.load(std::memory_order_relaxed);
    const int64_t offset = g_lockOffsetNs.load(std::memory_order_relaxed);
    const int64_t phase = g_lockPhaseNs.load(std::memory_order_relaxed) + offset;
    if (period <= 0)
        return previousNs + nominalNs;
    // The display refresh nearest one guest period after the previous VBlank (session 24: the
    // nearest REFRESH, not the nearest point of a grid of whole guest periods - see g_lockRefreshNs;
    // on a 60 Hz display the two are the same) - never less than half a period after it, so a phase
    // correction can stretch or shrink one frame a little, not drop one.
    int64_t step = g_lockRefreshNs.load(std::memory_order_relaxed);
    if (step <= 0 || step > period || snapToPeriod())
        step = period;
    const int64_t candidate = previousNs + period;
    const double k = std::floor(static_cast<double>(candidate - phase) / static_cast<double>(step) + 0.5);
    int64_t deadline = phase + static_cast<int64_t>(k * static_cast<double>(step));
    if (deadline < previousNs + period / 2)
        deadline += step;

    // The guard (EE thread): four moves of more than 1 ms within 2 s and the lock stands down - 10 s
    // the first time, doubling each time after (to 10 min), since a clock that did it once will again.
    if (steadyGuardOn())
    {
        int64_t (&s_moves)[4] = g_guardMoves;
        // Session 34: the composed timing's own moves of the VBlank (its offset, up to 0.5 ms a frame)
        // are not the clock moving - on top of the clock's jitter they tripped this once in 4 minutes
        // of 240 Hz exclusive fullscreen.
        static int64_t s_lastOffset = offset; // EE thread
        const int64_t move = deadline - candidate - (offset - s_lastOffset);
        s_lastOffset = offset;
        if (move > 1000000 || move < -1000000)
        {
            for (int i = 3; i > 0; --i)
                s_moves[i] = s_moves[i - 1];
            s_moves[0] = previousNs;
            if (s_moves[3] != 0 && previousNs - s_moves[3] < 2000000000ll)
            {
                for (int64_t &m : s_moves)
                    m = 0;
                const int64_t hold = std::min<int64_t>(600000000000ll, 10000000000ll << std::min(g_guardTrips, 6));
                ++g_guardTrips;
                g_unsteadyUntilNs.store(steadyNowNs() + hold, std::memory_order_release);
                g_unsteadyFlag.store(true, std::memory_order_release);
                return candidate; // this one stays on the game's own rhythm
            }
        }
    }
    return deadline;
}

void hostDisplayLockForTest(int64_t phaseNs, int64_t periodNs, int64_t refreshNs, int64_t offsetNs, bool clearGuard)
{
    g_lockPhaseNs.store(phaseNs, std::memory_order_relaxed);
    g_lockPeriodNs.store(periodNs, std::memory_order_relaxed);
    g_lockRefreshNs.store(refreshNs, std::memory_order_relaxed);
    g_lockOffsetNs.store(offsetNs, std::memory_order_relaxed);
    g_lockOn.store(periodNs > 0, std::memory_order_release);
    if (!clearGuard)
        return;
    g_unsteadyUntilNs.store(0, std::memory_order_relaxed);
    g_unsteadyFlag.store(false, std::memory_order_relaxed);
    for (int64_t &m : g_guardMoves)
        m = 0;
    g_guardTrips = 0;
}

float hostWidescreenFactor()
{
    return g_widescreenFactor.load(std::memory_order_relaxed);
}

uint8_t hostKeyboardLocks()
{
#if defined(_WIN32)
    uint8_t locks = 0u;
    if (GetKeyState(VK_NUMLOCK) & 1)
        locks |= 1u;
    if (GetKeyState(VK_CAPITAL) & 1)
        locks |= 2u;
    if (GetKeyState(VK_SCROLL) & 1)
        locks |= 4u;
    return locks;
#else
    return 0u;
#endif
}

void hostSetWidescreenFactor(float factor)
{
    g_widescreenFactor.store(factor, std::memory_order_relaxed);
}
