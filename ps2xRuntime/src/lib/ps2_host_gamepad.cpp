// The host controllers through SDL2 - see runtime/ps2_host_gamepad.h (session 20; players and
// drivers session 28).

#include "runtime/ps2_host_gamepad.h"
#include "runtime/ps2_host_menu.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_latency.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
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
    // bit 63 connected; 0-15 buttons; 16-23 lx; 24-31 ly; 32-39 rx; 40-47 ry; 48 guide
    constexpr uint64_t kIdle = 0x0000808080800000ull;
    std::atomic<uint64_t> g_snapshot[kHostPadPlayers] = {kIdle, kIdle, kIdle, kIdle};
    std::atomic<uint64_t> g_anySnapshot{kIdle};
    std::atomic<bool> g_active{false};
    std::mutex g_infoMutex; // g_names and g_devices: written by the PadPoll thread, read by the menu
    std::string g_names[kHostPadPlayers];
    std::vector<HostJoystickInfo> g_devices;

    // ---- Motors (any thread -> the PadPoll thread) ----------------------------------------------
    // Every change the game makes, timestamped; the PadPoll thread applies each one `delay` later
    // (session 28: the controller buzzes with the music as it is heard). Everything that came due
    // since the last look is merged (small ORed, large the maximum): a pulse the game turns on and
    // off again between two polls still reaches the pad.
    struct MotorEvent
    {
        int64_t dueNs;
        uint32_t value; // small (0/1) | large << 8
    };
    std::mutex g_motorMutex;
    std::deque<MotorEvent> g_motorQueue[kHostPadPlayers];
    std::atomic<int> g_rumbleDelayMs{0};

    int64_t steadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // ---- Requests from the menu (any thread -> the PadPoll thread) -----------------------------
    std::mutex g_requestMutex;
    std::vector<std::pair<int, int>> g_assignRequests; // instance id, player (-1 = take the seat away)
    std::atomic<bool> g_assignPending{false};          // a request is waiting (the 1 kHz poll skips otherwise)
    std::string g_padOrder[kHostPadPlayers];           // GUID per player, as last arranged by hand
    std::atomic<int> g_driver{static_cast<int>(HostPadDriver::Automatic)};

    constexpr uint16_t PAD_SELECT = 0x0001u, PAD_L3 = 0x0002u, PAD_R3 = 0x0004u, PAD_START = 0x0008u;
    constexpr uint16_t PAD_UP = 0x0010u, PAD_RIGHT = 0x0020u, PAD_DOWN = 0x0040u, PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_L2 = 0x0100u, PAD_R2 = 0x0200u, PAD_L1 = 0x0400u, PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u, PAD_CIRCLE = 0x2000u, PAD_CROSS = 0x4000u, PAD_SQUARE = 0x8000u;

    HostPadSnapshot unpack(uint64_t v)
    {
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

#if defined(PS2X_HAVE_SDL2)
    bool g_tried = false;

    // The layout SDL falls back to for a joystick it has no mapping for (SDL's "default" mapping):
    // the common generic USB pad / PS2-adapter order - Triangle Circle Cross Square, L2 R2 L1 R1,
    // Select Start L3 R3, the hat as the d-pad. Name "*" keeps the device's own name. Such a pad
    // works at once; the Controls tab's Set up fixes one that is laid out differently.
    constexpr const char *kGenericLayout =
        "a:b2,b:b1,x:b3,y:b0,lefttrigger:b4,righttrigger:b5,leftshoulder:b6,rightshoulder:b7,back:b8,start:b9,"
        "leftstick:b10,rightstick:b11,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,leftx:a0,lefty:a1,rightx:a2,"
        "righty:a3,";

    // One open controller (PadPoll thread only).
    struct Pad
    {
        SDL_GameController *ctrl = nullptr;
        SDL_JoystickID id = -1;
        std::string guid, name;
        bool generic = false;
        bool rumble = false;
        int player = -1;
        bool benched = false; // taken out of its seat by hand: stays out until reconnected
        uint32_t current = 0u;
        uint32_t sentMotors = 0u;
        std::chrono::steady_clock::time_point sentAt{};
        uint64_t order = 0; // connection order
        // Session 35: SELECT held for the menu (selectFilter).
        bool selectDown = false;
        bool selectTaken = false; // this press opened the menu, or began while a menu had the input
        int64_t selectDownNs = 0;
        int64_t selectTapUntilNs = 0;
    };
    std::vector<Pad> g_pads;
    uint64_t g_nextOrder = 1;
    int g_appliedDriver = -1;
    bool g_seatsChangedByHand = false;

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

    std::string guidAt(int index)
    {
        char guid[64] = {};
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(index), guid, sizeof(guid));
        return guid;
    }

    // Only SDL's fallback layout fits this device (nothing in its database or our mappings file).
    bool isGenericAt(int index)
    {
        char *mapping = SDL_GameControllerMappingForDeviceIndex(index);
        if (mapping == nullptr)
            return true;
        const bool generic = std::strstr(mapping, kGenericLayout) != nullptr;
        SDL_free(mapping);
        return generic;
    }

    Pad *padById(SDL_JoystickID id)
    {
        for (Pad &p : g_pads)
            if (p.id == id)
                return &p;
        return nullptr;
    }

    Pad *padInSeat(int player)
    {
        for (Pad &p : g_pads)
            if (p.player == player)
                return &p;
        return nullptr;
    }

    // Every joystick SDL sees, and whose it is; a new one is logged.
    void refreshDevices()
    {
        std::vector<HostJoystickInfo> list;
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
        {
            HostJoystickInfo info;
            const char *name = SDL_JoystickNameForIndex(i);
            info.name = name != nullptr ? name : "(unnamed)";
            info.guid = guidAt(i);
            info.instanceId = SDL_JoystickGetDeviceInstanceID(i);
            info.mapped = SDL_IsGameController(i) == SDL_TRUE;
            info.generic = isGenericAt(i);
            if (const Pad *p = padById(info.instanceId))
            {
                info.player = p->player;
                info.inUse = p->player >= 0;
                info.rumble = p->rumble;
                if (!p->name.empty())
                    info.name = p->name;
            }
            list.push_back(info);
        }
        std::lock_guard<std::mutex> lock(g_infoMutex);
        for (const HostJoystickInfo &info : list)
        {
            bool known = false;
            for (const HostJoystickInfo &old : g_devices)
                known = known || old.instanceId == info.instanceId;
            if (!known)
                std::fprintf(stderr, "[pad] device: %s (GUID %s)%s\n", info.name.c_str(), info.guid.c_str(),
                             info.generic ? " - generic layout: it joins when a button is pressed; F1 > Controls sets it up" : "");
        }
        g_devices = std::move(list);
        for (int player = 0; player < kHostPadPlayers; ++player)
        {
            const Pad *p = padInSeat(player);
            g_names[player] = p != nullptr ? p->name : std::string();
        }
    }

    // ---- Controller setup: raw capture (session 23) ------------------------------------------
    void closePad(Pad &pad);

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
        // Take the controller(s) again under the new mapping; they get their seats back.
        for (Pad &p : g_pads)
            if (p.guid == guid)
                closePad(p);
        g_pads.erase(std::remove_if(g_pads.begin(), g_pads.end(), [](const Pad &p) { return p.ctrl == nullptr; }),
                     g_pads.end());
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
                if (guid == guidAt(i))
                    g_capJoy = SDL_JoystickOpen(i);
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

    // SDL's Windows joystick drivers, as the Controls tab's "Controller driver" picks them. Hints are
    // read when the joystick subsystem starts, so a change restarts it (sdlStart/sdlStop).
    void applyDriverHints(HostPadDriver driver)
    {
        const bool automatic = driver == HostPadDriver::Automatic;
        const bool dinputOnly = driver == HostPadDriver::DirectInput;
        SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, automatic ? "1" : "0");
        SDL_SetHint(SDL_HINT_JOYSTICK_WGI, automatic ? "1" : "0");
        SDL_SetHint(SDL_HINT_XINPUT_ENABLED, dinputOnly ? "0" : "1");
        SDL_SetHint(SDL_HINT_DIRECTINPUT_ENABLED, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, dinputOnly ? "0" : "1");
        // XInput mode: Xbox pads through XInput itself, not HIDAPI's Xbox driver.
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, automatic ? "1" : "0");
    }

    const char *driverName(HostPadDriver driver)
    {
        switch (driver)
        {
        case HostPadDriver::XInput: return "XInput";
        case HostPadDriver::DirectInput: return "DirectInput";
        default: return "automatic";
        }
    }

    bool sdlStart()
    {
        const HostPadDriver driver = static_cast<HostPadDriver>(g_driver.load(std::memory_order_relaxed));
        applyDriverHints(driver);
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0)
        {
            std::fprintf(stderr, "[pad] SDL game controllers unavailable (%s) - using raylib's gamepad\n", SDL_GetError());
            return false;
        }
        g_appliedDriver = static_cast<int>(driver);
        // Polled every frame: nothing should pile up in SDL's event queue.
        SDL_GameControllerEventState(SDL_IGNORE);
        SDL_JoystickEventState(SDL_IGNORE);
        {
            const std::string body = std::string("default,*,") + kGenericLayout;
            SDL_GameControllerAddMapping(body.c_str());
            const std::string path = mappingsPath();
            const int added = SDL_GameControllerAddMappingsFromFile(path.c_str());
            if (added > 0)
                std::fprintf(stderr, "[pad] %d controller mapping(s) from %s\n", added, path.c_str());
        }
        std::fprintf(stderr, "[pad] SDL %d.%d.%d game controllers, %s drivers\n", SDL_MAJOR_VERSION, SDL_MINOR_VERSION,
                     SDL_PATCHLEVEL, driverName(driver));
        return true;
    }

    void closeAllPads();

    void sdlStop()
    {
        closeAllPads();
        if (g_capJoy != nullptr)
        {
            SDL_JoystickClose(g_capJoy);
            g_capJoy = nullptr;
        }
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    }

    void init()
    {
        g_tried = true;
        SDL_SetMainReady();
        // Positional face buttons on every pad (bottom = Cross), as a PS2 pad has them; SDL would
        // otherwise swap A/B on Nintendo controllers to match their labels.
        SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
        // No SDL window exists; read the pads whatever has focus, as raylib did.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        // Rumble on a DualSense / DualShock 4 over Bluetooth needs their full reports; SDL reads
        // those itself (and they are why raylib must not read the same pad).
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
        // The DualSense's player-number lights stay dark with one player - a PS2 pad has none; with
        // more they show whose pad is whose (seatPads).
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "0");
        if (!sdlStart())
            return;
        g_active.store(true, std::memory_order_release);
    }

    void stopMotors(Pad &pad)
    {
        if (pad.ctrl != nullptr && pad.sentMotors != 0u)
            SDL_GameControllerRumble(pad.ctrl, 0, 0, 0);
        pad.sentMotors = 0u;
        pad.current = 0u;
    }

    void closePad(Pad &pad)
    {
        if (pad.ctrl == nullptr)
            return;
        stopMotors(pad);
        SDL_GameControllerClose(pad.ctrl);
        pad.ctrl = nullptr;
        if (pad.player >= 0)
        {
            std::lock_guard<std::mutex> lock(g_motorMutex);
            g_motorQueue[pad.player].clear();
        }
        pad.player = -1;
    }

    void closeAllPads()
    {
        for (Pad &p : g_pads)
            closePad(p);
        g_pads.clear();
    }

    // Open every controller SDL lists that is not open yet; drop the ones that went away.
    void syncPads()
    {
        bool changed = false;
        for (Pad &p : g_pads)
        {
            if (p.ctrl != nullptr && !SDL_GameControllerGetAttached(p.ctrl))
            {
                std::fprintf(stderr, "[pad] controller disconnected: %s%s\n", p.name.c_str(),
                             p.player >= 0 ? (" (player " + std::to_string(p.player + 1) + ")").c_str() : "");
                closePad(p);
                changed = true;
            }
        }
        g_pads.erase(std::remove_if(g_pads.begin(), g_pads.end(), [](const Pad &p) { return p.ctrl == nullptr; }),
                     g_pads.end());
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
        {
            if (!SDL_IsGameController(i) || padById(SDL_JoystickGetDeviceInstanceID(i)) != nullptr)
                continue;
            Pad pad;
            pad.ctrl = SDL_GameControllerOpen(i);
            if (pad.ctrl == nullptr)
                continue;
            pad.id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad.ctrl));
            pad.guid = guidAt(i);
            pad.generic = isGenericAt(i);
            const char *name = SDL_GameControllerName(pad.ctrl);
            pad.name = name != nullptr ? name : "controller";
            pad.rumble = SDL_GameControllerHasRumble(pad.ctrl) == SDL_TRUE;
            pad.order = g_nextOrder++;
            std::fprintf(stderr, "[pad] controller connected: %s%s%s\n", pad.name.c_str(),
                         pad.rumble ? " (rumble)" : " (no rumble)", pad.generic ? " - generic layout" : "");
            g_pads.push_back(std::move(pad));
            changed = true;
        }
        if (changed)
            refreshDevices();
    }

    bool anyButtonDown(SDL_GameController *ctrl)
    {
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; ++b)
            if (SDL_GameControllerGetButton(ctrl, static_cast<SDL_GameControllerButton>(b)))
                return true;
        return SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > kTriggerPressed ||
               SDL_GameControllerGetAxis(ctrl, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > kTriggerPressed;
    }

    void logSeat(const Pad &p, const char *how)
    {
        std::fprintf(stderr, "[pad] player %d: %s (%s)\n", p.player + 1, p.name.c_str(), how);
    }

    // Seats: requests from the menu first, then every unseated controller (generic ones only once a
    // button is pressed on them) to the first free player - or to the player it had when the seats
    // were last arranged by hand, if every seat before that one is taken (a controller never leaves
    // player 1 empty).
    void seatPads()
    {
        // Nothing to do on almost every poll: no request from the menu, nobody waiting for a seat.
        bool waitingAny = false;
        for (const Pad &p : g_pads)
            waitingAny = waitingAny || (p.player < 0 && !p.benched);
        if (!waitingAny && !g_assignPending.load(std::memory_order_acquire))
            return;
        std::vector<std::pair<int, int>> requests;
        std::string order[kHostPadPlayers];
        {
            std::lock_guard<std::mutex> lock(g_requestMutex);
            g_assignPending.store(false, std::memory_order_relaxed);
            requests.swap(g_assignRequests);
            for (int i = 0; i < kHostPadPlayers; ++i)
                order[i] = g_padOrder[i];
        }
        bool changed = false;
        for (const auto &[id, player] : requests)
        {
            Pad *pad = padById(id);
            if (pad == nullptr || player >= kHostPadPlayers)
                continue;
            const int from = pad->player;
            if (from == player)
                continue;
            if (player < 0)
            {
                stopMotors(*pad);
                pad->player = -1;
                pad->benched = true;
                std::fprintf(stderr, "[pad] %s: no player (by hand)\n", pad->name.c_str());
            }
            else
            {
                if (Pad *other = padInSeat(player))
                {
                    stopMotors(*other);
                    other->player = from;
                    other->benched = from < 0;
                    if (from >= 0)
                        logSeat(*other, "swapped");
                }
                stopMotors(*pad);
                pad->player = player;
                pad->benched = false;
                logSeat(*pad, "by hand");
            }
            {
                std::lock_guard<std::mutex> lock(g_motorMutex);
                for (auto &queue : g_motorQueue)
                    queue.clear();
            }
            g_seatsChangedByHand = true;
            changed = true;
        }
        if (g_seatsChangedByHand)
        {
            g_seatsChangedByHand = false;
            std::lock_guard<std::mutex> lock(g_requestMutex);
            for (int player = 0; player < kHostPadPlayers; ++player)
            {
                const Pad *p = padInSeat(player);
                g_padOrder[player] = p != nullptr ? p->guid : std::string();
                order[player] = g_padOrder[player];
            }
        }

        // Waiting controllers, the remembered order first, then the order they connected in.
        std::vector<Pad *> waiting;
        for (Pad &p : g_pads)
            if (p.player < 0 && !p.benched && (!p.generic || anyButtonDown(p.ctrl)))
                waiting.push_back(&p);
        auto rank = [&order](const Pad *p)
        {
            for (int i = 0; i < kHostPadPlayers; ++i)
                if (!order[i].empty() && order[i] == p->guid)
                    return i;
            return kHostPadPlayers;
        };
        std::stable_sort(waiting.begin(), waiting.end(), [&](const Pad *a, const Pad *b)
                         { return rank(a) != rank(b) ? rank(a) < rank(b) : a->order < b->order; });
        for (Pad *p : waiting)
        {
            int firstFree = -1;
            for (int i = 0; i < kHostPadPlayers && firstFree < 0; ++i)
                if (padInSeat(i) == nullptr)
                    firstFree = i;
            if (firstFree < 0)
                break; // four players seated
            int seat = firstFree;
            const int remembered = rank(p);
            if (remembered < kHostPadPlayers && padInSeat(remembered) == nullptr)
            {
                bool lowerTaken = true;
                for (int i = 0; i < remembered; ++i)
                    lowerTaken = lowerTaken && padInSeat(i) != nullptr;
                if (lowerTaken)
                    seat = remembered;
            }
            p->player = seat;
            logSeat(*p, p->generic ? "joined with a button" : "connected");
            changed = true;
        }
        if (changed)
        {
            int seated = 0;
            for (const Pad &p : g_pads)
            {
                if (p.player >= 0)
                    ++seated;
                SDL_GameControllerSetPlayerIndex(p.ctrl, p.player);
            }
            SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, seated > 1 ? "1" : "0");
            refreshDevices();
        }
    }

    uint64_t readPad(SDL_GameController *pad)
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
            if (SDL_GameControllerGetButton(pad, m.button))
                buttons |= m.bit;
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > kTriggerPressed)
            buttons |= PAD_L2;
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > kTriggerPressed)
            buttons |= PAD_R2;
        return (1ull << 63) | buttons |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX))) << 16) |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY))) << 24) |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX))) << 32) |
               (static_cast<uint64_t>(axisByte(SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY))) << 40) |
               (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_GUIDE) ? (1ull << 48) : 0ull);
    }

    // Session 35 (user: "have the Select button bring up the menu, that way the controller can do
    // everything"). Amplitude uses SELECT itself - in a song it switches between the first and third
    // person view - so HOLDING it opens the menu, and a tap still reaches the game: when it is
    // released, as a 100 ms press. The game's view of one controller (menus read the real button).
    std::atomic<bool> g_menuRequest{false};
    constexpr int64_t kSelectHoldNs = 500000000ll, kSelectTapNs = 100000000ll;

    uint64_t selectFilter(Pad &p, uint64_t v, int64_t now)
    {
        if (!hostSettings().selectOpensMenu)
        {
            p.selectDown = false;
            return v;
        }
        const bool down = (v & PAD_SELECT) != 0u;
        if (down && !p.selectDown)
        {
            p.selectDownNs = now;
            p.selectTaken = ps2HostMenuBlocksGameInput();
        }
        else if (down && !p.selectTaken && now - p.selectDownNs >= kSelectHoldNs)
        {
            p.selectTaken = true;
            g_menuRequest.store(true, std::memory_order_release);
        }
        else if (!down && p.selectDown && !p.selectTaken)
            p.selectTapUntilNs = now + kSelectTapNs;
        p.selectDown = down;
        v &= ~static_cast<uint64_t>(PAD_SELECT);
        if (now < p.selectTapUntilNs)
            v |= PAD_SELECT;
        return v;
    }

    void applyMotors(Pad &pad)
    {
        uint32_t latched = 0u;
        {
            const int64_t now = steadyNs();
            std::lock_guard<std::mutex> lock(g_motorMutex);
            std::deque<MotorEvent> &queue = g_motorQueue[pad.player];
            while (!queue.empty() && queue.front().dueNs <= now)
            {
                const uint32_t v = queue.front().value;
                latched = ((latched | v) & 0xFFu) | std::max(latched & 0xFF00u, v & 0xFF00u);
                pad.current = v;
                queue.pop_front();
            }
        }
        const uint32_t merged = ((pad.current | latched) & 0xFFu) | std::max(pad.current & 0xFF00u, latched & 0xFF00u);
        const uint32_t want = hostSettings().vibration ? merged : 0u;
        const auto now = std::chrono::steady_clock::now();
        // SDL rumble runs for a set time: re-send while the motors run, so a game that stops
        // updating them (or a paused process) never leaves the pad buzzing for long.
        if (want == pad.sentMotors && (want == 0u || now - pad.sentAt < std::chrono::milliseconds(400)))
            return;
        const uint8_t small = static_cast<uint8_t>(want & 0xFFu);
        const uint8_t large = static_cast<uint8_t>((want >> 8) & 0xFFu);
        // The DualShock 2's large motor is the heavy, low-frequency one (a speed 0-255); its small
        // motor is a light buzz that is only ever on or off.
        const Uint16 low = static_cast<Uint16>(large * 257u);
        const Uint16 high = small != 0u ? 0xFFFFu : 0u;
        SDL_GameControllerRumble(pad.ctrl, low, high, want != 0u ? 1000u : 0u);
        pad.sentMotors = want;
        pad.sentAt = now;
    }

