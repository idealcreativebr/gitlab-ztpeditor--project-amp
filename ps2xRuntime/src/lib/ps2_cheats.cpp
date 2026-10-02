// Amplitude's cheats as menu switches - see runtime/ps2_cheats.h (session 23).
//
// Where each lives (IDA; the codes are freq2_config.txt's `long-cheats`, buttons numbered as the pad
// data's two bytes: 0-7 = L2 R2 L1 R1 Triangle Circle Cross Square, 8-15 = Select L3 R3 Start Up
// Right Down Left):
//   pup_cheat_mode     sub_110288  dword_3AF710 ^= 1
//   scramble_gems      sub_1102E0  dword_3AF714 ^= 1
//   powerups_a_plenty  sub_110338  dword_3AF718 ^= 1
//   autopilot          sub_110390  *(dword_435F14 + 0x100) ^= 1   (the player; null outside a song)
//   gfx_cheat monkey / drugs / black_panels / no_panels   sub_1B4730 on 0x43B020: +0x60/+0x64/+0x68/+0x6C ^= 1
//   gfx_cheat circular                                    +0x70 (byte) = (+1) % 3
//   unlock_all songs   sub_168CE0 -> sub_26E0B0: *(*0x440D44 + 140) = 1, dword_3B1504 = 1
//   unlock_all freqs   sub_168CE0 -> sub_27B040: dword_3B1508 = 1
// An online match is the net object *0x3B0ACC (ps2_game_hooks.cpp).

#include "runtime/ps2_cheats.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace
{
    enum class Where
    {
        Global,     // a word at `address`
        Player,     // a word at *(0x435F14) + offset
        Gfx,        // a word at 0x43B020 + offset
        GfxByte,    // a byte at 0x43B020 + offset, cycling through `states`
        UnlockSongs,
        UnlockFreqs,
    };

    struct Def
    {
        Ps2Cheat info;
        Where where;
        uint32_t address; // Global: the word; Player / Gfx: the offset
    };

    const std::vector<Def> &defs()
    {
        static const std::vector<Def> s_defs = {
            {{"Autopilot", "The song plays itself - every gem is hit for you.", "Down, X, Up, X, Left, X, Right, X", false, true},
             Where::Player, 0x100u},
            {{"Scrambled gems", "Gems land in random lanes of each track.", "X, X, Left, Left, R3, R3, Right, Right", false, true},
             Where::Global, 0x3AF714u},
            {{"Power-ups a-plenty", "Power-ups turn up far more often.", "Square, Right, Circle, Left, X, Down, Triangle, Up", false, true},
             Where::Global, 0x3AF718u},
            {{"Power-up codes", "In a song, a D-pad code fires a power-up: Up Left Down Up Up / Down Left Down Down Down / "
                                "Up Down Left Left Down / Up Right Down Right Left / Up Left Left Down Up / Right Up Up Up Down.",
              "Right, Down, Up, Up, Up, Right, Left, Right", false, true},
             Where::Global, 0x3AF710u},
            {{"Monkey gems", "The gems are monkey heads.", "L3, L3, L3, L3, R3, R3, R3, R3, L3"}, Where::Gfx, 0x60u},
            {{"Blur", "Everything smears into trails.", "R3, R3, R3, R3, L3, L3, L3, L3, R3"}, Where::Gfx, 0x64u},
            {{"Black panels", "The track's panels are black.", "R3, L3, R3, R3, L3, R3, L3, L3, R3"}, Where::Gfx, 0x68u},
            {{"Invisible panels", "The track's panels are not drawn - only the gems.", "L3, R3, L3, L3, R3, L3, R3, R3, L3"},
             Where::Gfx, 0x6Cu},
            {{"Track shape", "Another shape for the track (three to cycle through).", "L3, L3, L3, R3, R3, R3, L3, R3, L3", false, false, 3},
             Where::GfxByte, 0x70u},
            {{"Unlock all songs", "Every song and arena, for this session.",
              "Square, Circle, Square, Circle, Up, Right, Left, Down, Down, Right, Left, Up", true},
             Where::UnlockSongs, 0u},
            {{"Unlock all FreQ parts", "Every FreQ customisation part, for this session.",
              "Up, Left, Down, Right, Up, Right, Left, Down, Square, Square, Circle, Circle, Square", true},
             Where::UnlockFreqs, 0u},
        };
        return s_defs;
    }

    std::atomic<uint8_t *> g_rdram{nullptr};
    std::atomic<bool> g_isAmplitude{false};
    std::mutex g_mutex;

    // Amplitude is recognised by the autopilot cheat's message (the format string sub_110390
    // prints, 25 bytes at 0x3D9068 in SCUS-97258), compared by FNV-1a hash so none of the game's
    // text is copied here.
    constexpr uint32_t kSignatureAddress = 0x3D9068u;
    constexpr size_t kSignatureSize = 25u;
    constexpr uint64_t kSignatureHash = 0xA250D5E9909F8F02ull;

    uint64_t fnv1a64(const uint8_t *data, size_t size)
    {
        uint64_t hash = 0xCBF29CE484222325ull;
        for (size_t i = 0; i < size; ++i)
            hash = (hash ^ data[i]) * 0x100000001B3ull;
        return hash;
    }
    std::vector<size_t> g_pending; // indices to apply at the next VBlank

    constexpr uint32_t kRam = 0x02000000u;

    uint32_t read32(const uint8_t *rdram, uint32_t address)
    {
        address &= 0x01FFFFFFu;
        uint32_t value = 0u;
        if (address + 4u <= kRam)
            std::memcpy(&value, rdram + address, sizeof(value));
        return value;
    }

    void write32(uint8_t *rdram, uint32_t address, uint32_t value)
    {
        address &= 0x01FFFFFFu;
        if (address + 4u <= kRam)
            std::memcpy(rdram + address, &value, sizeof(value));
    }

    // The word a cheat lives in (0 = not there now).
    uint32_t cellOf(const uint8_t *rdram, const Def &d)
    {
        switch (d.where)
        {
        case Where::Global: return d.address;
        case Where::Gfx:
        case Where::GfxByte: return 0x43B020u + d.address;
        case Where::Player:
        {
            const uint32_t player = read32(rdram, 0x435F14u) & 0x01FFFFFFu;
            return (player != 0u && player + d.address + 4u <= kRam) ? player + d.address : 0u;
        }
        case Where::UnlockSongs: return 0x3B1504u;
        case Where::UnlockFreqs: return 0x3B1508u;
        }
        return 0u;
    }

    bool online(const uint8_t *rdram)
    {
        return (read32(rdram, 0x3B0ACCu) & 0x01FFFFFFu) != 0u;
    }
}

