#include "MiniTest.h"
#include "ps2_stubs.h"
#include "ps2_runtime.h"
#include "ps2x/iop/host_net.h"
#include "runtime/ps2_host_settings.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

// Session 18: SCE-RT's platform network layer on host sockets (Kernel/Stubs/NetRT.cpp), driven the
// way the game calls it - arguments in $a0-$a3/$t0-$t1, results in guest memory and $v0.
namespace
{
    void setReg(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t result(const R5900Context &ctx)
    {
        return static_cast<int32_t>(_mm_cvtsi128_si32(ctx.r[2]));
    }

    uint32_t word(const std::vector<uint8_t> &rdram, uint32_t address)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram.data() + address, sizeof(value));
        return value;
    }

    uint16_t half(const std::vector<uint8_t> &rdram, uint32_t address)
    {
        uint16_t value = 0;
        std::memcpy(&value, rdram.data() + address, sizeof(value));
        return value;
    }

    void putString(std::vector<uint8_t> &rdram, uint32_t address, const std::string &text)
    {
        std::memcpy(rdram.data() + address, text.c_str(), text.size() + 1u);
    }

    void putWord(std::vector<uint8_t> &rdram, uint32_t address, uint32_t value)
    {
        std::memcpy(rdram.data() + address, &value, sizeof(value));
    }

    void putFloat(std::vector<uint8_t> &rdram, uint32_t address, float value)
    {
        std::memcpy(rdram.data() + address, &value, sizeof(value));
    }

    float getFloat(const std::vector<uint8_t> &rdram, uint32_t address)
    {
        float value = 0.0f;
        std::memcpy(&value, rdram.data() + address, sizeof(value));
        return value;
    }

    void setGameClockMs(std::vector<uint8_t> &rdram, double ms)
    {
        const uint64_t ticks = static_cast<uint64_t>(ms * 294912.0);
        std::memcpy(rdram.data() + 0x3B2260u, &ticks, sizeof(ticks));
    }

    int32_t openUdp(std::vector<uint8_t> &rdram, R5900Context &ctx, uint32_t handleOut, uint16_t port)
    {
        const uint32_t desc = 0x2000u;
        const int32_t descriptor[2] = {1, 584};
        std::memcpy(rdram.data() + desc, descriptor, sizeof(descriptor));
        setReg(ctx, 4, handleOut);
        setReg(ctx, 5, 0u);
        setReg(ctx, 6, port);
        setReg(ctx, 7, desc);
        ps2_stubs::rtPlatNetOpen(rdram.data(), &ctx, nullptr);
        return result(ctx);
    }
}

