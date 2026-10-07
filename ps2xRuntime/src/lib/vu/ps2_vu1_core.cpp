#include "runtime/ps2_vu1.h"
#include "runtime/ps2_gfx_census.h" // TEMP diag
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "ps2_vu1_recomp.h"

#include <algorithm>
#include <atomic>
#include <cfenv>
#include <iostream>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <ps2_log.h>
#include <type_traits>

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    // ---- FMAC flag fast path ---------------------------------------------------------
    // Every FMAC recomputed its result a second time in long double, per lane, plus a third
    // time for the product of a multiply-add - about eight redundant evaluations and eight
    // instruction decodes per instruction, and the VU1 interpreter runs ~2.6M instructions a
    // frame. The exact value can only change the answer when it is zero, above FLT_MAX or
    // below FLT_MIN; a float result well inside the normal range cannot have come from one of
    // those, so the exact pass would only reproduce the sign.
    //
    // Why [2, 0xFD] is safe for a faithfully rounded result:
    //   * exact == 0 implies the float result is 0 as well - for add/sub/madd/msub over float
    //     inputs a vanishing sum means the product was exactly representable - and 0 has
    //     biased exponent 0, outside the range.
    //   * |exact| > FLT_MAX rounds to FLT_MAX (0xFE) or infinity (0xFF), outside.
    //   * 0 < |exact| < FLT_MIN rounds to a denormal or zero (0), or up to FLT_MIN (1), outside.
    // So [2, 0xFD] is more than one rounding step from every boundary.
    inline bool fmacFlagsAreSignOnly(float value, uint8_t &signFlag)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &value, sizeof(bits));
        signFlag = static_cast<uint8_t>((bits >> 30) & 0x2u);
        const uint32_t exponent = (bits >> 23) & 0xFFu;
        return (exponent - 2u) <= (0xFDu - 2u);
    }

    // PS2X_VU_FLAG_EXACT=1 restores the pre-optimisation behaviour;
    // PS2X_VU_FLAG_VERIFY=1 takes the fast path but also runs the exact one and reports any
    // disagreement, which is how the bounds above were checked.
    // Read once at start-up, never again: a function-local static would cost a guard-variable
    // check on every call, and these are consulted once per FMAC lane.
    const bool g_vuFlagExactOnly = []()
    {
        const char *value = std::getenv("PS2X_VU_FLAG_EXACT");
        return value != nullptr && *value != 0 && *value != '0';
    }();

    inline bool vuFlagExactOnly()
    {
        return g_vuFlagExactOnly;
    }

    const bool g_vuFlagVerify = []()
    {
        const char *value = std::getenv("PS2X_VU_FLAG_VERIFY");
        return value != nullptr && *value != 0 && *value != '0';
    }();

    inline bool vuFlagVerifyEnabled()
    {
        return g_vuFlagVerify;
    }

    std::atomic<uint64_t> g_vuFlagFast{0u};
    std::atomic<uint64_t> g_vuFlagExact{0u};
    std::atomic<uint64_t> g_vuFlagMismatch{0u};

    inline void noteVuFlagFast()
    {
        if (!vuFlagVerifyEnabled())
            return;
        const uint64_t seen = g_vuFlagFast.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if ((seen % 50000000ull) == 0ull)
        {
            std::cerr << "[vuflag] fast=" << seen
                      << " exact=" << g_vuFlagExact.load(std::memory_order_relaxed)
                      << " mismatches=" << g_vuFlagMismatch.load(std::memory_order_relaxed)
                      << std::endl;
        }
    }

    inline void noteVuFlagExact()
    {
        if (vuFlagVerifyEnabled())
            g_vuFlagExact.fetch_add(1u, std::memory_order_relaxed);
    }

    // PS2X_VU_STICKY_VERIFY=1: calculateFmacProductSticky's operand gathering was hoisted out of
    // its per-lane loop, and NEITHER existing verify mode can see that change - the recompiler's
    // verify runs both paths through the same function, and the flag verify checks the result's
    // classification rather than the product's operands. This one compares the hoisted operands
    // against the original per-lane selection, lane by lane.
    const bool g_vuFmacVerify = []()
    {
        const char *value = std::getenv("PS2X_VU_FMAC_VERIFY");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    std::atomic<uint64_t> g_vuFmacChecked{0u};
    std::atomic<uint64_t> g_vuFmacMismatch{0u};

    // `dest` numbers its lanes 1<<(3-component); SSE2's movemask numbers them 1<<component. This
    // is that nibble reversed, so the two can be compared without a loop.
    constexpr uint8_t kDestToLaneMask[16] = {
        0x0u, 0x8u, 0x4u, 0xCu, 0x2u, 0xAu, 0x6u, 0xEu,
        0x1u, 0x9u, 0x5u, 0xDu, 0x3u, 0xBu, 0x7u, 0xFu,
    };

    // updateFmacFlags scatters four result flags into MAC's Z/S/U/O nibbles, which it did with
    // four conditional branches per lane - sixteen for one instruction. The scatter is a pure
    // function of (component, flags & 0xF), and both are tiny, so it is a table.
    struct MacScatterTable
    {
        uint16_t value[4][16];
        constexpr MacScatterTable() : value()
        {
            for (int component = 0; component < 4; ++component)
            {
                const uint16_t lane = static_cast<uint16_t>(1u << (3 - component));
                for (int flags = 0; flags < 16; ++flags)
                {
                    uint16_t bits = 0u;
                    if (flags & 0x1)
                        bits |= lane;
                    if (flags & 0x2)
                        bits |= static_cast<uint16_t>(lane << 4);
                    if (flags & 0x4)
                        bits |= static_cast<uint16_t>(lane << 8);
                    if (flags & 0x8)
                        bits |= static_cast<uint16_t>(lane << 12);
                    value[component][flags] = bits;
                }
            }
        }
    };
    constexpr MacScatterTable kMacScatter{};
}