const std::vector<Ps2Cheat> &ps2CheatList()
{
    static const std::vector<Ps2Cheat> s_empty;
    static const std::vector<Ps2Cheat> s_list = []()
    {
        std::vector<Ps2Cheat> list;
        for (const Def &d : defs())
            list.push_back(d.info);
        return list;
    }();
    return g_isAmplitude.load(std::memory_order_acquire) ? s_list : s_empty;
}

const char *ps2CheatUnavailableReason(size_t index)
{
    const uint8_t *rdram = g_rdram.load(std::memory_order_acquire);
    if (rdram == nullptr || index >= defs().size())
        return "the game is not running";
    const Def &d = defs()[index];
    if (d.info.gameplay && online(rdram))
        return "not in an online match";
    if (cellOf(rdram, d) == 0u)
        return "during a song";
    return "";
}

int ps2CheatState(size_t index)
{
    const uint8_t *rdram = g_rdram.load(std::memory_order_acquire);
    if (rdram == nullptr || index >= defs().size() || *ps2CheatUnavailableReason(index) != 0)
        return -1;
    const Def &d = defs()[index];
    const uint32_t cell = cellOf(rdram, d);
    if (d.where == Where::GfxByte)
        return rdram[cell & 0x01FFFFFFu] % static_cast<uint8_t>(d.info.states);
    return read32(rdram, cell) != 0u ? 1 : 0;
}

void ps2CheatActivate(size_t index)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending.push_back(index);
}

void ps2CheatsOnVBlank(uint8_t *rdram)
{
    if (rdram == nullptr)
        return;
    g_rdram.store(rdram, std::memory_order_release);
    if (!g_isAmplitude.load(std::memory_order_relaxed))
    {
        if (fnv1a64(rdram + kSignatureAddress, kSignatureSize) == kSignatureHash)
            g_isAmplitude.store(true, std::memory_order_release);
        else
            return;
    }
    // PS2X_CHEATS=autopilot,unlock (tests, session 28): autopilot kept on in every song, every song
    // unlocked - unattended runs through any song.
    {
        static const std::string s_test = []()
        {
            const char *value = std::getenv("PS2X_CHEATS");
            return std::string(value != nullptr ? value : "");
        }();
        if (!s_test.empty())
        {
            if (s_test.find("autopilot") != std::string::npos)
                if (const uint32_t cell = cellOf(rdram, defs()[0]); cell != 0u && read32(rdram, cell) == 0u)
                    write32(rdram, cell, 1u);
            // blur: the Blur cheat switched on once (session 29: the "red triangle" A/B).
            static bool s_blurDone = false;
            if (!s_blurDone && s_test.find("blur") != std::string::npos && cellOf(rdram, defs()[0]) != 0u)
            {
                write32(rdram, 0x43B020u + 0x64u, 1u);
                s_blurDone = true;
            }
            // pupcodes: the Power-up codes cheat on, so a scripted D-pad code fires a power-up.
            if (s_test.find("pupcodes") != std::string::npos && read32(rdram, defs()[3].address) == 0u)
                write32(rdram, defs()[3].address, 1u);
            if (s_test.find("unlock") != std::string::npos)
            {
                const uint32_t game = read32(rdram, 0x440D44u) & 0x01FFFFFFu;
                if (game != 0u && read32(rdram, game + 140u) == 0u)
                    write32(rdram, game + 140u, 1u);
                write32(rdram, 0x3B1504u, 1u);
            }
        }
    }
    std::vector<size_t> pending;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        pending.swap(g_pending);
    }
    for (const size_t index : pending)
    {
        if (index >= defs().size() || *ps2CheatUnavailableReason(index) != 0)
            continue;
        const Def &d = defs()[index];
        const uint32_t cell = cellOf(rdram, d);
        switch (d.where)
        {
        case Where::GfxByte:
        {
            uint8_t &shape = rdram[cell & 0x01FFFFFFu];
            shape = static_cast<uint8_t>((shape + 1u) % static_cast<uint32_t>(d.info.states));
            break;
        }
        case Where::UnlockSongs:
        {
            const uint32_t game = read32(rdram, 0x440D44u) & 0x01FFFFFFu;
            if (game != 0u)
                write32(rdram, game + 140u, 1u);
            write32(rdram, 0x3B1504u, 1u);
            break;
        }
        case Where::UnlockFreqs:
            write32(rdram, 0x3B1508u, 1u);
            break;
        default:
            write32(rdram, cell, read32(rdram, cell) != 0u ? 0u : 1u);
            break;
        }
    }
}
