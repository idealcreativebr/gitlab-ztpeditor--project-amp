// The host controller through SDL2 - see runtime/ps2_host_gamepad.h (session 20).

#include "runtime/ps2_host_gamepad.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_latency.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(PS2X_HAVE_SDL2)
#define SDL_MAIN_HANDLED
#include <SDL.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
    // bit 63 connected; 0-15 buttons; 16-23 lx; 24-31 ly; 32-39 rx; 40-47 ry
    std::atomic<uint64_t> g_snapshot{0x0000808080800000ull};
    std::atomic<uint32_t> g_motors{0u}; // small | large << 8
    // Everything requested since the main thread last looked (small ORed, large the maximum): a
    // pulse the game turns on and off again between two host frames still reaches the pad.
    std::atomic<uint32_t> g_latched{0u};
    std::atomic<bool> g_active{false};
    std::mutex g_infoMutex; // g_name and g_devices: written by the PadPoll thread, read by the menu
    std::string g_name;
    std::vector<HostJoystickInfo> g_devices;

    constexpr uint16_t PAD_SELECT = 0x0001u, PAD_L3 = 0x0002u, PAD_R3 = 0x0004u, PAD_START = 0x0008u;
    constexpr uint16_t PAD_UP = 0x0010u, PAD_RIGHT = 0x0020u, PAD_DOWN = 0x0040u, PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_L2 = 0x0100u, PAD_R2 = 0x0200u, PAD_L1 = 0x0400u, PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u, PAD_CIRCLE = 0x2000u, PAD_CROSS = 0x4000u, PAD_SQUARE = 0x8000u;