namespace
{
    // PS2X_VU_TIME=1: wall clock spent inside VU1 microprogram execution, reported against the
    // window it was spent in. The raster-thread sweep gives the producer/rasteriser split; this
    // gives the VU1 share of the producer, which is the part no profile so far has pinned down.
    const bool g_vuTimeEnabled = []()
    {
        const char *value = std::getenv("PS2X_VU_TIME");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    std::chrono::steady_clock::duration g_vuBusy{};
    // Time inside run() that belongs to the rasteriser, not to VU1: XGKICK hands its packet to the
    // GIF arbiter, which submits primitives, which can block on the raster pool.
    std::chrono::steady_clock::duration g_vuSubmitBusy{};
    // VU0 runs through the same run(), and there are nearly as many of its tiny programs as there
    // are VU1 ones, so they are kept apart - lumping them together is how a measurement of "VU1"
    // quietly becomes a measurement of both.
    std::chrono::steady_clock::duration g_vu0Busy{};
    uint64_t g_vu0Runs = 0;
    std::chrono::steady_clock::time_point g_vuWindowStart = std::chrono::steady_clock::now();
    uint64_t g_vuTimedRuns = 0;
    uint64_t g_vuTimedPairs = 0;

    void noteVuTime(std::chrono::steady_clock::duration spent, uint64_t pairs, bool isVu1)
    {
        if (!isVu1)
        {
            g_vu0Busy += spent;
            ++g_vu0Runs;
            return;
        }
        g_vuBusy += spent;
        ++g_vuTimedRuns;
        g_vuTimedPairs += pairs;
        const auto now = std::chrono::steady_clock::now();
        const auto window = now - g_vuWindowStart;
        if (window < std::chrono::seconds(2))
            return;
        const double windowMs = std::chrono::duration<double, std::milli>(window).count();
        const double treeMs = std::chrono::duration<double, std::milli>(g_vuBusy).count();
        const double submitMs = std::chrono::duration<double, std::milli>(g_vuSubmitBusy).count();
        const double vuMs = treeMs - submitMs;
        const double nsPerPair = g_vuTimedPairs != 0u
                                     ? (vuMs * 1.0e6) / static_cast<double>(g_vuTimedPairs)
                                     : 0.0;
        const double vu0Ms = std::chrono::duration<double, std::milli>(g_vu0Busy).count();
        std::fprintf(stderr,
                     "[vutime] vu1=%.0fms gifsubmit=%.0fms vu0=%.0fms of %.0fms wall"
                     " (vu1 %.1f%%, submit %.1f%%, vu0 %.1f%%)"
                     " vu1runs=%llu pairs=%llu %.1fns/pair vu0runs=%llu\n",
                     vuMs, submitMs, vu0Ms, windowMs,
                     100.0 * vuMs / windowMs, 100.0 * submitMs / windowMs,
                     100.0 * vu0Ms / windowMs,
                     (unsigned long long)g_vuTimedRuns, (unsigned long long)g_vuTimedPairs,
                     nsPerPair, (unsigned long long)g_vu0Runs);
        g_vuBusy = {};
        g_vuSubmitBusy = {};
        g_vu0Busy = {};
        g_vu0Runs = 0;
        g_vuTimedRuns = 0;
        g_vuTimedPairs = 0;
        g_vuWindowStart = now;
    }
}


void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

namespace
{
    // Index of the lowest set bit; the caller has already checked that mask is non-zero.
    inline uint32_t lowestSetBit(uint32_t mask)
    {
        uint32_t index = 0;
        while ((mask & 1u) == 0u)
        {
            mask >>= 1;
            ++index;
        }
        return index;
    }
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

namespace
{
    // `x = {}` on these std::arrays of structs built a value-initialised temporary element by
    // element and copied it over (__builtin_array_init_helper): resetScheduler was 2% of the EE
    // thread, twice per VCALLMS (session 18). Every member's default is all-zero bits, so a
    // memset is the same state.
    template <typename T>
    inline void zeroFill(T &value)
    {
        static_assert(std::is_trivially_copyable_v<T>, "zeroFill needs a trivially copyable type");
        std::memset(&value, 0, sizeof(value));
    }
}

void VU1Interpreter::resetScheduler()
{
    zeroFill(m_flagPipeline);
    m_flagValid = 0u;
    zeroFill(m_fdiv);
    zeroFill(m_efu);
    zeroFill(m_storePipeline);
    zeroFill(m_vfWritePipeline);
    zeroFill(m_viWritePipeline);
    zeroFill(m_accWritePipeline);
    // Same reason as startXgkick(): do not zero the 64 KB packet buffer.
    m_xgkick.sourceAddress = 0u;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.issueCycle = 0u;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    zeroFill(m_vfReady);
    zeroFill(m_viReady);
    zeroFill(m_accReady);
    zeroFill(m_vfLatestWrite);
    zeroFill(m_viLatestWrite);
    zeroFill(m_accLatestWrite);
    m_pipelineReadyMin = kNoPipelineWork;
    m_pipelineLive = 0;
    m_nextWriteSequence = 0;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    // The overwhelmingly common case is that every lane `dest` selects holds an ordinary float, in
    // which case its flags are just its sign and the value is left alone - that is exactly what
    // `fmacFlagsAreSignOnly`'s [2, 0xFD] exponent window means. The loop below already reached that
    // case, but through four iterations of load/shift/mask/compare with a branch each. SSE2 answers
    // it for all four lanes at once, and when every selected lane qualifies the signs come out of
    // one movemask.
    //
    // Only taken when neither PS2X_VU_FLAG_EXACT nor PS2X_VU_FLAG_VERIFY is set - with verify on,
    // the loop's per-lane exact cross-check has to run, and `noteVuFlagFast` is a no-op otherwise,
    // so the counters cannot drift. PS2X_VU_FMAC_VERIFY checks THIS path against the scalar
    // predicate, because PS2X_VU_FLAG_VERIFY cannot: it disables the path it would be checking.
    if (!vuFlagExactOnly() && !vuFlagVerifyEnabled())
    {
        const __m128i bits = _mm_loadu_si128(reinterpret_cast<const __m128i *>(result));
        const __m128i exponent = _mm_and_si128(_mm_srli_epi32(bits, 23), _mm_set1_epi32(0xFF));
        const __m128i ordinary = _mm_and_si128(_mm_cmpgt_epi32(exponent, _mm_set1_epi32(1)),
                                               _mm_cmplt_epi32(exponent, _mm_set1_epi32(0xFE)));
        const int ordinaryMask = _mm_movemask_ps(_mm_castsi128_ps(ordinary));
        const int destLanes = kDestToLaneMask[dest & 0xFu];
        if ((destLanes & ~ordinaryMask) == 0)
        {
            const int signMask = _mm_movemask_ps(_mm_castsi128_ps(bits));
            for (uint32_t component = 0; component < 4u; ++component)
            {
                laneFlags[component] = ((destLanes >> component) & 1)
                                           ? static_cast<uint8_t>(((signMask >> component) & 1) << 1)
                                           : 0u;
            }

            if (g_vuFmacVerify)
            {
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    uint8_t referenceSign = 0u;
                    const bool referenceOrdinary = fmacFlagsAreSignOnly(result[component], referenceSign);
                    const bool selected = ((destLanes >> component) & 1) != 0;
                    const uint8_t expected = selected ? referenceSign : 0u;
                    g_vuFmacChecked.fetch_add(1u, std::memory_order_relaxed);
                    if (laneFlags[component] != expected || (selected && !referenceOrdinary))
                    {
                        const uint64_t seen = g_vuFmacMismatch.fetch_add(1u, std::memory_order_relaxed);
                        if (seen < 20u)
                        {
                            std::fprintf(stderr,
                                         "[vufmac] normalizeFmacResult lane=%u dest=0x%X fast=0x%02X"
                                         " expected=0x%02X ordinary=%d\n",
                                         component, unsigned(dest), unsigned(laneFlags[component]),
                                         unsigned(expected), int(referenceOrdinary));
                        }
                    }
                }
            }
            return;
        }
    }

    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        uint8_t signFlag = 0u;
        if (!vuFlagExactOnly() && fmacFlagsAreSignOnly(result[component], signFlag))
        {
            noteVuFlagFast();
            if (vuFlagVerifyEnabled())
            {
                long double checkExact = 0.0L;
                float checkValue = result[component];
                if (calculateFmacExactResult(component, checkExact))
                {
                    const uint8_t reference = normalizeFmacExactResult(checkValue, checkExact);
                    if (reference != signFlag || checkValue != result[component])
                    {
                        if (g_vuFlagMismatch.fetch_add(1u, std::memory_order_relaxed) < 20u)
                        {
                            std::cerr << "[vuflag-mismatch] upper=0x" << std::hex
                                      << m_currentUpperInstruction << std::dec
                                      << " lane=" << component
                                      << " fast=0x" << std::hex << unsigned(signFlag)
                                      << " exact=0x" << unsigned(reference) << std::dec
                                      << " value=" << result[component]
                                      << " exactValue=" << checkValue << std::endl;
                        }
                    }
                }
            }
            laneFlags[component] = signFlag;
            continue;
        }