#if defined(_WIN32)
    // SDL's Raw Input and device-change notifications arrive as window messages to a hidden window
    // it made on THIS thread (the joystick subsystem's). Nothing else pumps this thread's queue, so
    // an Xbox pad read through Raw Input never got its button reports - only its triggers, which
    // SDL reads through XInput beside it (session 28: "only L2 and R2 work"). Before session 23
    // SDL lived on the main thread, where GLFW's own message loop drained it.
    void pumpMessages()
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
#endif
#endif
}

#if defined(PS2X_HAVE_SDL2)
namespace
{
    void pollOnce(bool ownThread);

    // ---- The controllers on their own thread, every millisecond (session 23) ------------------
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
            pollOnce(true);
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
            sdlStop();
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
            // The settings are the main thread's: hand the PadPoll thread what it needs first.
            ps2HostGamepadSetDriver(static_cast<HostPadDriver>(hostSettings().padDriver));
            ps2HostGamepadSetPadOrder(hostSettings().padOrder);
            ps2HostGamepadSetRumbleDelayMs(hostSettings().rumbleDelayMs);
            g_threadRun.store(true, std::memory_order_release);
            g_thread = std::thread(threadMain);
        }
        return;
    }
    if (!g_tried)
    {
        ps2HostGamepadSetDriver(static_cast<HostPadDriver>(hostSettings().padDriver));
        ps2HostGamepadSetPadOrder(hostSettings().padOrder);
        ps2HostGamepadSetRumbleDelayMs(hostSettings().rumbleDelayMs);
        init();
    }
    if (!g_active.load(std::memory_order_relaxed))
        return;
    pollOnce(false);