#if defined(PS2X_HAVE_SDL2)
    bool g_tried = false;
    SDL_GameController *g_pad = nullptr;
    uint32_t g_sentMotors = 0u;
    std::chrono::steady_clock::time_point g_sentAt{};

    // The trigger point of an analog L2/R2: raylib's (axis > 0.1 on its -1..1 scale, 55% of the
    // travel), so the triggers feel the same as before the switch to SDL.
    constexpr int kTriggerPressed = 18022;

    uint8_t axisByte(Sint16 v)
    {
        return static_cast<uint8_t>((static_cast<int>(v) + 32768) >> 8);
    }

    // Controller mappings the player made in the Controls tab (SDL's own format), beside the
    // settings file (session 23).
    std::string mappingsPath()
    {
        const char *settings = std::getenv("PS2X_SETTINGS");
        std::filesystem::path dir = (settings != nullptr && *settings != 0)
                                        ? std::filesystem::path(std::u8string(settings, settings + std::strlen(settings))).parent_path()
                                        : std::filesystem::path();
        const std::u8string text = (dir / "controller_mappings.txt").u8string();
        return std::string(text.begin(), text.end());
    }

    // Every joystick SDL sees, and whether it has a controller mapping; a new unmapped one is logged.
    void refreshDevices()
    {
        std::vector<HostJoystickInfo> list;
        const SDL_JoystickID used = g_pad != nullptr ? SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad)) : -1;
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
        {
            HostJoystickInfo info;
            const char *name = SDL_JoystickNameForIndex(i);
            info.name = name != nullptr ? name : "(unnamed)";
            char guid[64] = {};
            SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), guid, sizeof(guid));
            info.guid = guid;
            info.mapped = SDL_IsGameController(i) == SDL_TRUE;
            info.inUse = used >= 0 && SDL_JoystickGetDeviceInstanceID(i) == used;
            list.push_back(info);
        }
        std::lock_guard<std::mutex> lock(g_infoMutex);
        for (const HostJoystickInfo &info : list)
        {
            bool known = false;
            for (const HostJoystickInfo &old : g_devices)
                known = known || (old.guid == info.guid && old.name == info.name);
            if (!known)
                std::fprintf(stderr, "[pad] device: %s (GUID %s)%s\n", info.name.c_str(), info.guid.c_str(),
                             info.mapped ? "" : " - no controller mapping: set it up in the menu (F1 > Controls)");
        }
        g_devices = std::move(list);
    }

    // ---- Controller setup: raw capture (session 23) ------------------------------------------
    void closePad();

    struct CaptureRequest
    {
        std::mutex mutex;
        bool wanted = false;
        std::string guid;
        std::string result;        // the next input, for the menu
        bool endRequested = false;
        std::string applyMapping;  // with endRequested: the mapping to apply (empty = cancel)
    };
    CaptureRequest g_capture;
    SDL_Joystick *g_capJoy = nullptr; // PadPoll thread only
    std::vector<int> g_capAxisRest;
    bool g_capWaitRelease = false;

    void applyMappingLine(const std::string &mapping)
    {
        const int added = SDL_GameControllerAddMapping(mapping.c_str());
        std::fprintf(stderr, "[pad] controller mapping %s: %s\n", added < 0 ? "REFUSED" : "applied",
                     added < 0 ? SDL_GetError() : mapping.c_str());
        if (added < 0)
            return;
        // Keep it: replace this GUID's line in controller_mappings.txt.
        const std::string guid = mapping.substr(0, mapping.find(','));
        const std::string path = mappingsPath();
        std::vector<std::string> lines;
        if (std::FILE *in = std::fopen(path.c_str(), "rb"))
        {
            char buffer[4096];
            while (std::fgets(buffer, sizeof(buffer), in))
            {
                std::string line = buffer;
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                    line.pop_back();
                if (!line.empty() && line.compare(0, guid.size(), guid) != 0)
                    lines.push_back(line);
            }
            std::fclose(in);
        }
        lines.push_back(mapping);
        if (std::FILE *out = std::fopen(path.c_str(), "wb"))
        {
            for (const std::string &line : lines)
                std::fprintf(out, "%s\n", line.c_str());
            std::fclose(out);
        }
        // Take the controller again under its new mapping.
        closePad();
    }

    void captureStep()
    {
        bool wanted = false, end = false;
        std::string guid, apply;
        {
            std::lock_guard<std::mutex> lock(g_capture.mutex);
            wanted = g_capture.wanted;
            guid = g_capture.guid;
            end = g_capture.endRequested;
            if (end)
            {
                apply = g_capture.applyMapping;
                g_capture.endRequested = false;
                g_capture.wanted = false;
                g_capture.applyMapping.clear();
                g_capture.result.clear();
            }
        }
        if (end || !wanted)
        {
            if (g_capJoy != nullptr)
            {
                SDL_JoystickClose(g_capJoy);
                g_capJoy = nullptr;
            }
            if (end && !apply.empty())
                applyMappingLine(apply);
            return;
        }
        if (g_capJoy == nullptr)
        {
            for (int i = 0; i < SDL_NumJoysticks() && g_capJoy == nullptr; ++i)
            {
                char text[64] = {};
                SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), text, sizeof(text));
                if (guid == text)
                    g_capJoy = SDL_JoystickOpen(i);
            }
            if (g_capJoy == nullptr)
                return;
            g_capAxisRest.clear();
            for (int a = 0; a < SDL_JoystickNumAxes(g_capJoy); ++a)
                g_capAxisRest.push_back(SDL_JoystickGetAxis(g_capJoy, a));
            g_capWaitRelease = true; // whatever is held right now is not an answer
            return;
        }
        const int buttons = SDL_JoystickNumButtons(g_capJoy), hats = SDL_JoystickNumHats(g_capJoy);
        const int axes = std::min<int>(SDL_JoystickNumAxes(g_capJoy), static_cast<int>(g_capAxisRest.size()));
        bool anyActive = false;
        std::string found;
        for (int b = 0; b < buttons; ++b)
        {
            if (SDL_JoystickGetButton(g_capJoy, b))
            {
                anyActive = true;
                if (found.empty())
                    found = "b" + std::to_string(b);
            }
        }
        for (int h = 0; h < hats; ++h)
        {
            const Uint8 v = SDL_JoystickGetHat(g_capJoy, h);
            if (v != SDL_HAT_CENTERED)
            {
                anyActive = true;
                if (found.empty() && (v == SDL_HAT_UP || v == SDL_HAT_RIGHT || v == SDL_HAT_DOWN || v == SDL_HAT_LEFT))
                    found = "h" + std::to_string(h) + "." + std::to_string(v);
            }
        }
        for (int a = 0; a < axes; ++a)
        {
            const int rest = g_capAxisRest[static_cast<size_t>(a)];
            const int value = SDL_JoystickGetAxis(g_capJoy, a);
            if (std::abs(value - rest) > 16000)
            {
                anyActive = true;
                if (found.empty())
                {
                    // A trigger resting at one end is a whole axis ("a2", or "a2~" resting high);
                    // a stick is half of one.
                    if (std::abs(rest) > 30000)
                        found = "a" + std::to_string(a) + (rest > 0 ? "~" : "");
                    else
                        found = std::string(value > rest ? "+a" : "-a") + std::to_string(a);
                }
            }
        }
        if (g_capWaitRelease)
        {
            if (!anyActive)
                g_capWaitRelease = false;
            return;
        }
        if (!found.empty())
        {
            std::lock_guard<std::mutex> lock(g_capture.mutex);
            g_capture.result = found;
            g_capWaitRelease = true;
        }
    }

    void init()
    {
        g_tried = true;
        SDL_SetMainReady();
        // Positional face buttons on every pad (bottom = Cross), as a PS2 pad has them; SDL would
        // otherwise swap A/B on Nintendo controllers to match their labels.
        SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
        // No SDL window exists; read the pad whatever has focus, as raylib did.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        // Rumble on a DualSense / DualShock 4 over Bluetooth needs their full reports; SDL reads
        // those itself (and they are why raylib must not read the same pad).
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
        // Leave the DualSense's player-number lights dark - a PS2 pad has none.
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "0");
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
        {
            std::fprintf(stderr, "[pad] SDL game controllers unavailable (%s) - using raylib's gamepad\n", SDL_GetError());
            return;
        }
        // Polled every frame: nothing should pile up in SDL's event queue.
        SDL_GameControllerEventState(SDL_IGNORE);
        SDL_JoystickEventState(SDL_IGNORE);
        {
            const std::string path = mappingsPath();
            const int added = SDL_GameControllerAddMappingsFromFile(path.c_str());
            if (added > 0)
                std::fprintf(stderr, "[pad] %d controller mapping(s) from %s\n", added, path.c_str());
        }
        g_active.store(true, std::memory_order_release);
        std::fprintf(stderr, "[pad] SDL %d.%d.%d game controllers\n", SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_PATCHLEVEL);
    }

    void closePad()
    {
        if (g_pad == nullptr)
            return;
        SDL_GameControllerRumble(g_pad, 0, 0, 0);
        SDL_GameControllerClose(g_pad);
        g_pad = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_infoMutex);
            g_name.clear();
        }
        g_sentMotors = 0u;
    }

    void openFirstPad()
    {
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
        {
            if (!SDL_IsGameController(i))
                continue;
            g_pad = SDL_GameControllerOpen(i);
            if (g_pad == nullptr)
                continue;
            const char *name = SDL_GameControllerName(g_pad);
            {
                std::lock_guard<std::mutex> lock(g_infoMutex);
                g_name = name ? name : "controller";
            }
            std::fprintf(stderr, "[pad] controller connected: %s%s\n", name ? name : "controller",
                         SDL_GameControllerHasRumble(g_pad) ? " (rumble)" : " (no rumble)");
            g_sentMotors = 0u;
            return;
        }
    }

    void applyMotors()
    {
        const uint32_t current = g_motors.load(std::memory_order_relaxed);
        const uint32_t latched = g_latched.exchange(0u, std::memory_order_relaxed);
        const uint32_t merged = ((current | latched) & 0xFFu) |
                                (std::max(current & 0xFF00u, latched & 0xFF00u));
        const uint32_t want = hostSettings().vibration ? merged : 0u;
        const auto now = std::chrono::steady_clock::now();
        // SDL rumble runs for a set time: re-send while the motors run, so a game that stops
        // updating them (or a paused process) never leaves the pad buzzing for long.
        if (want == g_sentMotors && (want == 0u || now - g_sentAt < std::chrono::milliseconds(400)))
            return;
        const uint8_t small = static_cast<uint8_t>(want & 0xFFu);
        const uint8_t large = static_cast<uint8_t>((want >> 8) & 0xFFu);
        // The DualShock 2's large motor is the heavy, low-frequency one (a speed 0-255); its small
        // motor is a light buzz that is only ever on or off.
        const Uint16 low = static_cast<Uint16>(large * 257u);
        const Uint16 high = small != 0u ? 0xFFFFu : 0u;
        SDL_GameControllerRumble(g_pad, low, high, want != 0u ? 1000u : 0u);
        g_sentMotors = want;
        g_sentAt = now;
    }