        noteVuFlagExact();
        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    // Which register each operand comes from is a property of the OPCODE, not of the lane, and on
    // three of the five paths - the two broadcast families and the Q and I families - `right` is
    // the SAME value in all four lanes. The per-lane version below used to walk this chain once
    // per lane and call the scalar `normalizeOperand` twice per lane: up to eight normalisations
    // and four walks for one FMAC, where two quadword normalisations and one walk will do.
    // `normalizeOperandQuad` is the SSE2 rule of #67 and costs about what one scalar call did.
    //
    // Normalising all four lanes and then using only the ones `dest` selects is free of
    // consequence - the rule is per-lane, so a lane's value does not depend on its neighbours -
    // and the classification loop below is unchanged, so the flag semantics cannot have drifted.
    static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
    static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
    float leftLane[4];
    float rightLane[4];
    if (op == 0x2Eu) // OPMSUB crosses the lanes on both sides
    {
        float vs[4];
        float vt[4];
        normalizeOperandQuad(m_state.vf[fs], vs);
        normalizeOperandQuad(m_state.vf[ft], vt);
        for (uint32_t lane = 0; lane < 4u; ++lane)
        {
            leftLane[lane] = vs[crossLeft[lane]];
            rightLane[lane] = vt[crossRight[lane]];
        }
    }
    else
    {
        normalizeOperandQuad(m_state.vf[fs], leftLane);
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            float vt[4];
            normalizeOperandQuad(m_state.vf[ft], vt);
            const float broadcastValue = vt[(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u];
            rightLane[0] = rightLane[1] = rightLane[2] = rightLane[3] = broadcastValue;
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            const float scalar = normalizeOperand(m_state.q);
            rightLane[0] = rightLane[1] = rightLane[2] = rightLane[3] = scalar;
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            const float scalar = normalizeOperand(m_state.i);
            rightLane[0] = rightLane[1] = rightLane[2] = rightLane[3] = scalar;
        }
        else
        {
            normalizeOperandQuad(m_state.vf[ft], rightLane);
        }
    }

    // Same trick as #104, now that #103 has left the operands in two plain arrays: multiply all
    // four lanes at once and ask the [2, 0xFD] exponent question of all four together.
    bool fastAnswered = false;
    uint32_t fastSticky = 0u;
    if (!vuFlagExactOnly() && !vuFlagVerifyEnabled())
    {
        const __m128 products = _mm_mul_ps(_mm_loadu_ps(leftLane), _mm_loadu_ps(rightLane));
        const __m128i bits = _mm_castps_si128(products);
        const __m128i exponent = _mm_and_si128(_mm_srli_epi32(bits, 23), _mm_set1_epi32(0xFF));
        const __m128i ordinary = _mm_and_si128(_mm_cmpgt_epi32(exponent, _mm_set1_epi32(1)),
                                               _mm_cmplt_epi32(exponent, _mm_set1_epi32(0xFE)));
        const int destLanes = kDestToLaneMask[dest & 0xFu];
        if ((destLanes & ~_mm_movemask_ps(_mm_castsi128_ps(ordinary))) == 0)
        {
            fastSticky = (_mm_movemask_ps(products) & destLanes) != 0 ? 0x2u : 0x0u;
            if (!g_vuFmacVerify)
                return fastSticky;
            fastAnswered = true; // run the loop anyway and compare at the end
        }
    }

    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        const float left = leftLane[component];
        const float right = rightLane[component];

        if (g_vuFmacVerify)
        {
            // The pre-hoist selection, verbatim, for this lane only.
            const uint8_t refLeftComponent =
                op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
            const float refLeft = normalizeOperand(m_state.vf[fs][refLeftComponent]);
            float refRight = 0.0f;
            if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
                refRight = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
            else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
                refRight = normalizeOperand(m_state.q);
            else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
                refRight = normalizeOperand(m_state.i);
            else if (op == 0x2Eu)
                refRight = normalizeOperand(m_state.vf[ft][crossRight[component]]);
            else
                refRight = normalizeOperand(m_state.vf[ft][component]);

            g_vuFmacChecked.fetch_add(1u, std::memory_order_relaxed);
            uint32_t a = 0u, b = 0u, c = 0u, d = 0u;
            std::memcpy(&a, &left, 4);
            std::memcpy(&b, &refLeft, 4);
            std::memcpy(&c, &right, 4);
            std::memcpy(&d, &refRight, 4);
            if (a != b || c != d)
            {
                const uint64_t seen = g_vuFmacMismatch.fetch_add(1u, std::memory_order_relaxed);
                if (seen < 20u)
                {
                    std::fprintf(stderr,
                                 "[vufmac] upper=0x%08X op=0x%02X special=0x%02X lane=%u"
                                 " left=0x%08X ref=0x%08X right=0x%08X ref=0x%08X\n",
                                 m_currentUpperInstruction, unsigned(op), unsigned(special),
                                 component, a, b, c, d);
                }
            }
            const uint64_t total = g_vuFmacChecked.load(std::memory_order_relaxed);
            if ((total % 20000000ull) == 0ull)
            {
                std::fprintf(stderr, "[vufmac] checked=%llu mismatched=%llu\n",
                             (unsigned long long)total,
                             (unsigned long long)g_vuFmacMismatch.load(std::memory_order_relaxed));
            }
        }

        float product = left * right;
        uint8_t productFlags = 0u;
        uint8_t productSign = 0u;
        if (!vuFlagExactOnly() && fmacFlagsAreSignOnly(product, productSign))
        {
            noteVuFlagFast();
            productFlags = productSign;
        }
        else
        {
            noteVuFlagExact();
            const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
            productFlags = normalizeFmacExactResult(product, exactProduct);
        }
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }

    if (fastAnswered && fastSticky != extraSticky)
    {
        const uint64_t seen = g_vuFmacMismatch.fetch_add(1u, std::memory_order_relaxed);
        if (seen < 20u)
        {
            std::fprintf(stderr,
                         "[vufmac] productSticky upper=0x%08X dest=0x%X fast=0x%X loop=0x%X\n",
                         m_currentUpperInstruction, unsigned(dest), fastSticky, extraSticky);
        }
    }
    if (fastAnswered)
        g_vuFmacChecked.fetch_add(1u, std::memory_order_relaxed);
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        // Four conditional branches per lane replaced by one load.
        (void)lane;
        const uint32_t flags = laneFlags[component];
        mac |= kMacScatter.value[component][flags & 0xFu];
        status |= flags;
    }

    if (m_rcImmediateFlags)
    {
        // A recompiled program only asks for this where it has proved no reader can run inside the
        // four-cycle window, so landing now and landing then are the same thing. Mirrors the
        // writesMac/writesStatus arms of commitReadyPipelines().
        m_state.mac = mac;
        const uint32_t current = status & 0xFu;
        m_state.status = (m_state.status & 0xFF0u) | current | ((current | extraSticky) << 6);
        return;
    }

    const uint32_t freeSlot = firstFreeFlagSlot();
    if (freeSlot >= kMaxFlagEntries)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    FlagPipelineEntry *entry = &m_flagPipeline[freeSlot];

    *entry = {};
    m_flagValid |= static_cast<uint8_t>(1u << freeSlot);
    entry->valid = true;
    entry->issueCycle = m_cycle;
    entry->readyCycle = m_cycle + kFmacLatency;
    notePipelineReady(entry->readyCycle);
    entry->mac = mac;
    entry->status = status;
    entry->extraSticky = extraSticky;
    entry->writesMac = true;
    entry->writesStatus = true;
    m_pipelineLive |= kPipeFlag;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    applyDestAcc(result, dest);
}

namespace
{
    // VU1RecompAccess::fmacSlow reports flags in SSE lane order (lane x = bit 0 of each nibble),
    // which is what the native code's locals hold; kMacScatter above is the VU1State layout.
    constexpr uint32_t sseScatter(uint32_t component, uint32_t flags)
    {
        return ((flags & 1u) ? (1u << component) : 0u) | ((flags & 2u) ? (0x10u << component) : 0u) |
               ((flags & 4u) ? (0x100u << component) : 0u) | ((flags & 8u) ? (0x1000u << component) : 0u);
    }
}