#endif
}

#if defined(PS2X_HAVE_SDL2)
namespace
{
void pollOnce(bool ownThread)
{
#if defined(_WIN32)
    if (ownThread)
        pumpMessages();
#else
    (void)ownThread;
#endif
    if (g_driver.load(std::memory_order_relaxed) != g_appliedDriver)
    {
        sdlStop();
        if (!sdlStart())
        {
            g_active.store(false, std::memory_order_release);
            return;
        }
    }
    SDL_GameControllerUpdate();
    latency::padPoll();
    captureStep();
    {
        static int s_lastCount = -1;
        static auto s_lastSync = std::chrono::steady_clock::now();
        const int count = SDL_NumJoysticks();
        const auto now = std::chrono::steady_clock::now();
        bool detached = false;
        for (const Pad &p : g_pads)
            detached = detached || !SDL_GameControllerGetAttached(p.ctrl);
        if (count != s_lastCount || detached || now - s_lastSync > std::chrono::milliseconds(500))
        {
            s_lastCount = count;
            s_lastSync = now;
            syncPads();
        }
    }
    seatPads();

    uint64_t seats[kHostPadPlayers] = {kIdle, kIdle, kIdle, kIdle};
    uint16_t anyButtons = 0u;
    bool anyGuide = false;
    uint64_t anyStick = kIdle;
    int anyStickReach = -1;
    const int64_t nowNs = steadyNs();
    for (Pad &p : g_pads)
    {
        // Menus listen to every seated controller and every known one waiting for a seat; a
        // generic device counts once a player has it.
        if (p.player < 0 && (p.generic || p.benched))
            continue;
        const uint64_t v = readPad(p.ctrl);
        const uint64_t game = selectFilter(p, v, nowNs);
        if (p.player >= 0)
        {
            seats[p.player] = game;
            applyMotors(p);
        }
        anyButtons |= static_cast<uint16_t>(v & 0xFFFFu);
        anyGuide = anyGuide || ((v >> 48) & 1u) != 0u;
        const HostPadSnapshot s = unpack(v);
        const int reach = std::max(std::abs(s.lx - 0x80), std::abs(s.ly - 0x80));
        if (reach > anyStickReach)
        {
            anyStickReach = reach;
            anyStick = v;
        }
    }
    for (int player = 0; player < kHostPadPlayers; ++player)
        g_snapshot[player].store(seats[player], std::memory_order_release);
    const uint64_t any = anyStickReach < 0 ? kIdle
                                           : ((1ull << 63) | (anyStick & 0x0000FFFFFFFF0000ull) | anyButtons |
                                              (anyGuide ? (1ull << 48) : 0ull));
    g_anySnapshot.store(any, std::memory_order_release);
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
    sdlStop();
    g_active.store(false, std::memory_order_release);
#endif
}

bool ps2HostGamepadActive()
{
    return g_active.load(std::memory_order_acquire);
}

HostPadSnapshot ps2HostGamepadSnapshotForGame(int player)
{
    if (player < 0 || player >= kHostPadPlayers)
        return HostPadSnapshot{};
    // One sample per guest frame, like the console's VBlank poll: reads within 4 ms of the first
    // (the game reads twice, ~0.1 ms apart, ~2.5 ms after its VBlank) see the same state.
    static std::atomic<uint64_t> s_latched[kHostPadPlayers] = {kIdle, kIdle, kIdle, kIdle};
    static std::atomic<int64_t> s_latchedNs[kHostPadPlayers] = {0, 0, 0, 0};
    const int64_t now = steadyNs();
    uint64_t v = s_latched[player].load(std::memory_order_acquire);
    if (now - s_latchedNs[player].load(std::memory_order_relaxed) > 4000000ll)
    {
        v = g_snapshot[player].load(std::memory_order_acquire);
        s_latched[player].store(v, std::memory_order_release);
        s_latchedNs[player].store(now, std::memory_order_relaxed);
    }
    return unpack(v);
}

HostPadSnapshot ps2HostGamepadSnapshot()
{
    return unpack(g_anySnapshot.load(std::memory_order_acquire));
}

bool ps2HostGamepadPlayerConnected(int player)
{
    if (player < 0 || player >= kHostPadPlayers)
        return false;
    return (g_snapshot[player].load(std::memory_order_acquire) >> 63) != 0u;
}

void ps2HostGamepadSetMotors(int player, uint8_t small, uint8_t large)
{
    if (player < 0 || player >= kHostPadPlayers)
        return;
    const uint32_t value = static_cast<uint32_t>(small != 0u ? 1u : 0u) | (static_cast<uint32_t>(large) << 8);
    const int64_t due = steadyNs() + static_cast<int64_t>(g_rumbleDelayMs.load(std::memory_order_relaxed)) * 1000000ll;
    std::lock_guard<std::mutex> lock(g_motorMutex);
    std::deque<MotorEvent> &queue = g_motorQueue[player];
    if (!queue.empty() && queue.back().value == value)
        return;
    queue.push_back(MotorEvent{due, value});
    while (queue.size() > 64u) // a pad thread that is not running (no SDL) must not grow it
        queue.pop_front();
}

bool ps2HostGamepadTakeMenuRequest()
{
#if defined(PS2X_HAVE_SDL2)
    return g_menuRequest.exchange(false, std::memory_order_acq_rel);
#else
    return false;
#endif
}

void ps2HostGamepadSetRumbleDelayMs(int ms)
{
    g_rumbleDelayMs.store(std::clamp(ms, 0, 100), std::memory_order_relaxed);
}

std::string ps2HostGamepadName()
{
    return ps2HostGamepadPlayerName(0);
}

std::string ps2HostGamepadPlayerName(int player)
{
    if (player < 0 || player >= kHostPadPlayers)
        return std::string();
    std::lock_guard<std::mutex> lock(g_infoMutex);
    return g_names[player];
}

void ps2HostGamepadAssign(int instanceId, int player)
{
    std::lock_guard<std::mutex> lock(g_requestMutex);
    g_assignRequests.emplace_back(instanceId, player);
    g_assignPending.store(true, std::memory_order_release);
}

void ps2HostGamepadSetDriver(HostPadDriver driver)
{
    g_driver.store(std::clamp(static_cast<int>(driver), 0, 2), std::memory_order_relaxed);
}

std::string ps2HostGamepadPadOrder()
{
    std::lock_guard<std::mutex> lock(g_requestMutex);
    std::string text;
    for (int i = 0; i < kHostPadPlayers; ++i)
        text += (i ? ";" : "") + g_padOrder[i];
    return text;
}

void ps2HostGamepadSetPadOrder(const std::string &order)
{
    std::lock_guard<std::mutex> lock(g_requestMutex);
    size_t start = 0;
    for (int i = 0; i < kHostPadPlayers; ++i)
    {
        const size_t end = order.find(';', start);
        g_padOrder[i] = start <= order.size() ? order.substr(start, end == std::string::npos ? std::string::npos : end - start)
                                              : std::string();
        start = end == std::string::npos ? order.size() + 1 : end + 1;
    }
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