#endif
}

#if defined(PS2X_HAVE_SDL2)
namespace
{
    void pollOnce();

    // ---- The controller on its own thread, every millisecond (session 23) ----------------------
    // The main thread used to sample the pad once per host frame, ~3 ms after the guest VBlank; the
    // game reads it ~2.5 ms after the NEXT VBlank, so every press reached it ~15 ms late on average
    // (PS2X_LATENCY_STATS: sample age at read 15.4 ms). A PS2 samples the DualShock 2 at each VBlank
    // (padman over SIO2), just before the game reads it. Here SDL is owned by one thread that
    // samples at 1 kHz, so a read gets a sample at most ~1 ms old; ps2HostGamepadSnapshotForGame
    // keeps it to one sample per frame, as the console does. PS2X_PAD_THREAD=0 = the old way.
    std::thread g_thread;
    std::atomic<bool> g_threadRun{false};
    bool g_threadStarted = false; // main thread only

    bool padThreadWanted()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_PAD_THREAD");
            return !(value != nullptr && *value == '0');
        }();
        return s_on;
    }

    void threadMain()
    {
#if defined(_WIN32)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        using SetDescription = HRESULT(WINAPI *)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")))
            set(GetCurrentThread(), L"PadPoll");
        // A high-resolution waitable timer sleeps 1 ms, where Sleep(1) may take a whole 15.6 ms tick.
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
#endif
        init();
        while (g_threadRun.load(std::memory_order_acquire) && g_active.load(std::memory_order_relaxed))
        {
            pollOnce();
#if defined(_WIN32)
            if (timer != nullptr)
            {
                LARGE_INTEGER due;
                due.QuadPart = -10000; // 1 ms, relative, in 100 ns units
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
                {
                    WaitForSingleObject(timer, 5);
                    continue;
                }
            }
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (g_active.load(std::memory_order_relaxed))
        {
            closePad();
            SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
            g_active.store(false, std::memory_order_release);
        }
#if defined(_WIN32)
        if (timer != nullptr)
            CloseHandle(timer);
#endif
    }
}
#endif