// The per-lane loops of normalizeFmacResult and calculateFmacProductSticky, for a native FMAC whose
// fast-path test failed. Same predicates, same long-double expressions over the same normalised
// operands (the native code passes the operands it actually read, `t` already broadcast), and the
// same normalizeFmacExactResult - so value and flags are the interpreter's by construction, and
// PS2X_VU_RECOMP_VERIFY compares them anyway.
__m128 VU1RecompAccess::fmacSlow(const VU1Interpreter &vu, uint32_t kind, __m128 acc, __m128 s, __m128 t,
                                 __m128 r, uint32_t dest, uint32_t &mac, uint32_t &productMac)
{
    float av[4], sv[4], tv[4], rv[4];
    _mm_storeu_ps(av, acc);
    _mm_storeu_ps(sv, s);
    _mm_storeu_ps(tv, t);
    _mm_storeu_ps(rv, r);
    ++g_vuNativeFmacSlow; // TEMP diag
    const bool productSum = kind == kVuFmacMadd || kind == kVuFmacMsub;
    mac = 0u;
    productMac = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        uint8_t flags = 0u;
        if (!fmacFlagsAreSignOnly(rv[component], flags))
        {
            const long double left = static_cast<long double>(sv[component]);
            const long double right = static_cast<long double>(tv[component]);
            long double exact = 0.0L;
            switch (kind)
            {
            case kVuFmacAdd:
                exact = left + right;
                break;
            case kVuFmacSub:
                exact = left - right;
                break;
            case kVuFmacMul:
                exact = left * right;
                break;
            case kVuFmacMadd:
                exact = static_cast<long double>(av[component]) + left * right;
                break;
            default:
                exact = static_cast<long double>(av[component]) - left * right;
                break;
            }
            flags = vu.normalizeFmacExactResult(rv[component], exact);
        }
        mac |= sseScatter(component, flags);

        if (productSum)
        {
            float product = sv[component] * tv[component];
            uint8_t productFlags = 0u;
            if (!fmacFlagsAreSignOnly(product, productFlags))
            {
                const long double exactProduct =
                    static_cast<long double>(sv[component]) * static_cast<long double>(tv[component]);
                productFlags = vu.normalizeFmacExactResult(product, exactProduct);
            }
            productMac |= sseScatter(component, productFlags & 0xFu);
        }
    }
    return _mm_loadu_ps(rv);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    if (m_rcImmediateFlags)
    {
        m_state.status = (m_state.status & 0x03Fu) | (static_cast<uint32_t>(immediate) & 0xFC0u);
        return;
    }
    for (uint8_t live = m_flagValid; live != 0u; live &= static_cast<uint8_t>(live - 1u))
    {
        FlagPipelineEntry &entry = m_flagPipeline[lowestFlagSlot(live)];
        if (entry.issueCycle == m_cycle)
            entry.writesStatus = false;
    }

    const uint32_t slot = firstFreeFlagSlot();
    if (slot < kMaxFlagEntries)
    {
        FlagPipelineEntry &entry = m_flagPipeline[slot];
        entry = {};
        m_flagValid |= static_cast<uint8_t>(1u << slot);
        entry.valid = true;
        entry.issueCycle = m_cycle;
        entry.readyCycle = m_cycle + kFmacLatency;
        notePipelineReady(entry.readyCycle);
        entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
        entry.writesSticky = true;
        m_pipelineLive |= kPipeFlag;
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFEu);
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    if (m_rcImmediateFlags)
    {
        m_state.clip = m_workingClip;
        return;
    }
    const uint32_t slot = firstFreeFlagSlot();
    if (slot < kMaxFlagEntries)
    {
        FlagPipelineEntry &entry = m_flagPipeline[slot];
        entry = {};
        m_flagValid |= static_cast<uint8_t>(1u << slot);
        entry.valid = true;
        entry.issueCycle = m_cycle;
        entry.readyCycle = m_cycle + kFmacLatency;
        notePipelineReady(entry.readyCycle);
        entry.clip = m_workingClip;
        entry.writesClip = true;
        m_pipelineLive |= kPipeFlag;
        return;
    }
    reportReservedInstruction(true, 0xFFFFFFFDu);
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    if (m_rcImmediateFlags)
    {
        m_state.clip = m_workingClip;
        return;
    }
    for (uint8_t live = m_flagValid; live != 0u; live &= static_cast<uint8_t>(live - 1u))
    {
        FlagPipelineEntry &entry = m_flagPipeline[lowestFlagSlot(live)];
        if (entry.issueCycle == m_cycle)
            entry.writesClip = false;
    }
    const uint32_t slot = firstFreeFlagSlot();
    if (slot < kMaxFlagEntries)
    {
        FlagPipelineEntry &entry = m_flagPipeline[slot];
        entry = {};
        m_flagValid |= static_cast<uint8_t>(1u << slot);
        entry.valid = true;
        entry.issueCycle = m_cycle;
        entry.readyCycle = m_cycle + kFmacLatency;
        notePipelineReady(entry.readyCycle);
        entry.clip = m_workingClip;
        entry.writesClip = true;
        m_pipelineLive |= kPipeFlag;
        return;
    }
    reportReservedInstruction(false, 0xFFFFFFFAu);
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    notePipelineReady(m_fdiv.readyCycle);
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
    m_pipelineLive |= kPipeFdiv;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
        {
            entry.valid = true;
            entry.readyCycle = m_cycle + latency;
            notePipelineReady(entry.readyCycle);
            entry.value = value;
            // EFU throughput is one cycle shorter than result visibility.
            m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
            m_pipelineLive |= kPipeEfu;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF9u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid)
        {
            store.valid = true;
            store.readyCycle = m_cycle + 1u;
            notePipelineReady(store.readyCycle);
            store.address = address;
            store.laneMask = laneMask;
            std::copy(words, words + 4, store.words.begin());
            m_pipelineLive |= kPipeStore;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFFCu);
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineReady(write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_vfLatestWrite[reg][component] = write.sequence;
            }
            m_pipelineLive |= kPipeVf;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF7u);
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineReady(write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.reg = reg;
            write.value = value;
            m_viLatestWrite[reg] = write.sequence;
            m_pipelineLive |= kPipeVi;
            return;
        }
    }
    reportReservedInstruction(false, 0xFFFFFFF6u);
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid)
        {
            write = {};
            write.valid = true;
            write.readyCycle = m_cycle + latency;
            notePipelineReady(write.readyCycle);
            write.sequence = ++m_nextWriteSequence;
            write.laneMask = laneMask;
            std::copy(value, value + 4, write.value.begin());
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((laneMask & laneForComponent(component)) != 0u)
                    m_accLatestWrite[component] = write.sequence;
            }
            m_pipelineLive |= kPipeAcc;
            return;
        }
    }
    reportReservedInstruction(true, 0xFFFFFFF5u);
}

namespace
{
    // commitReadyPipelines() calls this once per VU instruction, ahead of its early-out, so the
    // guard check on a function-local static was showing up in profiles by name.
    const bool g_vuVerify = []()
    {
        const char *value = std::getenv("PS2X_VU_VERIFY");
        return value != nullptr && *value != '0' && *value != 0;
    }();

    bool vuVerifyEnabled()
    {
        return g_vuVerify;
    }
}

// The slow answer m_pipelineLive replaces; PS2X_VU_VERIFY=1 compares the two, because a missed
// `m_pipelineLive |=` in a queue function would make a pending write silently never land.
uint8_t VU1Interpreter::scanPipelineLive() const
{
    uint8_t live = 0;
    for (const FlagPipelineEntry &entry : m_flagPipeline)
        if (entry.valid)
            live |= kPipeFlag;
    if (m_fdiv.valid)
        live |= kPipeFdiv;
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            live |= kPipeEfu;
    for (const PendingStore &store : m_storePipeline)
        if (store.valid)
            live |= kPipeStore;
    for (const PendingVfWrite &write : m_vfWritePipeline)
        if (write.valid)
            live |= kPipeVf;
    for (const PendingViWrite &write : m_viWritePipeline)
        if (write.valid)
            live |= kPipeVi;
    for (const PendingAccWrite &write : m_accWritePipeline)
        if (write.valid)
            live |= kPipeAcc;
    return live;
}

