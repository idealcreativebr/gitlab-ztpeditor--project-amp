// Runtime hooks called from generated code ([patches] hooks in the game's TOML): each runs right
// after the instruction at its address, with the guest state as that instruction left it. Session
// 18. These are patches the player can switch at run time, which a static instruction patch
// ([patches] instructions) cannot be.

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "game_overrides.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_perf_report.h"
#include "runtime/ps2_capture.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    // Cameras the widescreen hook has seen (EE thread only). The camera setup runs only when a scene
    // (re)builds its camera - 1-2 times in 2 s in a song, once when a menu screen opens - so a changed
    // setting has to reach the cameras that already exist: ps2GameHooksOnVBlank re-applies it, but
    // only to a word that still holds exactly what the hook wrote (a camera the game rebuilt or freed
    // is left alone). Session 29: every live camera is kept - only the last 16 were, so a menu's
    // camera (set up when the screen opened) missed a window resize and its text came out stretched.
    struct WidescreenCamera
    {
        uint8_t *word = nullptr;  // host pointer to camera+0x160
        uint32_t rawBits = 0;     // what the game stored ($f0)
        uint32_t writtenBits = 0; // what is there now
        float factor = 1.0f;
    };
    std::unordered_map<uint8_t *, WidescreenCamera> g_cameras;
    constexpr size_t kMaxCameras = 4096u;

    // Forget the cameras whose word no longer holds what the hook wrote (rebuilt or freed); if that
    // is not enough, all of them (the next setups record the live ones again).
    void pruneCameras()
    {
        for (auto it = g_cameras.begin(); it != g_cameras.end();)
        {
            uint32_t current = 0;
            std::memcpy(&current, it->second.word, sizeof(current));
            it = current != it->second.writtenBits ? g_cameras.erase(it) : std::next(it);
        }
        if (g_cameras.size() >= kMaxCameras)
            g_cameras.clear();
    }

    uint32_t scaledBits(uint32_t raw, float factor)
    {
        float value = 0.0f;
        std::memcpy(&value, &raw, sizeof(value));
        value *= factor;
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    float bitsToFloat(uint32_t bits)
    {
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    uint32_t floatToBits(float value)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    // UTC time of day with milliseconds: two players' logs line up on it (PCs keep NTP time).
    std::string utcNow()
    {
        const auto now = std::chrono::system_clock::now();
        const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
        const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                            now.time_since_epoch()).count() % 1000);
        std::tm utc{};
#if defined(_WIN32)
        gmtime_s(&utc, &seconds);
#else
        gmtime_r(&seconds, &utc);
#endif
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d UTC", utc.tm_hour, utc.tm_min, utc.tm_sec, ms);
        return buffer;
    }

    // How long a match host waits for the other players to finish loading (session 23, see
    // onlineStartTracker). PS2X_ONLINE_LOAD_WAIT=<seconds>; 20 = the game's own value.
    double onlineLoadWaitMs()
    {
        static const double s_ms = []()
        {
            const char *value = std::getenv("PS2X_ONLINE_LOAD_WAIT");
            const double seconds = (value != nullptr && *value != 0) ? std::atof(value) : 80.0;
            return (seconds >= 1.0 && seconds <= 3600.0 ? seconds : 80.0) * 1000.0;
        }();
        return s_ms;
    }

    // ---- Amplitude's match start, followed and repaired (session 23) -----------------------------
    //
    // The user: online, the other player "starting later than I did ... it loaded him much later
    // than me ... consistent from there, offset about 10 seconds". The start protocol (IDA):
    //   * the host, once everyone is ready (state 1), sends LoadGamePkt; every game loads the song;
    //     a game that has loaded sets its own state to 3 (sub_255228 -> ClientStatusPkt);
    //   * the host's net update (sub_258478) arms a deadline when it starts loading (net+0x2D0 =
    //     1e30, sub_258008); when the host itself has loaded it sets the deadline to
    //     raw clock + 20000 ms (0x258548: 20000.0); once every player is state 3 it sends
    //     StartGamePkt {start = its synced time + 1000 ms} and every game starts the song when its
    //     own synced clock reaches that (sub_2553A0 -> sub_255C58, StartGameMsg). A packet that
    //     arrives after the start time starts at once ("Net Problem: Starting late by %d
    //     milliseconds!", sub_2568B8 - a debug print retail compiles out).
    //   * PAST THE DEADLINE the host BOOTS everyone not yet loaded (sub_258668 -> sub_258120 ->
    //     BootPkt) and sends StartGamePkt to the rest at once. A booted player still loading keeps
    //     the start time (nothing clears net+0x144) and starts when his load ends - late by however
    //     long that took.
    // On a PS2 every game loads at disc speed, so the host's own load uses up most of the wait. A
    // Project Amp host loads from an image in a second or two: its 20 s run out while a PS2 or
    // PCSX2 guest is still reading the disc. So when this game hosts, the deadline it arms is moved
    // to onlineLoadWaitMs() after the host loaded (the game's own rule is otherwise untouched: it
    // still starts the moment everyone has loaded, and still boots a player who never does).
    //
    // Everything here reads the net object *0x3B0ACC:
    //   +0xAC my player id (the host is 0), +0xB0 net state, +0x100 last error (-63 = booted),
    //   +0x140 the player list's sentinel node (node: +0 next, +0x90 player id, +0x98 state:
    //   1 ready, 2 loading, 3 loaded), +0x144 start time (synced ms, 0 = none), +0x1D0 clock offset,
    //   +0x2D0 the host's load deadline (raw game ms; 0 idle, 1e30 = loading).
    struct StartTracker
    {
        uint32_t object = 0u;
        uint32_t deadlineBits = 0u;
        uint32_t extendedBits = 0u; // what we wrote into +0x2D0 (so it is moved once)
        uint32_t startBits = 0u;
        uint32_t errorBits = 0u;
        std::vector<std::pair<uint32_t, uint32_t>> players; // (id, state)
    };
    StartTracker g_start;
    constexpr uint32_t kFloat1e30Bits = 0x7149F2CAu;

    void onlineStartTracker(uint8_t *rdram, double gameMs)
    {
        auto read32 = [rdram](uint32_t address) -> uint32_t
        {
            address &= 0x01FFFFFFu;
            uint32_t value = 0u;
            if (address != 0u && address + 4u <= 0x02000000u)
                std::memcpy(&value, rdram + address, sizeof(value));
            return value;
        };
        const uint32_t object = read32(0x3B0ACCu) & 0x01FFFFFFu;
        if (object == 0u || object + 0x300u > 0x02000000u)
        {
            g_start = StartTracker{};
            return;
        }
        if (object != g_start.object)
        {
            g_start = StartTracker{};
            g_start.object = object;
        }
        const double synced = gameMs + static_cast<double>(bitsToFloat(read32(object + 0x1D0u)));
        const uint32_t myId = read32(object + 0xACu);
        auto say = [&](const std::string &text)
        {
            const std::string line = utcNow() + " " + text;
            std::fprintf(stderr, "[online-start] %s\n", line.c_str());
            perfreport::setOnline("start: " + line);
        };

        // The players and their load states.
        std::vector<std::pair<uint32_t, uint32_t>> players;
        const uint32_t sentinel = read32(object + 0x140u) & 0x01FFFFFFu;
        if (sentinel != 0u)
        {
            uint32_t node = read32(sentinel) & 0x01FFFFFFu;
            for (int guard = 0; node != 0u && node != sentinel && guard < 32; ++guard)
            {
                players.emplace_back(read32(node + 0x90u), read32(node + 0x98u));
                node = read32(node) & 0x01FFFFFFu;
            }
        }
        if (players != g_start.players)
        {
            std::string text = "players (id:state, 1 ready 2 loading 3 loaded):";
            for (const auto &p : players)
                text += " " + std::to_string(static_cast<int32_t>(p.first)) + ":" +
                        std::to_string(static_cast<int32_t>(p.second)) + (p.first == myId ? "(me)" : "");
            say(text + " (id 0 = host)");
            g_start.players = players;
        }

        // The host's load deadline: move the one the game arms when the host has loaded.
        uint32_t deadlineBits = read32(object + 0x2D0u);
        if (deadlineBits != g_start.deadlineBits)
        {
            if (deadlineBits == 0u)
                say("host: load wait over (every player loaded, or the rest booted) - StartGamePkt sent");
            else if (deadlineBits == kFloat1e30Bits)
                say("host: loading started, waiting for every player to load");
            else if (deadlineBits != g_start.extendedBits)
            {
                // The game just armed "host loaded + 20 s".
                const float deadline = bitsToFloat(deadlineBits);
                const float moved = static_cast<float>(gameMs + onlineLoadWaitMs());
                char text[200];
                if (moved > deadline)
                {
                    deadlineBits = floatToBits(moved);
                    std::memcpy(rdram + object + 0x2D0u, &deadlineBits, sizeof(deadlineBits));
                    g_start.extendedBits = deadlineBits;
                    std::snprintf(text, sizeof(text), "host: loaded; the game's wait for the others (%.1f s) extended to %.1f s",
                                  (static_cast<double>(deadline) - gameMs) / 1000.0, onlineLoadWaitMs() / 1000.0);
                }
                else
                {
                    std::snprintf(text, sizeof(text), "host: loaded; waiting up to %.1f s for the others",
                                  (static_cast<double>(deadline) - gameMs) / 1000.0);
                }
                say(text);
            }
            g_start.deadlineBits = deadlineBits;
        }

        // The start time from StartGamePkt, and the moment the game acts on it.
        const uint32_t startBits = read32(object + 0x144u);
        if (startBits != g_start.startBits)
        {
            char text[200];
            if (startBits != 0u)
            {
                const double lead = static_cast<double>(bitsToFloat(startBits)) - synced;
                std::snprintf(text, sizeof(text), "StartGamePkt: song starts at synced %.1f ms, %s %.0f ms",
                              static_cast<double>(bitsToFloat(startBits)), lead >= 0.0 ? "in" : "LATE by",
                              lead >= 0.0 ? lead : -lead);
            }
            else
            {
                const double late = synced - static_cast<double>(bitsToFloat(g_start.startBits));
                std::snprintf(text, sizeof(text), "song started (synced %.1f ms, %+.0f ms after the agreed start)",
                              synced, late);
            }
            say(text);
            g_start.startBits = startBits;
        }

        const uint32_t errorBits = read32(object + 0x100u);
        if (errorBits != g_start.errorBits)
        {
            const int32_t error = static_cast<int32_t>(errorBits);
            say("net error " + std::to_string(error) + (error == -63 ? " (this player was booted by the host)" : ""));
            g_start.errorBits = errorBits;
        }
    }
}