void ps2HostGamepadFrame()
{
#if defined(PS2X_HAVE_SDL2)
    if (padThreadWanted())
    {
        if (!g_threadStarted)
        {
            g_threadStarted = true;
            g_threadRun.store(true, std::memory_order_release);
            g_thread = std::thread(threadMain);
        }
        return;
    }
    if (!g_tried)
        init();
    if (!g_active.load(std::memory_order_relaxed))
        return;
    pollOnce();
#endif
}

#if defined(PS2X_HAVE_SDL2)
namespace
{
void pollOnce()
{
    SDL_GameControllerUpdate();
    latency::padPoll();
    captureStep();
    if (g_pad != nullptr && !SDL_GameControllerGetAttached(g_pad))
    {
        std::fprintf(stderr, "[pad] controller disconnected: %s\n", g_name.c_str());
        closePad();
    }
    if (g_pad == nullptr)
        openFirstPad();
    {
        static int s_lastCount = -1;
        static auto s_lastRefresh = std::chrono::steady_clock::now();
        const int count = SDL_NumJoysticks();
        const auto now = std::chrono::steady_clock::now();
        if (count != s_lastCount || now - s_lastRefresh > std::chrono::seconds(2))
        {
            s_lastCount = count;
            s_lastRefresh = now;
            refreshDevices();
        }
    }

    uint64_t snap = 0x0000808080800000ull;
    if (g_pad != nullptr)
    {
        struct Map
        {
            SDL_GameControllerButton button;
            uint16_t bit;
        };
        static constexpr Map kMap[] = {
            {SDL_CONTROLLER_BUTTON_A, PAD_CROSS},           {SDL_CONTROLLER_BUTTON_B, PAD_CIRCLE},
            {SDL_CONTROLLER_BUTTON_X, PAD_SQUARE},          {SDL_CONTROLLER_BUTTON_Y, PAD_TRIANGLE},
            {SDL_CONTROLLER_BUTTON_BACK, PAD_SELECT},       {SDL_CONTROLLER_BUTTON_START, PAD_START},
            {SDL_CONTROLLER_BUTTON_LEFTSTICK, PAD_L3},      {SDL_CONTROLLER_BUTTON_RIGHTSTICK, PAD_R3},
            {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, PAD_L1},   {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PAD_R1},
            {SDL_CONTROLLER_BUTTON_DPAD_UP, PAD_UP},        {SDL_CONTROLLER_BUTTON_DPAD_DOWN, PAD_DOWN},
            {SDL_CONTROLLER_BUTTON_DPAD_LEFT, PAD_LEFT},    {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, PAD_RIGHT},
        };
        uint16_t buttons = 0u;
        for (const Map &m : kMap)
            if (SDL_GameControllerGetButton(g_pad, m.button))
                buttons |= m.bit;
        if (SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > kTriggerPressed)
            buttons |= PAD_L2;
        if (SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > kTriggerPressed)
            buttons |= PAD_R2;
        snap = (1ull << 63) | buttons |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX))) << 16) |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY))) << 24) |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTX))) << 32) |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_RIGHTY))) << 40) |
               (SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_GUIDE) ? (1ull << 48) : 0ull);
        applyMotors();
    }
    g_snapshot.store(snap, std::memory_order_release);
}
}
#endif