uint64_t VU1Interpreter::earliestPipelineReadyCycle() const
{
    uint64_t earliest = kNoPipelineWork;
    auto note = [&earliest](uint64_t cycle)
    {
        if (cycle < earliest)
            earliest = cycle;
    };
    for (const FlagPipelineEntry &entry : m_flagPipeline)
        if (entry.valid)
            note(entry.readyCycle);
    if (m_fdiv.valid)
        note(m_fdiv.readyCycle);
    for (const ScalarPipelineEntry &entry : m_efu)
        if (entry.valid)
            note(entry.readyCycle);
    for (const PendingStore &store : m_storePipeline)
        if (store.valid)
            note(store.readyCycle);
    for (const PendingVfWrite &write : m_vfWritePipeline)
        if (write.valid)
            note(write.readyCycle);
    for (const PendingViWrite &write : m_viWritePipeline)
        if (write.valid)
            note(write.readyCycle);
    for (const PendingAccWrite &write : m_accWritePipeline)
        if (write.valid)
            note(write.readyCycle);
    return earliest;
}

// The slow answer m_flagValid replaces; PS2X_VU_VERIFY=1 compares the two on every commit.
uint8_t VU1Interpreter::scanFlagValid() const
{
    uint8_t mask = 0u;
    for (uint32_t i = 0; i < kMaxFlagEntries; ++i)
        if (m_flagPipeline[i].valid)
            mask |= static_cast<uint8_t>(1u << i);
    return mask;
}