void register_net_rt_tests()
{
    MiniTest::Case("NetRT", [](TestCase &tc)
    {
        // Session 23: a Project Amp host loads a song in a second or two, so the game's "host loaded
        // + 20 s" wait ran out while disc-speed players were still loading (they were booted and
        // started late). ps2GameHooksOnlineTiming moves the deadline the game arms, once.
        tc.Run("Amplitude host: the load wait for the other players is extended once", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            const uint32_t net = 0x500000u, sentinel = 0x501000u, host = 0x501100u, guest = 0x501200u;
            putWord(rdram, 0x3B0ACCu, net);
            putWord(rdram, net + 0xACu, 0u); // this game is player 0, the host
            putWord(rdram, net + 0x140u, sentinel);
            putWord(rdram, sentinel, host);
            putWord(rdram, host, guest);
            putWord(rdram, guest, sentinel);
            putWord(rdram, host + 0x90u, 0u);
            putWord(rdram, host + 0x98u, 3u); // loaded
            putWord(rdram, guest + 0x90u, 1u);
            putWord(rdram, guest + 0x98u, 2u); // still loading
            setGameClockMs(rdram, 100000.0);
            ps2GameHooksOnlineTiming(rdram.data(), 1u);

            putFloat(rdram, net + 0x2D0u, 1.0e30f); // sub_258008: loading started
            ps2GameHooksOnlineTiming(rdram.data(), 2u);
            t.IsTrue(getFloat(rdram, net + 0x2D0u) == 1.0e30f, "the 'loading' marker is left alone");

            putFloat(rdram, net + 0x2D0u, 120000.0f); // sub_258478: host loaded, now + 20 s
            ps2GameHooksOnlineTiming(rdram.data(), 3u);
            t.IsTrue(getFloat(rdram, net + 0x2D0u) == 180000.0f, "moved to host loaded + 80 s");

            setGameClockMs(rdram, 101000.0);
            ps2GameHooksOnlineTiming(rdram.data(), 4u);
            t.IsTrue(getFloat(rdram, net + 0x2D0u) == 180000.0f, "and only once");

            putWord(rdram, guest + 0x98u, 3u);
            putWord(rdram, net + 0x2D0u, 0u); // everyone loaded: the game clears it and sends the start
            putFloat(rdram, net + 0x144u, 102000.0f);
            ps2GameHooksOnlineTiming(rdram.data(), 5u);
            t.Equals(word(rdram, net + 0x2D0u), 0u, "a cleared wait stays cleared");

            putFloat(rdram, net + 0x2D0u, 1.0e30f); // the next song
            ps2GameHooksOnlineTiming(rdram.data(), 6u);
            setGameClockMs(rdram, 300000.0);
            putFloat(rdram, net + 0x2D0u, 320000.0f);
            ps2GameHooksOnlineTiming(rdram.data(), 7u);
            t.IsTrue(getFloat(rdram, net + 0x2D0u) == 380000.0f, "a new wait is moved again");
            putWord(rdram, 0x3B0ACCu, 0u);
            ps2GameHooksOnlineTiming(rdram.data(), 8u);
        });

        tc.Run("dotted addresses round-trip", [](TestCase &t)
        {
            uint32_t address = 0;
            t.IsTrue(ps2x::net::parseDotted("67.222.156.251", address), "a dotted address parses");
            t.Equals(ps2x::net::toDotted(address), std::string("67.222.156.251"), "and prints back");
            t.IsFalse(ps2x::net::parseDotted("amp2003-prod.pdonline.scea.com", address), "a name is not an address");
            uint32_t resolved = 0;
            t.IsTrue(ps2x::net::resolveIpv4("127.0.0.1", resolved), "a dotted name resolves to itself without DNS");
            t.Equals(ps2x::net::toDotted(resolved), std::string("127.0.0.1"), "unchanged");
        });

        tc.Run("SCE-RT UDP sockets carry a datagram over loopback", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            R5900Context ctx;
            ps2_stubs::rtPlatNetInit(rdram.data(), &ctx, nullptr);
            t.IsTrue(result(ctx) == 0 || result(ctx) == 4, "init succeeds (or was already done)");

            setReg(ctx, 4, 0u); // no handle pointer
            setReg(ctx, 7, 0x2000u);
            ps2_stubs::rtPlatNetOpen(rdram.data(), &ctx, nullptr);
            t.Equals(result(ctx), 2, "open without a handle pointer is a bad argument");

            const uint16_t portA = 47931, portB = 47932;
            t.Equals(openUdp(rdram, ctx, 0x1000u, portA), 0, "UDP socket A opens");
            t.Equals(openUdp(rdram, ctx, 0x1004u, portB), 0, "UDP socket B opens");
            const uint32_t a = word(rdram, 0x1000u), b = word(rdram, 0x1004u);
            t.IsTrue(a != 0u && b != 0u && a != b, "two distinct handles");

            putString(rdram, 0x1100u, "127.0.0.1");
            putString(rdram, 0x1200u, "hello medius");
            setReg(ctx, 4, a);
            setReg(ctx, 5, 0x1100u);
            setReg(ctx, 6, portB);
            setReg(ctx, 7, 0x1200u);
            setReg(ctx, 8, 12u);
            setReg(ctx, 9, 0x1300u);
            ps2_stubs::rtPlatNetSendTo(rdram.data(), &ctx, nullptr);
            t.Equals(result(ctx), 0, "sendto succeeds");
            t.Equals(static_cast<int>(half(rdram, 0x1300u)), 12, "all 12 bytes sent");

            uint16_t got = 0;
            for (int i = 0; i < 100 && got == 0; ++i)
            {
                setReg(ctx, 4, b);
                setReg(ctx, 5, 0x1400u);
                setReg(ctx, 6, 0x1420u);
                setReg(ctx, 7, 0x1500u);
                setReg(ctx, 8, 64u);
                setReg(ctx, 9, 0x1440u);
                ps2_stubs::rtPlatNetRecvFrom(rdram.data(), &ctx, nullptr);
                t.Equals(result(ctx), 0, "recvfrom never fails while waiting");
                got = half(rdram, 0x1440u);
                if (got == 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            t.Equals(static_cast<int>(got), 12, "the datagram arrives");
            t.IsTrue(std::memcmp(rdram.data() + 0x1500u, "hello medius", 12) == 0, "with its bytes");
            t.Equals(std::string(reinterpret_cast<const char *>(rdram.data() + 0x1400u)), std::string("127.0.0.1"),
                     "the sender's address as a dotted string");
            t.Equals(static_cast<int>(half(rdram, 0x1420u)), static_cast<int>(portA), "and its port");

            for (uint32_t handle : {a, b})
            {
                setReg(ctx, 4, handle);
                ps2_stubs::rtPlatNetClose(rdram.data(), &ctx, nullptr);
                t.Equals(result(ctx), 0, "close succeeds");
            }
            ps2_stubs::rtPlatNetTerm(rdram.data(), &ctx, nullptr);
            t.Equals(result(ctx), 0, "terminate succeeds");
            t.Equals(openUdp(rdram, ctx, 0x1000u, portA), 5, "after terminate, open reports 'not initialised'");
        });
    });

    // Session 24: the frame lock on a 240 Hz display (the user's laptop, exclusive fullscreen). The
    // display clocks report "a" refresh - one of the four in each guest frame, a different one from
    // call to call; the VBlanks must keep their slot: every frame one guest period long.
    MiniTest::Case("HostDisplay", [](TestCase &tc)
    {
        tc.Run("a 240 Hz clock reporting any of its refreshes keeps every frame 4 refreshes long", [](TestCase &t)
        {
            const int64_t refresh = 4166667, period = 4 * refresh, offset = 1000000;
            const int64_t base = 1000000000000ll; // a refresh, steady_clock ns
            int64_t previous = base + offset;
            int64_t worst = 0;
            for (int frame = 0; frame < 600; ++frame)
            {
                // The refresh the clock reports: any of the last few, as the real clock's window slides.
                const int64_t reported = base + (static_cast<int64_t>(frame) * 4 - (frame * 7 % 5)) * refresh;
                hostDisplayLockForTest(reported, period, refresh, offset);
                const int64_t next = hostDisplayLockedDeadline(previous, 16666667);
                worst = std::max<int64_t>(worst, std::llabs(next - previous - period));
                previous = next;
            }
            t.IsTrue(worst < 1000, "each VBlank one guest period after the last (worst " + std::to_string(worst) + " ns)");
            t.IsTrue(!hostDisplayClockUnsteady(), "a steady clock never trips the guard");
        });

        tc.Run("a 60 Hz clock: VBlanks drift onto the refresh grid a little at a time", [](TestCase &t)
        {
            const int64_t refresh = 16683333, offset = 1000000;
            const int64_t base = 2000000000000ll;
            hostDisplayLockForTest(base, refresh, refresh, offset);
            // Off the grid by 3 ms: the first VBlank moves onto it (one correction), then stays.
            int64_t previous = base + offset + 3000000;
            previous = hostDisplayLockedDeadline(previous, 16666667);
            t.Equals(static_cast<long long>((previous - base - offset) % refresh), 0ll, "snapped onto a refresh + offset");
            for (int i = 0; i < 100; ++i)
            {
                const int64_t next = hostDisplayLockedDeadline(previous, 16666667);
                t.Equals(static_cast<long long>(next - previous), static_cast<long long>(refresh), "one refresh per frame");
                previous = next;
            }
            t.IsTrue(!hostDisplayClockUnsteady(), "one correction is not unsteady");
        });

        tc.Run("a clock that keeps jumping under the lock stands it down", [](TestCase &t)
        {
            const int64_t refresh = 4166667, period = 4 * refresh, offset = 1000000;
            const int64_t base = 3000000000000ll;
            hostDisplayLockForTest(base, period, refresh, offset);
            int64_t previous = base + offset;
            // A "vblank" that follows the game's own frames (a VRR panel re-phasing its tick): the grid
            // swings 1.8 ms back and forth; each VBlank is moved by more than 1 ms.
            const int64_t shifts[] = {1600000, -200000, 1600000, -200000};
            for (int i = 0; i < 3; ++i)
            {
                hostDisplayLockForTest(base + shifts[i], period, refresh, offset, false);
                previous = hostDisplayLockedDeadline(previous, 16666667);
                t.IsTrue(!hostDisplayClockUnsteady(), "three moves: still locked");
            }
            hostDisplayLockForTest(base + shifts[3], period, refresh, offset, false);
            const int64_t candidate = previous + period;
            t.Equals(static_cast<long long>(hostDisplayLockedDeadline(previous, 16666667)), static_cast<long long>(candidate),
                     "the fourth: this VBlank stays on the game's own rhythm");
            t.IsTrue(hostDisplayClockUnsteady(), "four moves over 1 ms within 2 s: the lock stands down");
            hostDisplayLockForTest(0, 0, 0, 1000000); // unlocked, guard cleared
            t.IsTrue(!hostDisplayClockUnsteady(), "cleared");
        });
    });

    // Session 24: with skip intro on, the boot's logo screens become the game's own "blank" screen.
    MiniTest::Case("IntroSkip", [](TestCase &tc)
    {
        tc.Run("sub_20D718's screen name: the logos become blank only with skip intro on", [](TestCase &t)
        {
            std::vector<uint8_t> rdram(PS2_RAM_SIZE, 0);
            putString(rdram, 0x3E6018u, "blank");
            putString(rdram, 0x100000u, "sony_pres");
            putString(rdram, 0x100020u, "hmx_logo");
            putString(rdram, 0x100040u, "title");
            R5900Context ctx;
            HostSettings &hs = hostSettings();
            const bool saved = hs.skipIntroMovie;

            hs.skipIntroMovie = false;
            setReg(ctx, 5, 0x100000u);
            ps2GameScreenRedirect(rdram.data(), &ctx);
            t.Equals(static_cast<uint32_t>(_mm_cvtsi128_si32(ctx.r[5])), 0x100000u, "off: the Sony logo stays");

            hs.skipIntroMovie = true;
            ps2GameScreenRedirect(rdram.data(), &ctx);
            t.Equals(static_cast<uint32_t>(_mm_cvtsi128_si32(ctx.r[5])), 0x3E6018u, "on: the Sony logo becomes blank");
            setReg(ctx, 5, 0x100020u);
            ps2GameScreenRedirect(rdram.data(), &ctx);
            t.Equals(static_cast<uint32_t>(_mm_cvtsi128_si32(ctx.r[5])), 0x3E6018u, "and the Harmonix logo");
            setReg(ctx, 5, 0x100040u);
            ps2GameScreenRedirect(rdram.data(), &ctx);
            t.Equals(static_cast<uint32_t>(_mm_cvtsi128_si32(ctx.r[5])), 0x100040u, "other screens are untouched");
            hs.skipIntroMovie = saved;
        });
    });

    // Session 29: "Fill screen - wider view" (the default) follows any window wider than 4:3 and
    // keeps 4:3 for narrower ones; "stretched" follows every shape.
    MiniTest::Case("FillScreen", [](TestCase &tc)
    {
        tc.Run("the displayed aspect for each choice", [](TestCase &t)
        {
            const HostSettings defaults{};
            t.IsTrue(defaults.aspect == HostSettings::Aspect::Stretch && defaults.widescreenCamera,
                     "new settings start at Fill screen - wider view");
            HostSettings &hs = hostSettings();
            const HostSettings::Aspect savedAspect = hs.aspect;
            const bool savedCamera = hs.widescreenCamera;
            auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };

            hs.aspect = HostSettings::Aspect::Stretch;
            hs.widescreenCamera = true;
            t.IsTrue(near(hostDisplayAspect(3840, 1600), 2.4f), "ultrawide 21:9 fills");
            t.IsTrue(near(hostDisplayAspect(1920, 1200), 1.6f), "16:10 fills");
            t.IsTrue(near(hostDisplayAspect(1280, 1024), 4.0f / 3.0f), "5:4 keeps the whole 4:3 picture");
            t.IsTrue(near(hostDisplayAspect(768, 1024), 4.0f / 3.0f), "portrait keeps the whole 4:3 picture");
            t.IsTrue(near(hostDisplayAspect(0, 0), 4.0f / 3.0f), "a minimised window: 4:3");

            hs.widescreenCamera = false;
            t.IsTrue(near(hostDisplayAspect(1000, 1000), 1.0f), "stretched follows any shape");
            hs.aspect = HostSettings::Aspect::Widescreen;
            t.IsTrue(near(hostDisplayAspect(3840, 1600), 16.0f / 9.0f), "16:9 stays 16:9");

            hs.aspect = savedAspect;
            hs.widescreenCamera = savedCamera;
        });
    });
}