void ps2HostGamepadShutdown()
{
#if defined(PS2X_HAVE_SDL2)
    if (g_threadStarted)
    {
        g_threadRun.store(false, std::memory_order_release);
        if (g_thread.joinable())
            g_thread.join();
        return;
    }
    if (!g_active.load(std::memory_order_relaxed))
        return;
    closePad();
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    g_active.store(false, std::memory_order_release);
#endif
}

bool ps2HostGamepadActive()
{
    return g_active.load(std::memory_order_acquire);
}

HostPadSnapshot ps2HostGamepadSnapshotForGame()
{
    // One sample per guest frame, like the console's VBlank poll: reads within 4 ms of the first
    // (the game reads twice, ~0.1 ms apart, ~2.5 ms after its VBlank) see the same state.
    static std::atomic<uint64_t> s_latched{0x0000808080800000ull};
    static std::atomic<int64_t> s_latchedNs{0};
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    uint64_t v = s_latched.load(std::memory_order_acquire);
    if (now - s_latchedNs.load(std::memory_order_relaxed) > 4000000ll)
    {
        v = g_snapshot.load(std::memory_order_acquire);
        s_latched.store(v, std::memory_order_release);
        s_latchedNs.store(now, std::memory_order_relaxed);
    }
    HostPadSnapshot s;
    s.connected = (v >> 63) != 0u;
    s.buttons = static_cast<uint16_t>(v & 0xFFFFu);
    s.lx = static_cast<uint8_t>(v >> 16);
    s.ly = static_cast<uint8_t>(v >> 24);
    s.rx = static_cast<uint8_t>(v >> 32);
    s.ry = static_cast<uint8_t>(v >> 40);
    s.guide = ((v >> 48) & 1u) != 0u;
    return s;
}

HostPadSnapshot ps2HostGamepadSnapshot()
{
    const uint64_t v = g_snapshot.load(std::memory_order_acquire);
    HostPadSnapshot s;
    s.connected = (v >> 63) != 0u;
    s.buttons = static_cast<uint16_t>(v & 0xFFFFu);
    s.lx = static_cast<uint8_t>(v >> 16);
    s.ly = static_cast<uint8_t>(v >> 24);
    s.rx = static_cast<uint8_t>(v >> 32);
    s.ry = static_cast<uint8_t>(v >> 40);
    s.guide = ((v >> 48) & 1u) != 0u;
    return s;
}

void ps2HostGamepadSetMotors(uint8_t small, uint8_t large)
{
    const uint32_t value = static_cast<uint32_t>(small != 0u ? 1u : 0u) | (static_cast<uint32_t>(large) << 8);
    g_motors.store(value, std::memory_order_relaxed);
    uint32_t seen = g_latched.load(std::memory_order_relaxed);
    for (;;)
    {
        const uint32_t next = ((seen | value) & 0xFFu) | std::max(seen & 0xFF00u, value & 0xFF00u);
        if (next == seen || g_latched.compare_exchange_weak(seen, next, std::memory_order_relaxed))
            break;
    }
}

std::string ps2HostGamepadName()
{
    std::lock_guard<std::mutex> lock(g_infoMutex);
    return g_name;
}

void ps2HostGamepadCaptureBegin(const std::string &guid)
{
#if defined(PS2X_HAVE_SDL2)
    std::lock_guard<std::mutex> lock(g_capture.mutex);
    g_capture.wanted = true;
    g_capture.guid = guid;
    g_capture.result.clear();
    g_capture.endRequested = false;
#else
    (void)guid;
#endif
}

std::string ps2HostGamepadCaptureNext()
{
#if defined(PS2X_HAVE_SDL2)
    std::lock_guard<std::mutex> lock(g_capture.mutex);
    std::string next;
    next.swap(g_capture.result);
    return next;
#else
    return std::string();
#endif
}

void ps2HostGamepadCaptureEnd(const std::string &mapping)
{
#if defined(PS2X_HAVE_SDL2)
    std::lock_guard<std::mutex> lock(g_capture.mutex);
    g_capture.endRequested = true;
    g_capture.applyMapping = mapping;
#else
    (void)mapping;
#endif
}

std::vector<HostJoystickInfo> ps2HostGamepadDevices()
{
    std::lock_guard<std::mutex> lock(g_infoMutex);
    return g_devices;
}