void VU1Interpreter::commitReadyPipelines()
{
    if (g_vuVerify)
    {
        const uint8_t scannedFlags = scanFlagValid();
        if (scannedFlags != m_flagValid)
        {
            std::fprintf(stderr,
                         "[vu-verify] flag valid mask is 0x%02X, scan says 0x%02X (cycle %llu)\n",
                         m_flagValid, scannedFlags, (unsigned long long)m_cycle);
            m_flagValid = scannedFlags;
        }
        const uint8_t scanned = scanPipelineLive();
        if (scanned != m_pipelineLive)
        {
            std::fprintf(stderr,
                         "[vu-verify] pipeline live mask is 0x%02X, scan says 0x%02X (cycle %llu)\n",
                         m_pipelineLive, scanned, (unsigned long long)m_cycle);
            m_pipelineLive = scanned;
        }
        const uint64_t earliest = earliestPipelineReadyCycle();
        if (earliest != m_pipelineReadyMin)
        {
            std::fprintf(stderr,
                         "[vu-verify] pipeline min is %llu, scan says %llu (cycle %llu)\n",
                         (unsigned long long)m_pipelineReadyMin,
                         (unsigned long long)earliest,
                         (unsigned long long)m_cycle);
            m_pipelineReadyMin = earliest;
        }
    }

    if (m_cycle < m_pipelineReadyMin)
        return;

    m_pipelineReadyMin = kNoPipelineWork;
    // Rebuilt as the pass goes: a pipeline stays live only while it still holds an entry that has
    // not landed yet.
    const uint8_t wasLive = m_pipelineLive;
    m_pipelineLive = 0u;

    if (wasLive & kPipeFlag)
    {
    // Only the live slots, straight off the mask - this walk used to test all eight every time.
    for (uint8_t live = m_flagValid; live != 0u; live &= static_cast<uint8_t>(live - 1u))
    {
        const uint32_t slot = lowestFlagSlot(live);
        FlagPipelineEntry &entry = m_flagPipeline[slot];
        if (entry.readyCycle > m_cycle)
        {
            notePipelineReady(entry.readyCycle);
            m_pipelineLive |= kPipeFlag;
            continue;
        }

        if (entry.writesMac)
            m_state.mac = entry.mac;
        if (entry.writesStatus)
        {
            const uint32_t current = entry.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
        }
        if (entry.writesSticky)
        {
            m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
        }
        if (entry.writesClip)
            m_state.clip = entry.clip;
        entry = {};
        m_flagValid &= static_cast<uint8_t>(~(1u << slot));
    }
    }

    if ((wasLive & kPipeFdiv) && m_fdiv.valid)
    {
        if (m_fdiv.readyCycle <= m_cycle)
        {
            m_state.q = m_fdiv.value;
            const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
            m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            m_fdiv = {};
        }
        else
        {
            notePipelineReady(m_fdiv.readyCycle);
            m_pipelineLive |= kPipeFdiv;
        }
    }

    if (wasLive & kPipeEfu)
    for (ScalarPipelineEntry &entry : m_efu)
    {
        if (!entry.valid)
            continue;
        if (entry.readyCycle <= m_cycle)
        {
            m_state.p = entry.value;
            entry = {};
        }
        else
        {
            notePipelineReady(entry.readyCycle);
            m_pipelineLive |= kPipeEfu;
        }
    }

    if (wasLive & kPipeStore)
    for (PendingStore &store : m_storePipeline)
    {
        if (!store.valid)
            continue;
        if (store.readyCycle > m_cycle)
        {
            notePipelineReady(store.readyCycle);
            m_pipelineLive |= kPipeStore;
            continue;
        }
        if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
        {
            uint32_t oldWords[4]{};
            std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((store.laneMask & laneForComponent(component)) != 0u)
                    oldWords[component] = store.words[component];
            }
            std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
        }
        store = {};
    }

    if (wasLive & kPipeVf)
    for (PendingVfWrite &write : m_vfWritePipeline)
    {
        if (!write.valid)
            continue;
        if (write.readyCycle > m_cycle)
        {
            notePipelineReady(write.readyCycle);
            m_pipelineLive |= kPipeVf;
            continue;
        }
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_vfLatestWrite[write.reg][component] == write.sequence)
            {
                m_state.vf[write.reg][component] = write.value[component];
            }
        }
        write = {};
    }

    if (wasLive & kPipeVi)
    for (PendingViWrite &write : m_viWritePipeline)
    {
        if (!write.valid)
            continue;
        if (write.readyCycle > m_cycle)
        {
            notePipelineReady(write.readyCycle);
            m_pipelineLive |= kPipeVi;
            continue;
        }
        if (m_viLatestWrite[write.reg] == write.sequence)
            m_state.vi[write.reg] = static_cast<int16_t>(write.value);
        write = {};
    }

    if (wasLive & kPipeAcc)
    for (PendingAccWrite &write : m_accWritePipeline)
    {
        if (!write.valid)
            continue;
        if (write.readyCycle > m_cycle)
        {
            notePipelineReady(write.readyCycle);
            m_pipelineLive |= kPipeAcc;
            continue;
        }
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((write.laneMask & laneForComponent(component)) != 0u &&
                m_accLatestWrite[component] == write.sequence)
            {
                m_state.acc[component] = write.value[component];
            }
        }
        write = {};
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    // VU data memory is 4 KB or 16 KB, so the wrap is a mask - the `%` it replaces was an integer
    // division per qword on PATH1's ~15M qwords a second (session 17).
    const uint32_t sizeMask = m_activeVuDataSize - 1u;
    const bool powerOfTwo = (m_activeVuDataSize & sizeMask) == 0u;
    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        // Inside a GIFtag's data nothing looks at the packet between qwords, so everything the
        // credit covers up to the tag's end goes in one memcpy (two at the wrap at the end of VU
        // memory) - it was a loop pass, bounds check and memcpy per qword on PATH1's ~15M qwords a
        // second (session 18). Same qwords, same 2 cycles each. The tag qword itself still takes
        // the path below, which parses it. (A tag's end never exceeds the buffer: checked there.)
        if (m_xgkick.currentTagEnd != 0u && m_xgkick.copiedBytes < m_xgkick.currentTagEnd)
        {
            const uint32_t want = (m_xgkick.currentTagEnd - m_xgkick.copiedBytes) / 16u;
            const uint32_t can = static_cast<uint32_t>(std::min<uint64_t>(m_xgkick.cycleCredit / 2u, want));
            uint32_t left = can;
            while (left != 0u)
            {
                const uint32_t unwrapped = m_xgkick.sourceAddress + m_xgkick.copiedBytes;
                const uint32_t source = powerOfTwo ? (unwrapped & sizeMask) : (unwrapped % m_activeVuDataSize);
                const uint32_t untilWrap = (m_activeVuDataSize - source) / 16u;
                if (untilWrap == 0u)
                {
                    // A qword straddling the end of a memory whose size is not a multiple of 16:
                    // cannot happen with 4 or 16 KB, kept for parity with the per-qword path.
                    for (uint32_t i = 0; i < 16u; ++i)
                        m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[(source + i) % m_activeVuDataSize];
                    m_xgkick.copiedBytes += 16u;
                    --left;
                    continue;
                }
                const uint32_t chunk = std::min(left, untilWrap);
                std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + source, chunk * 16u);
                m_xgkick.copiedBytes += chunk * 16u;
                left -= chunk;
            }
            m_xgkick.cycleCredit -= 2u * can;
            if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
            {
                if (m_xgkick.currentTagEop)
                    finishXgkick();
                else
                {
                    m_xgkick.currentTagEnd = 0u;
                    m_xgkick.currentTagEop = false;
                }
            }
            continue;
        }

        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            ++ps2xgfx::g_census.xgkickOverflow; // TEMP diag
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t unwrapped = m_xgkick.sourceAddress + m_xgkick.copiedBytes;
        const uint32_t source = powerOfTwo ? (unwrapped & sizeMask) : (unwrapped % m_activeVuDataSize);
        if (source + 16u <= m_activeVuDataSize)
        {
            std::memcpy(m_xgkick.packet.data() + m_xgkick.copiedBytes, m_activeVuData + source, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
                m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[(source + i) % m_activeVuDataSize];
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u)
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            if (nloop == 0u) // TEMP diag
                ++ps2xgfx::g_census.kickTagsZero;
            else
                ++ps2xgfx::g_census.kickTagsNonZero;
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    ++ps2xgfx::g_census.xgkickDone; // TEMP diag
    ps2xgfx::g_census.xgkickBytes += m_xgkick.totalBytes;
    // PS2X_VU_RECOMP_VERIFY compares these between the native run and the interpreter's (see
    // m_xgkickHash). PS2X_VU_KICKHASH_POISON=1 is its positive control: it perturbs the hash of one
    // packet in 97 on the verify's native pass only.
    static const bool s_kickHash = VU1RecompAccess::verifyEnabled();
    if (s_kickHash)
    {
        static const bool s_poison = []()
        {
            const char *value = std::getenv("PS2X_VU_KICKHASH_POISON");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        uint64_t h = m_xgkickHash ^ (0x9E3779B97F4A7C15ull * (m_xgkickHashCount + 1u));
        for (uint32_t offset = 0; offset + 8u <= m_xgkick.totalBytes; offset += 8u)
        {
            uint64_t word = 0;
            std::memcpy(&word, m_xgkick.packet.data() + offset, sizeof(word));
            h = (h ^ word) * 0x100000001B3ull;
        }
        h ^= m_xgkick.totalBytes;
        ++m_xgkickHashCount;
        if (s_poison && m_rcSilent && (m_xgkickHashCount % 97u) == 0u)
            h ^= 1u;
        m_xgkickHash = h;
    }
    { // PS2X_KICK_TRACE=<nreg>: name the program that emits GIFtags with that register count.
        static const long s_wantNreg = []() {
            const char *value = std::getenv("PS2X_KICK_TRACE");
            return value ? std::strtol(value, nullptr, 10) : 0;
        }();
        static int s_left = 1;
        if (s_wantNreg > 0 && s_left > 0 && m_xgkick.totalBytes >= 16u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data(), sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u) nreg = 16u;
            if (nreg == static_cast<uint32_t>(s_wantNreg) && nloop == 4u)
            {
                --s_left;
                std::fprintf(stderr, "[kick] program=0x%X top=%u nloop=%u nreg=%u bytes=%u\n",
                             ps2xgfx::g_lastMscalPc, ps2xgfx::g_lastMscalTop, nloop, nreg, m_xgkick.totalBytes);
                if (m_activeVuData && ps2xgfx::g_scanRdram)
                {   // kick source: where does the light matrix in this header come from?
                    const uint32_t base = ps2xgfx::g_lastMscalTop & 0x3FFu;
                    for (uint32_t qw : {15u, 16u, 17u})
                    {
                        const uint32_t off = ((base + qw) & 0x3FFu) * 16u;
                        if (off + 16u > m_activeVuDataSize)
                            continue;
                        int found = 0;
                        for (unsigned int a = 0; a + 16u <= 0x2000000u && found < 4; a += 4u)
                        {
                            if (a >= 0x680000u && a < 0x700000u)
                                continue; // the display-list ring
                            if (std::memcmp(ps2xgfx::g_scanRdram + a, m_activeVuData + off, 16) == 0)
                            {
                                ++found;
                                std::fprintf(stderr, "[kick]   qw%u also at guest 0x%08X\n", qw, a);
                            }
                        }
                        if (found == 0)
                            std::fprintf(stderr, "[kick]   qw%u has no copy elsewhere in RAM\n", qw);
                    }
                }
                if (m_activeVuData) // kick input: the batch data this program read
                {
                    const uint32_t base = ps2xgfx::g_lastMscalTop & 0x3FFu;
                    for (uint32_t qw = 0; qw < 32u; ++qw)
                    {
                        const uint32_t off = ((base + qw) & 0x3FFu) * 16u;
                        if (off + 16u > m_activeVuDataSize)
                            break;
                        float f[4];
                        unsigned int u[4];
                        std::memcpy(f, m_activeVuData + off, sizeof(f));
                        std::memcpy(u, m_activeVuData + off, sizeof(u));
                        std::fprintf(stderr, "[kick]   qw%-3u %12.5g %12.5g %12.5g %12.5g   %08X %08X %08X %08X\n",
                                     qw, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]);
                    }
                }
            }
        }
    }

    if (m_rcSilent)
    {
        // PS2X_VU_RECOMP_VERIFY dry run: the packet was built from VU memory exactly as it would
        // have been, but sending it would draw every primitive twice.
    }
    else
    {
        const std::chrono::steady_clock::time_point submitStart =
            g_vuTimeEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        ps2xgfx::g_path1Program = ps2xgfx::g_lastMscalPc; // TEMP diag (session 15)
        ps2xgfx::g_path1Source = m_xgkick.sourceAddress;
        ps2xgfx::g_path1Routine = ps2xgfx::g_lastVuJalr;
        if (ps2xgfx::vuInputCaptureEnabled() && m_activeVuData)
        {
            const uint32_t n = std::min<uint32_t>(m_activeVuDataSize, 16384u);
            std::memcpy(ps2xgfx::g_vuInputSnapshot, m_activeVuData, n);
            ps2xgfx::g_vuInputValid = n;
            ps2xgfx::g_vuInputTop = ps2xgfx::g_lastMscalTop;
        }
        if (m_activeMemory)
            m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
        else if (m_activeGs)
            m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
        ps2xgfx::g_path1Program = 0u;
        ps2xgfx::g_path1Source = 0u;
        ps2xgfx::g_path1Routine = 0u;
        if (g_vuTimeEnabled)
            g_vuSubmitBusy += std::chrono::steady_clock::now() - submitStart;
    }
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    ++ps2xgfx::g_census.xgkickStart; // TEMP diag
    if (m_xgkick.active)
    {
        ++ps2xgfx::g_census.xgkickRestartDrop; // TEMP diag - now a "had to drain", not a loss
        // PATH1 is still carrying a packet. Hardware stalls the VU here until that transfer
        // finishes; abandoning it loses every primitive in it. So finish it now instead.
        //
        // The interpreter never reached this (it has always reported zero restarts) because its
        // stall cycles gave PATH1 just enough time. A recompiled program retires one pair per
        // cycle with no stalls, so PATH1 gets about 6% fewer cycles to drain in, and packets that
        // used to only just finish stopped finishing - 13.7% of them at the title screen. That is
        // a latent bug the recompiler exposed rather than one it introduced.
        //
        // This was a loop of up to kBufferSize/8 progressXgkick() calls, each adding one cycle of
        // credit and copying a qword per two - ~200 calls for a typical packet, on ~13% of all
        // kicks in heavy scenes. The same credit given up front lets ONE call copy exactly what
        // the loop would have (it stops at the same qword: the packet's end, or the buffer's).
        m_xgkick.cycleCredit += XgkickPipeline::kBufferSize / 8u - 1u;
        progressXgkick();
        m_xgkick.active = false; // still unfinished means the packet is malformed; let it go
    }
    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    // Assigning a fresh XgkickPipeline would zero its 64 KB packet buffer, and this runs on every
    // XGKICK - about 10,000 every two seconds at the title screen, i.e. hundreds of MB/s of memset
    // for nothing. Only the bookkeeping has to be reset; the buffer is written from offset 0
    // before any of it is read back.
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.currentTagEop = false;
    m_xgkick.guardLen = 0xFFFFFFFFu; // unknown until VU1RecompAccess::kickGuardUpdate walks it
    m_xgkick.active = true;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
}