// Amplitude's online timing, from the game's own state (session 22, the user's "out of sync with other
// players" report). Online, each game syncs its clock to the match host's: ClockSyncTask sends five
// time requests, the host answers with a TimeResponsePkt {req: echoed, send: host clock}, and each
// sample is [rtt, offset = send + rtt/2 - now]; the median offset goes to the net game object
// (sub_25CAA8 -> sub_25A4A8, state 3), and synced time = game clock + offset (sub_25A408). Logged
// every 2 s and on every change, against the wall clock:
//   game clock   u64 0x3B2260 - COP0 Count ticks accumulated by Harmonix's timer; ms = / 294912
//   net object   *0x3B0ACC: +0xB0 state (3 = synced), +0x1D0 offset (ms, float), +0x180 the task,
//                whose samples [rtt ms, offset ms] run from *(task+8) to *(task+12)
//   song         *(0x440D44)+0x158 - song ticks, 16 per VBlank
void ps2GameHooksOnlineTiming(uint8_t *rdram, uint64_t vsyncTick)
{
    static const auto s_start = std::chrono::steady_clock::now();
    static auto s_last = std::chrono::steady_clock::time_point{};
    static int s_lastState = -2;
    static uint32_t s_lastOffsetBits = 0u, s_lastSamples = ~0u;
    auto read32 = [rdram](uint32_t address) -> uint32_t
    {
        address &= 0x01FFFFFFu;
        uint32_t value = 0u;
        if (address != 0u && address + 4u <= 0x02000000u)
            std::memcpy(&value, rdram + address, sizeof(value));
        return value;
    };
    auto readFloat = [&](uint32_t address)
    {
        const uint32_t bits = read32(address);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    const auto now = std::chrono::steady_clock::now();
    uint64_t ticks = 0u;
    std::memcpy(&ticks, rdram + 0x3B2260u, sizeof(ticks));
    const double gameMs = static_cast<double>(ticks) / 294912.0;
    onlineStartTracker(rdram, gameMs);
    const uint32_t object = read32(0x3B0ACCu);
    const int state = object != 0u ? static_cast<int>(read32(object + 0xB0u)) : -1;
    const uint32_t offsetBits = object != 0u ? read32(object + 0x1D0u) : 0u;
    const uint32_t task = object != 0u ? read32(object + 0x180u) : 0u;
    const uint32_t first = task != 0u ? read32(task + 8u) & 0x01FFFFFFu : 0u;
    const uint32_t last = task != 0u ? read32(task + 12u) & 0x01FFFFFFu : 0u;
    const uint32_t samples = (first != 0u && last >= first && last - first <= 64u * 8u) ? (last - first) / 8u : 0u;
    const bool changed = state != s_lastState || offsetBits != s_lastOffsetBits || samples != s_lastSamples;
    if (!changed && now - s_last < std::chrono::seconds(2))
        return;
    s_last = now;
    s_lastState = state;
    s_lastOffsetBits = offsetBits;
    s_lastSamples = samples;
    float offset = 0.0f;
    std::memcpy(&offset, &offsetBits, sizeof(offset));
    const double wallMs = std::chrono::duration<double, std::milli>(now - s_start).count();
    const uint32_t songObject = read32(0x440D44u);
    std::string sampleText;
    for (uint32_t i = 0; i < samples; ++i)
    {
        char buffer[48];
        std::snprintf(buffer, sizeof(buffer), " %.1f/%+.1f", readFloat(first + i * 8u), readFloat(first + i * 8u + 4u));
        sampleText += buffer;
    }
    char line[256];
    std::snprintf(line, sizeof(line),
                  "wall=%.1fs game=%.1fms (game-wall %+.1fms) state=%d offset=%+.1fms synced=%.1fms vblank=%llu song=%.0f",
                  wallMs / 1000.0, gameMs, gameMs - wallMs, state, static_cast<double>(offset),
                  gameMs + static_cast<double>(offset), static_cast<unsigned long long>(vsyncTick),
                  songObject != 0u ? static_cast<double>(readFloat(songObject + 0x158u)) : 0.0);
    const std::string text = utcNow() + " " + line + " samples(rtt/offset ms):" + (sampleText.empty() ? " -" : sampleText);
    std::fprintf(stderr, "[online] %s\n", text.c_str());
    // --diagnostics' summary: every change, and the running clocks every 30 s.
    static auto s_lastSummary = std::chrono::steady_clock::time_point{};
    if (changed || now - s_lastSummary >= std::chrono::seconds(30))
    {
        s_lastSummary = now;
        perfreport::setOnline(text);
    }
}

// Amplitude (SCUS-97258), sub_221930 - the camera's projection setup. 0x221A88 is
// `swc1 $f0, 0x160($s0)`: the projection's horizontal scale (1 / tan(fov / 2)). PCSX2's widescreen
// patch (patches.zip, SCUS-97258_2F7B4DB8.pnach - Aced14, 2007excalibur2007) stores $f0 * 0.75
// there instead, leaving $f0 itself alone for the terms computed after it; so does this, with the
// factor following the displayed aspect ((4/3) / aspect; 0.75 at 16:9) and 1 when it is off.
//
// The menus and the HUD draw through the same kind of camera (a far, narrow one), so they come out
// narrower by the same factor and keep their shape once the picture is widened to the window: the
// UI stays in the middle, the 3D view fills the sides (session 29, measured on the arena select).
void ps2HookWidescreenCamera(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const float factor = hostWidescreenFactor();
    // PS2X_WIDESCREEN_TRACE=1 (TEMP diag): how often the camera setup runs.
    static const bool s_trace = []()
    {
        const char *value = std::getenv("PS2X_WIDESCREEN_TRACE");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    if (s_trace)
    {
        static uint64_t s_calls = 0;
        static auto s_window = std::chrono::steady_clock::now();
        ++s_calls;
        const auto now = std::chrono::steady_clock::now();
        if (now - s_window >= std::chrono::seconds(2))
        {
            std::fprintf(stderr, "[widescreen] camera setups=%llu in 2s factor=%.4f cameras=%zu\n",
                         static_cast<unsigned long long>(s_calls), factor, g_cameras.size());
            s_calls = 0;
            s_window = now;
        }
    }

    const uint32_t address = ADD32(GPR_U32(ctx, 16), 0x160);
    const uint32_t raw = READ32(address);
    const uint32_t written = factor == 1.0f ? raw : scaledBits(raw, factor);
    if (written != raw)
        WRITE32(address, written);
    static const bool s_traceAll = []()
    {
        const char *value = std::getenv("PS2X_WIDESCREEN_TRACE");
        return value != nullptr && *value == '2';
    }();
    if (s_traceAll)
        std::fprintf(stderr, "[widescreen] setup camera 0x%08X caller=0x%08X raw=%g written=%g factor=%.4f\n",
                     address - 0x160u, READ32(GPR_U32(ctx, 29)), bitsToFloat(raw), bitsToFloat(written), factor);

    // Remember it (main RAM only) so a later change of the setting reaches it at once.
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (physical + 4u <= PS2_RAM_SIZE)
    {
        uint8_t *word = rdram + physical;
        if (g_cameras.size() >= kMaxCameras && g_cameras.find(word) == g_cameras.end())
            pruneCameras();
        WidescreenCamera &entry = g_cameras[word];
        entry.word = word;
        entry.rawBits = raw;
        entry.writtenBits = written;
        entry.factor = factor;
    }
}

void ps2GameHooksOnVBlank()
{
    if (g_cameras.empty())
        return;
    // Every 5 s, drop the cameras the game has rebuilt or freed since (their word changed), so the
    // list holds only live ones when the next resize comes.
    static uint32_t s_vblanks = 0;
    if (++s_vblanks % 300u == 0u)
        pruneCameras();
    const float factor = hostWidescreenFactor();
    static const bool s_traceAll = []()
    {
        const char *value = std::getenv("PS2X_WIDESCREEN_TRACE");
        return value != nullptr && *value == '2';
    }();
    for (auto it = g_cameras.begin(); it != g_cameras.end();)
    {
        WidescreenCamera &c = it->second;
        if (c.factor == factor)
        {
            ++it;
            continue;
        }
        uint32_t current = 0;
        std::memcpy(&current, c.word, sizeof(current));
        if (current != c.writtenBits)
        {
            // Rebuilt or gone: the next camera setup records it again.
            it = g_cameras.erase(it);
            continue;
        }
        const uint32_t next = factor == 1.0f ? c.rawBits : scaledBits(c.rawBits, factor);
        if (s_traceAll)
            std::fprintf(stderr, "[widescreen] vblank rewrite word %p raw=%g %g -> %g factor %.4f -> %.4f\n",
                         static_cast<void *>(c.word), bitsToFloat(c.rawBits), bitsToFloat(current),
                         bitsToFloat(next), c.factor, factor);
        std::memcpy(c.word, &next, sizeof(next));
        c.writtenBits = next;
        c.factor = factor;
        ++it;
    }
}

// ---- The on-screen keyboard (session 19, AMPLITUDE_RECOMP.md 4 #169) ---------------------------
//
// Amplitude's KeyboardPanel (vtable 0x3D0370) is the text entry for names, passwords and lobby
// chat. It takes characters from a USB keyboard (libusbkb -> KeyboardKeyMsg -> sub_1A93A0), so the
// PC keyboard can type into it - but the same keys are also the controller when no gamepad is
// connected. The panel's Enter (slot 6, sub_1A8B58), Exit (slot 7, sub_1A8E80) and destructor
// (slot 1, sub_3625F8) are hooked at their first instruction ($a0 = the panel): while any panel is
// open, ps2_pad.cpp routes the keyboard to the emulated USB keyboard instead of the controller.
namespace
{
    std::vector<uint32_t> g_openKeyboardPanels; // EE thread only
    std::atomic<bool> g_textEntryActive{false};

    void publishTextEntry()
    {
        const bool active = !g_openKeyboardPanels.empty();
        if (g_textEntryActive.exchange(active, std::memory_order_relaxed) != active)
            std::fprintf(stderr, "[keyboard] on-screen keyboard %s\n", active ? "open" : "closed");
    }

    void forgetKeyboardPanel(uint32_t panel)
    {
        for (size_t i = 0; i < g_openKeyboardPanels.size(); ++i)
        {
            if (g_openKeyboardPanels[i] == panel)
            {
                g_openKeyboardPanels.erase(g_openKeyboardPanels.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
        publishTextEntry();
    }
}

void ps2HookKeyboardPanelEnter(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    (void)rdram;
    (void)runtime;
    const uint32_t panel = GPR_U32(ctx, 4);
    for (uint32_t p : g_openKeyboardPanels)
        if (p == panel)
            return;
    if (g_openKeyboardPanels.size() < 16u)
        g_openKeyboardPanels.push_back(panel);
    publishTextEntry();
}

void ps2HookKeyboardPanelExit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    (void)rdram;
    (void)runtime;
    forgetKeyboardPanel(GPR_U32(ctx, 4));
}

// ---- The launcher's game side (session 23) -----------------------------------------------------
// Amplitude's title screen arms its attract demo when it starts (sub_18D200: screen+0x70 = game ms
// + attract_delay_ms; sub_18CCB0 launches the demo once the clock passes it). While the launcher is
// up the deadline is pushed far out every VBlank; on "Play" it is re-armed with the delay the game
// chose, from then.
namespace
{
    std::atomic<uint32_t> g_titleScreen{0};
    const std::chrono::steady_clock::time_point g_processStart = std::chrono::steady_clock::now(); // static init
    std::atomic<bool> g_launcherActive{false};
    std::atomic<bool> g_titleReached{false};
    float g_attractDelayMs = 0.0f; // EE thread
    bool g_holding = false;        // EE thread

    double gameMsNow(const uint8_t *rdram)
    {
        uint64_t ticks = 0u;
        std::memcpy(&ticks, rdram + 0x3B2260u, sizeof(ticks));
        return static_cast<double>(ticks) / 294912.0;
    }
}

void ps2LauncherOnTitleEnter(uint8_t *rdram, uint32_t screen)
{
    screen &= 0x01FFFFFFu;
    if (screen == 0u || screen + 0x74u > 0x02000000u)
        return;
    float deadline = 0.0f;
    std::memcpy(&deadline, rdram + screen + 0x70u, sizeof(deadline));
    g_attractDelayMs = static_cast<float>(static_cast<double>(deadline) - gameMsNow(rdram));
    g_titleScreen.store(screen, std::memory_order_release);
    ps2EeSetTurbo(false); // the hidden boot's fast start ends here (session 24)
    if (!g_titleReached.exchange(true, std::memory_order_acq_rel))
        std::fprintf(stderr, "[launcher] title screen up %.1f s after start (attract demo after %.0f s idle)\n",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - g_processStart).count(),
                     g_attractDelayMs / 1000.0);
}

namespace
{
    // PS2X_PREVIEW_LOG=1 (session 28): the menu music / song preview state (sub_1967F0's globals) -
    // state 0x3AF890 (0/1 menu music starting/playing, 2-4 stopping for a song), the preview stream
    // 0x3AF894, the pending preview name's length 0x4368A8, the fade step 0x3AF89C and level 0x3AF898
    // - whenever one of the first four changes.
    void previewDiag(uint8_t *rdram)
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_PREVIEW_LOG");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        if (!s_on || rdram == nullptr)
            return;
        uint32_t state = 0, stream = 0, nameLength = 0;
        float step = 0.0f, level = 0.0f;
        std::memcpy(&state, rdram + 0x3AF890u, 4);
        std::memcpy(&stream, rdram + 0x3AF894u, 4);
        std::memcpy(&level, rdram + 0x3AF898u, 4);
        std::memcpy(&step, rdram + 0x3AF89Cu, 4);
        std::memcpy(&nameLength, rdram + 0x4368A8u, 4);
        static uint32_t s_state = ~0u, s_stream = ~0u, s_name = ~0u;
        static int s_dir = 2;
        const int dir = step > 0.0f ? 1 : (step < 0.0f ? -1 : 0);
        if (state == s_state && stream == s_stream && nameLength == s_name && dir == s_dir)
            return;
        s_state = state;
        s_stream = stream;
        s_name = nameLength;
        s_dir = dir;
        std::fprintf(stderr, "[preview] t=%.3f state=%u stream=0x%X pending-name=%u fade=%s level=%.2f\n",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - g_processStart).count(), state,
                     stream, nameLength, dir > 0 ? "in" : (dir < 0 ? "out" : "-"), level);
    }
}

void ps2LauncherOnVBlank(uint8_t *rdram)
{
    previewDiag(rdram);
    const uint32_t screen = g_titleScreen.load(std::memory_order_acquire);
    if (rdram == nullptr || screen == 0u)
        return;
    const bool hold = g_launcherActive.load(std::memory_order_acquire);
    float deadline = 0.0f;
    std::memcpy(&deadline, rdram + screen + 0x70u, sizeof(deadline));
    if (hold)
    {
        // Only while it still reads as an armed deadline: the screen may be gone.
        if (deadline > 0.0f)
        {
            const float never = 1.0e30f;
            std::memcpy(rdram + screen + 0x70u, &never, sizeof(never));
            g_holding = true;
        }
    }
    else if (g_holding)
    {
        g_holding = false;
        if (deadline >= 1.0e29f)
        {
            const float rearmed = static_cast<float>(gameMsNow(rdram) + g_attractDelayMs);
            std::memcpy(rdram + screen + 0x70u, &rearmed, sizeof(rearmed));
        }
        g_titleScreen.store(0u, std::memory_order_release); // hands off from here on
    }
}

void ps2LauncherSetActive(bool active)
{
    g_launcherActive.store(active, std::memory_order_release);
}

bool ps2LauncherActive()
{
    return g_launcherActive.load(std::memory_order_acquire);
}

bool ps2LauncherTitleReached()
{
    return g_titleReached.load(std::memory_order_acquire);
}

// ---- Straight to the title (session 24) -------------------------------------------------------
// The boot's screens (metagame/meta.ui): initial_mc_check -> sony_pres (a 2 s fade in, held 3.5 s,
// a 2 s fade out) -> hmx_logo (2 s + 1 s + 2 s) -> blank, where the boot state machine (sub_165150
// state 7) waits for its sound banks, plays the intro movie and goes to the title - ~12.5 s of logos
// that the launcher used to hide. Every screen change by name goes through sub_20D718(ui, name),
// which finds the screen by string compare; with skip_intro on, the two logo names become the
// "blank" string in the game's own data (0x3E6018, the literal the state machine compares with).
namespace
{
    std::atomic<bool> g_bootHidden{false};
    std::atomic<bool> g_introFirstBoot{false};
}

void ps2LauncherSetBootHidden(bool hidden)
{
    g_bootHidden.store(hidden, std::memory_order_release);
}

bool ps2LauncherBootHidden()
{
    return g_bootHidden.load(std::memory_order_acquire);
}

void ps2IntroSetFirstBoot(bool firstBoot)
{
    g_introFirstBoot.store(firstBoot, std::memory_order_release);
}

bool ps2IntroTakeFirstBootDone()
{
    return g_titleReached.load(std::memory_order_acquire) && g_introFirstBoot.exchange(false, std::memory_order_acq_rel);
}

void ps2GameScreenRedirect(uint8_t *rdram, R5900Context *ctx)
{
    static const int s_env = []()
    {
        const char *value = std::getenv("PS2X_SKIP_LOGOS");
        return (value == nullptr || *value == 0) ? -1 : (*value == '0' ? 0 : 1);
    }();
    // PS2X_SCREEN_LOG=1: every screen change by name, with the time since start.
    static const bool s_log = []()
    {
        const char *value = std::getenv("PS2X_SCREEN_LOG");
        return value != nullptr && *value == '1';
    }();
    const uint32_t name = GPR_U32(ctx, 5) & 0x01FFFFFFu;
    if (rdram == nullptr || name == 0u || name + 16u > 0x02000000u)
        return;
    const char *text = reinterpret_cast<const char *>(rdram + name);
    capture::screen(text);
    if (s_log)
        std::fprintf(stderr, "[screen] %.2f s: go to '%.40s'\n",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - g_processStart).count(), text);
    if (g_titleReached.load(std::memory_order_acquire))
        return;
    if (s_env == 0 || (s_env < 0 && !hostSettings().skipIntroMovie))
        return;
    const bool sony = std::strncmp(text, "sony_pres", 10) == 0;
    if (!sony && std::strncmp(text, "hmx_logo", 9) != 0)
        return;
    constexpr uint32_t kBlank = 0x3E6018u;
    if (std::memcmp(rdram + kBlank, "blank", 6) != 0)
        return;
    std::fprintf(stderr, "[intro] %s logo skipped (skip intro)\n", sony ? "Sony" : "Harmonix");
    SET_GPR_U32(ctx, 5, kBlank);
}

