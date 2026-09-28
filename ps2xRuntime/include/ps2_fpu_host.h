#pragma once

#include <cstdint>
#if defined(_MSC_VER) || defined(__SSE__) || defined(_M_X64)
#include <xmmintrin.h>
#define PS2X_HAVE_MXCSR 1
#endif

// ---- The EE thread's float mode (session 19, AMPLITUDE_RECOMP.md 4 #168) ---------------------
//
// The R5900 FPU rounds toward zero, flushes denormals and saturates to +-FLT_MAX instead of
// producing infinities. On x86 all three are one register: MXCSR 0xFFC0 (RZ + FTZ + DAZ, every
// exception masked) - PCSX2's default EE FPU mode. The EE thread runs guest code in that mode
// (ps2FpuApplyGuestMode, at start and every VBlank). PS2X_FPU_MXCSR=0 leaves the host default
// (round to nearest, IEEE denormals) for an A/B.
//
// Host code on the EE thread that does real maths switches back to the host's own mode with a
// Ps2HostFpuScope: the libm stubs (the UCRT's double sin/cos lose ~5 digits near multiples of pi
// under round-toward-zero - scratchpad crt_rz.cpp) and the IPU (its float IDCT stays bit-identical
// to the session-18 decoder). The VU run brackets its own round-toward-zero (ps2_vu1_core.cpp).
uint32_t ps2FpuGuestModeBits(); // RC/FTZ/DAZ bits the guest runs with (0 = host default)
void ps2FpuApplyGuestMode();    // current thread: set those bits, keep the exception masks

#if defined(PS2X_HAVE_MXCSR)
class Ps2HostFpuScope
{
public:
    Ps2HostFpuScope() : m_saved(_mm_getcsr())
    {
        // Round to nearest, no FTZ/DAZ; the exception masks stay as they are.
        _mm_setcsr(m_saved & ~0xE040u);
    }
    ~Ps2HostFpuScope() { _mm_setcsr(m_saved); }
    Ps2HostFpuScope(const Ps2HostFpuScope &) = delete;
    Ps2HostFpuScope &operator=(const Ps2HostFpuScope &) = delete;

private:
    unsigned int m_saved;
};
#else
class Ps2HostFpuScope
{
};
#endif

// ---- PS2X_FPU_EXC_CENSUS (see ps2_fpu_host.cpp) --------------------------------------------------
// Count, per guest PC, the host float exceptions (invalid / divide-by-zero / overflow; level 2 adds
// underflow and denormal) raised on the thread that arms it - the places where IEEE maths and the
// R5900 FPU disagree.
int ps2FpuCensusLevel();
void ps2FpuCensusArmCurrentThread(uint32_t (*pcGetter)());
void ps2FpuCensusDump(const char *when);