void VU1Interpreter::advanceOneCycle()
{
    if (m_unit == Unit::VU1)
        ++ps2xgfx::g_census.vuCycles; // TEMP diag
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    //
    // Both tests are the callee's own first statement hoisted to the call site, so this is the
    // same work, not less of it - but `commitReadyPipelines` is out of line and this runs once per
    // drained cycle, and `flushPipelines()` drains ~250 cycles for every XGKICK at every program
    // end (#70). Session 12's ETW profile measured `commitReadyPipelines` at 7.72% of the guest
    // thread with its inclusive count equal to its exclusive one - all of it the early-out,
    // reached through a call. `VU1RecompAccess::tick` has always guarded both calls this way;
    // `advanceOneCycle` did not. `g_vuVerify` keeps PS2X_VU_VERIFY=1 checking the live mask on
    // every cycle it used to.
    if (g_vuVerify || m_cycle >= m_pipelineReadyMin)
        commitReadyPipelines();
    if (m_xgkick.active)
        progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    while (m_cycle < targetCycle)
    {
        if (!m_xgkick.active && m_pipelineReadyMin > targetCycle)
        {
            // Nothing commits before the target and PATH1 is idle, so the intervening cycles
            // cannot be observed; jump straight there instead of ticking through them.
            m_cycle = targetCycle;
            m_state.cycles = m_cycle;
            break;
        }
        advanceOneCycle();
    }
}

bool VU1Interpreter::pipelinesPending() const
{
    // flushPipelines() asks this once per drained cycle at every program end, so it has to be
    // cheap; m_pipelineLive is what makes it so. PS2X_VU_VERIFY=1 cross-checks the mask against
    // a full scan.
    return m_xgkick.active || m_pipelineLive != 0u;
}

void VU1Interpreter::flushPipelines()
{
    while (pipelinesPending())
        advanceOneCycle();
}

namespace
{
    const bool g_vuStallCount = []()
    {
        const char *value = std::getenv("PS2X_VU_STALLS");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    std::atomic<uint64_t> g_vuPairs{0};
    std::atomic<uint64_t> g_vuStallVf{0};
    std::atomic<uint64_t> g_vuStallVi{0};
    std::atomic<uint64_t> g_vuStallAcc{0};
    std::atomic<uint64_t> g_vuStallOther{0};
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    uint64_t afterVf = m_cycle;
    uint64_t afterVi = m_cycle;
    uint64_t afterAcc = m_cycle;
    const InstructionUsage *usages[2] = {
        &decoded.upperUsage,
        &decoded.lowerUsage};
    for (const InstructionUsage *usage : usages)
    {
        if (!usage)
            continue;
        for (uint32_t index = 0; index < usage->vfReadCount; ++index)
        {
            const VfAccess &access = usage->vfRead[index];
            const auto &lanes = m_vfReady[access.reg];
            // Almost every read is all four lanes, and this runs once per VU instruction, so the
            // common case skips the per-lane branches entirely.
            if (access.lanes == 0xFu)
            {
                const uint64_t a = lanes[0] > lanes[1] ? lanes[0] : lanes[1];
                const uint64_t b = lanes[2] > lanes[3] ? lanes[2] : lanes[3];
                const uint64_t m = a > b ? a : b;
                if (m > ready)
                    ready = m;
            }
            else
            {
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((access.lanes & laneForComponent(component)) != 0u && lanes[component] > ready)
                        ready = lanes[component];
                }
            }
        }
        afterVf = ready;
        // Walk only the integer registers actually read, instead of all 16.
        for (uint32_t pending = usage->viRead & 0xFFFEu; pending != 0u; pending &= pending - 1u)
        {
            const uint32_t reg = lowestSetBit(pending);
            if (m_viReady[reg] > ready)
                ready = m_viReady[reg];
        }
        afterVi = ready;
        if (usage->accRead != 0u)
        {
            for (uint32_t component = 0; component < 4u; ++component)
            {
                if ((usage->accRead & laneForComponent(component)) != 0u && m_accReady[component] > ready)
                    ready = m_accReady[component];
            }
        }
    }