// ---- The game's language (session 23) ------------------------------------------------------------
// sub_28C940 reads system/language from the game's config (none on the US disc: English), sets the
// console's language from it and names every text file after it (gen/<lang>_messages.txt.bin ...).
// The PAL disc carries French, German, Spanish and Italian files. PS2X_LANGUAGE=<name> (for now) hands
// the game one of the names it knows - the strings in the US executable's own data.
uint32_t ps2GameLanguageOverride()
{
    static const uint32_t s_address = []() -> uint32_t
    {
        const char *value = std::getenv("PS2X_LANGUAGE");
        if (value == nullptr || *value == 0)
            return 0u;
        struct Name
        {
            const char *name;
            uint32_t address;
        };
        static const Name kNames[] = {{"english", 0x41C358u}, {"french", 0x41C3A0u}, {"spanish", 0x41C3A8u},
                                      {"german", 0x41C3B0u},  {"italian", 0x41C3B8u}};
        for (const Name &n : kNames)
            if (std::strcmp(value, n.name) == 0)
            {
                std::fprintf(stderr, "[language] %s\n", n.name);
                return n.address;
            }
        std::fprintf(stderr, "[language] unknown PS2X_LANGUAGE=%s (english, french, spanish, german, italian)\n", value);
        return 0u;
    }();
    return s_address;
}