    afterAcc = ready;
    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);

    if (g_vuStallCount)
    {
        const uint64_t n = g_vuPairs.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (afterVf > m_cycle)
            g_vuStallVf.fetch_add(1u, std::memory_order_relaxed);
        if (afterVi > afterVf)
            g_vuStallVi.fetch_add(1u, std::memory_order_relaxed);
        if (afterAcc > afterVi)
            g_vuStallAcc.fetch_add(1u, std::memory_order_relaxed);
        if (ready > afterAcc)
            g_vuStallOther.fetch_add(1u, std::memory_order_relaxed);
        if ((n % 20000000ull) == 0ull)
        {
            std::cerr << "[vustall] pairs=" << n
                      << " vf=" << g_vuStallVf.load(std::memory_order_relaxed)
                      << " vi=" << g_vuStallVi.load(std::memory_order_relaxed)
                      << " acc=" << g_vuStallAcc.load(std::memory_order_relaxed)
                      << " other=" << g_vuStallOther.load(std::memory_order_relaxed)
                      << std::endl;
        }
    }
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((lowerWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[lowerWrite.reg][component] = m_cycle + latency;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        for (uint32_t component = 0; component < 4u; ++component)
        {
            if ((upperWrite.lanes & laneForComponent(component)) != 0u)
                m_vfReady[upperWrite.reg][component] = m_cycle + latency;
        }
    }

    for (uint32_t reg = 1; reg < m_viReady.size(); ++reg)
    {
        if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
            m_viReady[reg] = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
    }
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((decoded.upperUsage.accWrite & laneForComponent(component)) != 0u)
            m_accReady[component] = m_cycle + kAccForwardLatency;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    for (uint32_t i = 0; i < pairCount; ++i)
        m_decodedCodeCache[i] = decodeInstructionPair(vuCode, i * 8u);

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

const VU1Interpreter::DecodedInstructionPair &VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
    {
        m_uncachedDecode = decodeInstructionPair(vuCode, pc);
        return m_uncachedDecode;
    }

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
    {
        m_uncachedDecode = decodeInstructionPair(vuCode, pc);
        return m_uncachedDecode;
    }

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
    {
        m_uncachedDecode = decodeInstructionPair(vuCode, pc);
        return m_uncachedDecode;
    }
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    const std::chrono::steady_clock::time_point vuTimeStart =
        g_vuTimeEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t vuTimeCyclesBefore = m_cycle;
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    // The code pointer, its size and its generation cannot change while this program runs, so the
    // decode cache is resolved once here instead of on every instruction.
    const DecodedInstructionPair *decodeCache = nullptr;
    if (memory != nullptr &&
        ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
         (m_unit == Unit::VU0 && vuCode == memory->getVU0Code())))
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != generation)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
        decodeCache = m_decodedCodeCache.data();
    }

    // The VU rounds toward zero. All float maths here is SSE, so the mode is MXCSR's: set it
    // directly, and only when it differs (session 33: fegetround + fesetround, which also write the
    // x87 control word, were 1.6% of the VIF1 worker - once per VU program, ~40k a second).
    const unsigned int previousCsr = _mm_getcsr();
    const unsigned int vuCsr = (previousCsr & ~static_cast<unsigned int>(_MM_ROUND_MASK)) | _MM_ROUND_TOWARD_ZERO;
    const bool useVuRounding = vuCsr != previousCsr;
    if (useVuRounding)
        _mm_setcsr(vuCsr);
    const uint64_t budgetEnd = m_cycle + maxCycles;
    if (m_unit == Unit::VU1)
        ++ps2xgfx::g_census.vuRuns; // TEMP diag
    bool programEnded = false;
    // Recompiled overlays run the same semantics with the scheduling already decided; anything
    // they decline falls through to the loop below with m_state.pc left where they stopped.
    const bool verifying = VU1RecompAccess::verifyEnabled();
    const uint32_t verifyStartPc = m_state.pc;
    bool recompHandled = false;
    if (verifying)
        VU1RecompAccess::verifyBegin(*this, vuCode, codeSize, vuData, dataSize, memory, budgetEnd);
    else
        recompHandled = VU1RecompAccess::tryRun(*this, vuCode, codeSize, memory, budgetEnd, programEnded);
    while (!recompHandled && m_cycle < budgetEnd && !m_stopRequested)
    {
        commitReadyPipelines();
        if (m_state.pc + 8u > codeSize)
            break;

        if (m_unit == Unit::VU1)
            ++ps2xgfx::g_census.vuInstructions; // TEMP diag
        const uint32_t pairIndex = m_state.pc / 8u;
        const DecodedInstructionPair &decoded =
            (decodeCache != nullptr && (m_state.pc & 7u) == 0u && pairIndex < kMaxDecodedPairs)
                ? decodeCache[pairIndex]
                : getDecodedInstructionPairForPc(vuCode, codeSize, memory, m_state.pc);
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = calculatePairReadyCycle(decoded);
        while (readyCycle > m_cycle)
        {
            if (readyCycle >= budgetEnd)
            {
                advanceTo(budgetEnd);
                break;
            }
            advanceTo(readyCycle);
            readyCycle = calculatePairReadyCycle(decoded);
        }
        if (m_cycle >= budgetEnd)
            break;

        uint8_t writtenVi = 0u;
        int32_t oldVi = 0;
        if (const uint32_t viWriteMask = decoded.lowerUsage.viWrite & 0xFFFEu)
        {
            writtenVi = static_cast<uint8_t>(lowestSetBit(viWriteMask));
            oldVi = m_state.vi[writtenVi];
        }

        const VfAccess upperWrite = decoded.upperUsage.vfWrite;
        const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4]{};
        float newUpperVf[4]{};
        float oldLowerVf[4]{};
        float newLowerVf[4]{};
        float oldAcc[4]{};
        float newAcc[4]{};
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, m_state.vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, m_state.vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

        if (decoded.iBit)
        {
            execUpper(decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            m_state.i = normalizeOperand(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4]{};
            float upperVf[4]{};
            std::memcpy(oldVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(oldVf));
            execUpper(decoded.upper);
            std::memcpy(upperVf,
                        m_state.vf[decoded.upperVfShadowReg],
                        sizeof(upperVf));
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        oldVf,
                        sizeof(oldVf));
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(m_state.vf[decoded.upperVfShadowReg],
                        upperVf,
                        sizeof(upperVf));
        }
        else
        {
            execUpper(decoded.upper);
            execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        m_viBranchBackupValid = false;

        if (hasUpperWrite)
        {
            std::memcpy(newUpperVf, m_state.vf[upperWrite.reg], sizeof(newUpperVf));
            std::memcpy(m_state.vf[upperWrite.reg], oldUpperVf, sizeof(oldUpperVf));
            const uint32_t latency =
                decoded.upperUsage.vfLatency != 0u
                    ? decoded.upperUsage.vfLatency
                    : decoded.upperUsage.latency;
            queueVfWrite(upperWrite.reg, upperWrite.lanes, newUpperVf, latency);
        }
        if (hasDistinctLowerWrite)
        {
            std::memcpy(newLowerVf, m_state.vf[lowerWrite.reg], sizeof(newLowerVf));
            std::memcpy(m_state.vf[lowerWrite.reg], oldLowerVf, sizeof(oldLowerVf));
            const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                         ? decoded.lowerUsage.vfLatency
                                         : decoded.lowerUsage.latency;
            queueVfWrite(lowerWrite.reg, lowerWrite.lanes, newLowerVf, latency);
        }
        if (decoded.upperUsage.accWrite != 0u)
        {
            std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
            std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
            // ACC is forwarded to the next upper instruction. Its arithmetic
            // flags still use the normal four-cycle FMAC timeline.
            queueAccWrite(decoded.upperUsage.accWrite, newAcc,
                          kAccForwardLatency);
        }
        if (writtenVi != 0u)
        {
            const int32_t newVi = m_state.vi[writtenVi];
            m_state.vi[writtenVi] = oldVi;
            const uint32_t latency =
                decoded.lowerUsage.viLatency != 0u
                    ? decoded.lowerUsage.viLatency
                    : decoded.lowerUsage.latency;
            queueViWrite(writtenVi, newVi, latency);
        }

        markPairWrites(decoded);
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            recordViWriteForBranch(writtenVi, oldVi);

        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget & microAddressMask();
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        const bool dHalt = decoded.dBit && m_state.dBitEnabled;
        const bool tHalt = decoded.tBit && m_state.tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            m_state.stoppedByD = dHalt;
            m_state.stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            m_state.ebit = true;
        else if (haltBranch)
        {
            m_state.haltAfterDelaySlot = true;
            m_pendingHaltD = dHalt;
            m_pendingHaltT = tHalt;
        }

        advanceOneCycle();
        if (programEnded)
            break;
    }

    if (m_unit == Unit::VU1 && !programEnded) // TEMP diag
    {
        if (m_cycle >= budgetEnd)
            ++ps2xgfx::g_census.vuCycleCapped;
        else
            ++ps2xgfx::g_census.vuStoppedEarly;
    }
    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
    if (verifying)
        VU1RecompAccess::verifyEnd(*this, vuData, dataSize, verifyStartPc);
    if (useVuRounding)
        _mm_setcsr(previousCsr);
    if (g_vuTimeEnabled)
    {
        noteVuTime(std::chrono::steady_clock::now() - vuTimeStart,
                   m_cycle - vuTimeCyclesBefore, m_unit == Unit::VU1);
    }
}