bool ps2GameTextEntryActive()
{
    return g_textEntryActive.load(std::memory_order_relaxed);
}

// ---- The song preview's late callbacks (session 28, v1.01) ------------------------------------
//
// The user: "When choosing an arena, the song preview tries to load, the main synth background music
// stops as it should, but if you back out at the right moment, the background music doesn't resume."
// The menu music / preview state (0x3AF890, sub_1967F0 runs it every frame): entering the song
// select (sub_196570) sets 0 and queues sub_196560 on the synth's job queue (synth vtable +300,
// sub_24F700) - it sets 1 ("preview mode ready": the screen then names its preview and the stream
// starts) once the jobs before it are done, ~1.6 s later (a bank load). Backing out (sub_196668)
// sets 2; with no stream left, the restore runs (menu effects, state 3) and queues sub_196550, which
// sets 4 (menu music). Backing out inside that ~1.6 s left sub_196560 still queued: it then set 1
// over the 3, the leaving screen named its preview, the stream started ON THE ARENA SCREEN with the
// music muted under it, and sub_196550 set 4 - a state in which nothing stops that stream. Silence
// until a later preview ran a whole cycle (PS2X_PREVIEW_LOG run s28sweep: 139-145 s silent). The
// window is a disc load long on a console too. Each callback now acts only on the state it was
// queued for; a stale one does nothing.
namespace
{
    void previewCallback(uint8_t *rdram, R5900Context *ctx, uint32_t from, uint32_t to, const char *name)
    {
        uint32_t state = 0;
        std::memcpy(&state, rdram + 0x3AF890u, 4);
        if (state == from)
            std::memcpy(rdram + 0x3AF890u, &to, 4);
        else
            std::fprintf(stderr, "[preview] stale %s callback ignored (state %u)\n", name, state);
        setReturnU32(ctx, to);
        ctx->pc = getRegU32(ctx, 31);
    }

    void previewReadyCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        previewCallback(rdram, ctx, 0u, 1u, "preview-ready"); // sub_196560
    }

    void menuMusicRestoredCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        previewCallback(rdram, ctx, 3u, 4u, "menu-music"); // sub_196550
    }

    void installPreviewGuards(PS2Runtime &runtime)
    {
        if (const char *value = std::getenv("PS2X_PREVIEW_GUARD"); value != nullptr && *value == '0')
            return;
        runtime.replaceFunction(0x196560u, &previewReadyCallback);
        runtime.replaceFunction(0x196550u, &menuMusicRestoredCallback);
    }
}

PS2_REGISTER_GAME_OVERRIDE("Amplitude: song preview callbacks act only on their own state", "SCUS_972.58", 0u, 0u,
                           installPreviewGuards)
