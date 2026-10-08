#include "ps2_iop_host.h"
#include "runtime/ps2_guest_clock.h"
#include "runtime/ps2_stream_audio.h"
#include "runtime/ps2_audio_mixer.h"

#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "Kernel/Stubs/SIF.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_harmonix_synth.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "Kernel/Syscalls/Common.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <utility>

#if !defined(_WIN32)
#include <sys/types.h>
#endif

PS2IopHostAdapter::CallScope::CallScope(PS2IopHostAdapter &owner, R5900Context *context, uint8_t *rdram)
    : m_lock(owner.m_callMutex),
      m_owner(&owner),
      m_previousContext(owner.m_activeContext),
      m_previousRdram(owner.m_activeRdram),
      m_previousToken(owner.m_activeToken)
{
    m_token = owner.m_nextToken++;
    if (m_token == 0)
    {
        m_token = owner.m_nextToken++;
    }
    owner.m_activeContext = context;
    owner.m_activeRdram = rdram;
    owner.m_activeToken = m_token;
}

PS2IopHostAdapter::CallScope::~CallScope()
{
    release();
}

PS2IopHostAdapter::CallScope::CallScope(CallScope &&other) noexcept
    : m_lock(std::move(other.m_lock)),
      m_owner(std::exchange(other.m_owner, nullptr)),
      m_previousContext(other.m_previousContext),
      m_previousRdram(other.m_previousRdram),
      m_previousToken(other.m_previousToken),
      m_token(other.m_token)
{
}

PS2IopHostAdapter::CallScope &PS2IopHostAdapter::CallScope::operator=(CallScope &&other) noexcept
{
    if (this != &other)
    {
        release();
        m_lock = std::move(other.m_lock);
        m_owner = std::exchange(other.m_owner, nullptr);
        m_previousContext = other.m_previousContext;
        m_previousRdram = other.m_previousRdram;
        m_previousToken = other.m_previousToken;
        m_token = other.m_token;
    }
    return *this;
}

void PS2IopHostAdapter::CallScope::release()
{
    if (m_owner)
    {
        m_owner->m_activeContext = m_previousContext;
        m_owner->m_activeRdram = m_previousRdram;
        m_owner->m_activeToken = m_previousToken;
        m_owner = nullptr;
    }
}

PS2IopHostAdapter::PS2IopHostAdapter(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

PS2IopHostAdapter::~PS2IopHostAdapter()
{
    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    for (auto &[handle, file] : m_hostFiles)
    {
        (void)handle;
        if (file.stream)
        {
            std::fclose(file.stream);
        }
    }
    m_hostFiles.clear();
}

PS2IopHostAdapter::CallScope PS2IopHostAdapter::enterCall(R5900Context *context, uint8_t *rdram)
{
    return CallScope(*this, context, rdram);
}

bool PS2IopHostAdapter::guestRange(uint32_t address, size_t size, uint8_t *&begin) const
{
    begin = nullptr;
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    if (!rdram)
    {
        return false;
    }
    if (size == 0)
    {
        begin = getMemPtr(rdram, address);
        return begin != nullptr;
    }
    if (size - 1 > std::numeric_limits<uint32_t>::max() - address)
    {
        return false;
    }
    uint8_t *const first = getMemPtr(rdram, address);
    uint8_t *const last = getMemPtr(rdram, address + static_cast<uint32_t>(size - 1));
    if (!first || !last || last < first || static_cast<size_t>(last - first) != size - 1)
    {
        return false;
    }
    begin = first;
    return true;
}

bool PS2IopHostAdapter::readGuest(uint32_t address, void *destination, size_t size) const
{
    if (!destination && size != 0)
    {
        return false;
    }
    if (ps2_stubs::isSifIopHeapAddress(address))
    {
        return ps2_stubs::readSifIopHeap(address, destination, size);
    }

    uint8_t *source = nullptr;
    if (!guestRange(address, size, source))
    {
        return false;
    }
    if (size != 0)
    {
        std::memcpy(destination, source, size);
    }
    return true;
}

bool PS2IopHostAdapter::writeGuest(uint32_t address, const void *source, size_t size)
{
    if (!source && size != 0)
    {
        return false;
    }
    if (ps2_stubs::isSifIopHeapAddress(address))
    {
        return ps2_stubs::writeSifIopHeap(address, source, size);
    }

    uint8_t *destination = nullptr;
    if (!guestRange(address, size, destination))
    {
        return false;
    }
    if (size != 0)
    {
        uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
        ps2TraceGuestRangeWrite(rdram, address, static_cast<uint32_t>(size), "IopHost::writeGuest", nullptr);
        std::memcpy(destination, source, size);
    }
    return true;
}

bool PS2IopHostAdapter::zeroGuest(uint32_t address, size_t size)
{
    if (ps2_stubs::isSifIopHeapAddress(address))
    {
        return ps2_stubs::zeroSifIopHeap(address, size);
    }

    uint8_t *destination = nullptr;
    if (!guestRange(address, size, destination))
    {
        return false;
    }
    if (size != 0)
    {
        uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
        ps2TraceGuestRangeWrite(rdram, address, static_cast<uint32_t>(size), "IopHost::zeroGuest", nullptr);
        std::memset(destination, 0, size);
    }
    return true;
}

bool PS2IopHostAdapter::normalizeGuestAddress(uint32_t address, uint32_t &normalized) const
{
    if (ps2_stubs::isSifIopHeapAddress(address))
    {
        normalized = address;
        return ps2_stubs::isSifIopHeapRange(address, 0u);
    }

    bool scratchpad = false;
    if (!ps2ResolveGuestPointer(address, normalized, scratchpad) || scratchpad)
    {
        normalized = 0;
        return false;
    }
    return true;
}

uint32_t PS2IopHostAdapter::allocateIopHandle(ps2x::iop::IopHandleKind kind)
{
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    if (!rdram)
    {
        return 0;
    }
    return kind == ps2x::iop::IopHandleKind::RpcPacket
               ? rpcAllocPacketAddr(rdram)
               : rpcAllocServerAddr(rdram);
}

uint32_t PS2IopHostAdapter::allocateGuest(uint32_t size, uint32_t alignment)
{
    return m_runtime.runtimeGuestMalloc(size, alignment);
}

void PS2IopHostAdapter::freeGuest(uint32_t address)
{
    m_runtime.guestFree(address);
}

namespace
{
    constexpr uint32_t kSoftFxStreamData = 'i';
    constexpr uint32_t kSoftFxBatchCommand = 'l';

    // Walks the {u32 command, u32 length, payload} records softFX is sent, descending into the
    // batch command. Bounded by `depth` because the format nests by construction and a corrupt
    // length must not be able to recurse without end.
    void forEachSoftFxRecord(const uint8_t *data, uint32_t size, uint32_t command, uint32_t depth = 0u)
    {
        if (data == nullptr || depth > 4u)
            return;

        if (command == kSoftFxStreamData)
        {
            static const bool s_logEos = []()
            {
                const char *value = std::getenv("PS2X_SOFTFX_LOG");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            if (s_logEos && size == 0u)
                std::fprintf(stderr, "[softfx] i EOS\n");
            ps2StreamAudio().push(data, size);
            return;
        }
        // SOFTFX_S.IRX's control commands (session 16, 4 #151; dispatcher `sub_1F4`): 'f' starts
        // the SPU2-driven processing (`sub_480`), 'g' stops it (`sub_54C`), 'j' selects what the
        // processing does (`sub_580`: mode 1 is the .str stream, the others are effects that do not
        // read it), 'o' is the volume (`sub_590` -> sceSdSetParam 0xF80/0x1080 = SD_P_BVOLL/R, the
        // core's sound-data-input volume: linear 0..0x7FFF). The game fades clips in with it, one
        // step (0x333) per chunk, past 0x3FFF towards 0x7FFF.
        // Ignoring them left a preview playing out its queue after the game stopped it.
        auto u32 = [&]() -> uint32_t
        {
            uint32_t v = 0u;
            if (size >= 4u)
                std::memcpy(&v, data, sizeof(v));
            return v;
        };
        static const bool s_log = []()
        {
            const char *value = std::getenv("PS2X_SOFTFX_LOG");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        if (s_log && command != kSoftFxBatchCommand)
        {
            // Session 20: mixer time and the whole payload (softFX 'k' carries two sets of eight
            // parameters that its mode-2 effect interpolates between - the Freestyle hunt).
            const PS2AudioMixer &mixer = ps2AudioMixer();
            const double at = mixer.sampleRate() != 0u
                                  ? static_cast<double>(mixer.framesNow()) / mixer.sampleRate()
                                  : 0.0;
            std::fprintf(stderr, "[softfx] t=%.3f %c %u", at, static_cast<char>(command), u32());
            if (size > 4u)
            {
                std::fprintf(stderr, " |");
                for (uint32_t i = 0; i + 4u <= size && i < 128u; i += 4u)
                {
                    int32_t v = 0;
                    std::memcpy(&v, data + i, sizeof(v));
                    std::fprintf(stderr, " %d", v);
                }
            }
            std::fprintf(stderr, "\n");
        }
        // Session 20: the same state drives softFX's DSP modes in the mixer (the synth Freestyle is
        // mode 7: core 0's wet voices through a resonant filter that 'k' steers every frame).
        static uint32_t s_fxMode = 0u;
        static bool s_fxRunning = false;
        auto publish = [&]() { ps2AudioMixer().setSoftFx(s_fxMode, s_fxRunning); };
        // sub_590 (session 21): sceSdSetParam(SD_P_BVOLL/R core 0) - the level of everything on
        // core 0's sound-data input (the .str streams, the Freestyle filter), a plain signed register.
        auto setInputVolume = [](uint32_t value)
        {
            ps2AudioMixer().setCoreVolume(0u, PS2AudioMixer::CoreVolume::Input, 3u, static_cast<uint16_t>(value));
        };
        switch (command)
        {
        case 'd': // sub_5C8: mode 0, volume 0x3FFF, started and stopped
            s_fxMode = 0u;
            s_fxRunning = false;
            setInputVolume(0x3FFFu);
            publish();
            return;
        case 'f': ps2StreamAudio().setRunning(true); s_fxRunning = true; publish(); return;
        case 'g': ps2StreamAudio().setRunning(false); s_fxRunning = false; publish(); return;
        case 'j': ps2StreamAudio().setMode(u32()); s_fxMode = u32(); publish(); return;
        case 'o':
            setInputVolume(u32() & 0xFFFFu);
            return;
        case 'k':
        {
            // sub_11C8: two sets of eight dwords; the filter reads [2]/[3] of each (left, right),
            // mode 6's flanger [2]..[7] of the first.
            if (size < 64u)
                return;
            int32_t v[16];
            std::memcpy(v, data, sizeof(v));
            ps2AudioMixer().setSoftFxParams(v);
            return;
        }
        case 'm':
        {
            // Session 20: core 0's MMIX input bits (sceSdGetParam/SetParam 0x800): 0 = the effect
            // only (0x30), 1 = dry only (0xC0), 2 = both (0xF0), anything else = neither.
            PS2AudioMixer &mixer = ps2AudioMixer();
            uint16_t mmix = static_cast<uint16_t>(mixer.mixSwitches(0u) & 0xFF0Fu);
            const uint32_t route = u32();
            if (route == 0u)
                mmix |= 0x30u;
            else if (route == 1u)
                mmix |= 0xC0u;
            else if (route == 2u)
                mmix |= 0xF0u;
            mixer.setMixSwitches(0u, mmix);
            return;
        }
        case 'n':
        {
            // ... and whether core 0's voices reach its effect (MSNDEL/MSNDER, 0x300).
            PS2AudioMixer &mixer = ps2AudioMixer();
            uint16_t mmix = static_cast<uint16_t>(mixer.mixSwitches(0u) & 0xFCFFu);
            if (u32() != 0u)
                mmix |= 0x300u;
            mixer.setMixSwitches(0u, mmix);
            return;
        }
        default: break;
        }
        if (command != kSoftFxBatchCommand)
            return;

        uint32_t offset = 0u;
        while (size - offset >= 8u && offset <= size)
        {
            uint32_t recordCommand = 0u;
            uint32_t length = 0u;
            std::memcpy(&recordCommand, data + offset, sizeof(recordCommand));
            std::memcpy(&length, data + offset + 4u, sizeof(length));
            const uint32_t payload = offset + 8u;
            if (length > size - payload)
                break;
            forEachSoftFxRecord(data + payload, length, recordCommand, depth + 1u);
            offset = payload + length;
        }
    }
}

// Guest time for IOP-side models (4 #150): whole vsyncs at the scheduler's own period (16,667 us, or
// the PS2's 59.94 Hz frame - session 34: the VBlanks' own sum, ps2GuestTimeMicroseconds).
// Deterministic per guest frame - which the wall clock is not, and #144's softFX ring draining by
// the wall clock is what made attract mode stop repeating tick for tick.
uint64_t PS2IopHostAdapter::guestTimeMicroseconds() const
{
    return ps2GuestTimeMicroseconds();
}

void PS2IopHostAdapter::audioCommand(uint32_t sid,
                                     uint32_t function,
                                     ps2x::iop::GuestBuffer send,
                                     ps2x::iop::GuestBuffer receive)
{
    uint8_t *sendPointer = nullptr;
    uint8_t *receivePointer = nullptr;
    if (send.address && !guestRange(send.address, send.size, sendPointer))
    {
        sendPointer = nullptr;
    }
    if (receive.address && !guestRange(receive.address, receive.size, receivePointer))
    {
        receivePointer = nullptr;
    }
    // The Harmonix synth RPC (sid 0x75433178) is Amplitude's whole music path; libsd and the
    // rest still go to the one-shot backend.
    if (sid == 0x75433178u)
    {
        ps2HarmonixSynth().command(function, sendPointer, send.size);
        return;
    }
    if (sid == 0x75433776u)
    {
        // softFX owns `.str` streaming - the tutorial narration and the songs' metaclip previews
        // (AMPLITUDE_RECOMP.md 4 #118). Its wire format is the same self-describing record list
        // the synth uses: {u32 command, u32 length, payload}, possibly nested under a batch.
        // Command 'i' carries 48 kHz 16-bit stereo PCM in 256-sample L/R blocks (#146 - not the
        // "mono 22050" of #119); a zero-length 'i' is end of stream.
        forEachSoftFxRecord(sendPointer, send.size, function);
        return;
    }
    m_runtime.audioBackend().onSoundCommand(sid,
                                            function,
                                            sendPointer,
                                            send.size,
                                            receivePointer,
                                            receive.size);
}

std::string PS2IopHostAdapter::hostPath(ps2x::iop::HostPathKind kind) const
{
    const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
    switch (kind)
    {
    case ps2x::iop::HostPathKind::CdRoot:
        return paths.cdRoot.string();
    case ps2x::iop::HostPathKind::CdImage:
        return paths.cdImage.string();
    case ps2x::iop::HostPathKind::HostRoot:
        return paths.hostRoot.string();
    case ps2x::iop::HostPathKind::MemoryCardRoot:
        return paths.mcRoot.string();
    case ps2x::iop::HostPathKind::ElfDirectory:
    default:
        return paths.elfDirectory.string();
    }
}

std::string PS2IopHostAdapter::translateGuestPath(std::string_view path) const
{
    return translatePs2Path(std::string(path).c_str());
}

uint64_t PS2IopHostAdapter::openHostFile(std::string_view path)
{
    if (path.empty())
    {
        return 0u;
    }

    const std::filesystem::path hostPath{std::string(path)};
#if defined(_WIN32)
    std::FILE *stream = ::_wfopen(hostPath.c_str(), L"rb");
#else
    std::FILE *stream = std::fopen(hostPath.string().c_str(), "rb");
#endif
    if (!stream)
    {
        return 0u;
    }

    std::error_code error;
    const uint64_t size = std::filesystem::file_size(hostPath, error);
    if (error)
    {
        std::fclose(stream);
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    uint64_t handle = m_nextHostFileHandle++;
    if (handle == 0u)
    {
        handle = m_nextHostFileHandle++;
    }
    m_hostFiles.emplace(handle, HostFile{stream, size});
    return handle;
}

bool PS2IopHostAdapter::hostFileSize(uint64_t handle, uint64_t &size) const
{
    size = 0u;
    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    const auto it = m_hostFiles.find(handle);
    if (it == m_hostFiles.end() || !it->second.stream)
    {
        return false;
    }
    size = it->second.size;
    return true;
}

bool PS2IopHostAdapter::readHostFile(uint64_t handle,
                                     uint64_t offset,
                                     void *destination,
                                     size_t size,
                                     size_t &bytesRead)
{
    bytesRead = 0u;
    if (!destination && size != 0u)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    const auto it = m_hostFiles.find(handle);
    if (it == m_hostFiles.end() || !it->second.stream)
    {
        return false;
    }

#if defined(_WIN32)
    if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        _fseeki64(it->second.stream, static_cast<int64_t>(offset), SEEK_SET) != 0)
#else
    if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
        fseeko(it->second.stream, static_cast<off_t>(offset), SEEK_SET) != 0)
#endif
    {
        return false;
    }

    bytesRead = size == 0u
                    ? 0u
                    : std::fread(destination, 1u, size, it->second.stream);
    if (bytesRead < size && std::ferror(it->second.stream))
    {
        std::clearerr(it->second.stream);
        return false;
    }
    return true;
}

void PS2IopHostAdapter::closeHostFile(uint64_t handle)
{
    std::FILE *stream = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_hostFileMutex);
        const auto it = m_hostFiles.find(handle);
        if (it == m_hostFiles.end())
        {
            return;
        }
        stream = it->second.stream;
        m_hostFiles.erase(it);
    }
    if (stream)
    {
        std::fclose(stream);
    }
}

int32_t PS2IopHostAdapter::memoryCard(const ps2x::iop::MemoryCardRequest &request)
{
    using Handler = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    Handler handler = nullptr;
    switch (request.operation)
    {
    case ps2x::iop::MemoryCardOperation::Init:
        handler = ps2_stubs::sceMcInit;
        break;
    case ps2x::iop::MemoryCardOperation::GetInfo:
        handler = ps2_stubs::sceMcGetInfo;
        break;
    case ps2x::iop::MemoryCardOperation::Open:
        handler = ps2_stubs::sceMcOpen;
        break;
    case ps2x::iop::MemoryCardOperation::Close:
        handler = ps2_stubs::sceMcClose;
        break;
    case ps2x::iop::MemoryCardOperation::Seek:
        handler = ps2_stubs::sceMcSeek;
        break;
    case ps2x::iop::MemoryCardOperation::Read:
        handler = ps2_stubs::sceMcRead;
        break;
    case ps2x::iop::MemoryCardOperation::Write:
        handler = ps2_stubs::sceMcWrite;
        break;
    case ps2x::iop::MemoryCardOperation::Flush:
        handler = ps2_stubs::sceMcFlush;
        break;
    case ps2x::iop::MemoryCardOperation::Chdir:
        handler = ps2_stubs::sceMcChdir;
        break;
    case ps2x::iop::MemoryCardOperation::GetDir:
        handler = ps2_stubs::sceMcGetDir;
        break;
    case ps2x::iop::MemoryCardOperation::SetFileInfo:
        handler = ps2_stubs::sceMcSetFileInfo;
        break;
    case ps2x::iop::MemoryCardOperation::Delete:
        handler = ps2_stubs::sceMcDelete;
        break;
    case ps2x::iop::MemoryCardOperation::Format:
        handler = ps2_stubs::sceMcFormat;
        break;
    case ps2x::iop::MemoryCardOperation::Unformat:
        handler = ps2_stubs::sceMcUnformat;
        break;
    case ps2x::iop::MemoryCardOperation::Mkdir:
        handler = ps2_stubs::sceMcMkdir;
        break;
    }
    if (!handler)
    {
        return -1;
    }

    R5900Context context{};
    for (size_t i = 0; i < 4u; ++i)
    {
        setRegU32(&context, static_cast<int>(4 + i), request.arguments[i]);
    }

    // EE n32 ABI: the fifth argument travels in $t0, matching the sceMc* stubs.
    setRegU32(&context, 8, request.arguments[4]);

    handler(m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM(),
            &context,
            &m_runtime);
    return ps2_stubs::getMemoryCardDebugSnapshot().lastResult;
}

bool PS2IopHostAdapter::hasGuestFunction(uint32_t address) const
{
    return m_runtime.hasFunction(address);
}

bool PS2IopHostAdapter::invokeGuestFunction(uint64_t callToken,
                                            uint32_t address,
                                            uint32_t a0,
                                            uint32_t a1,
                                            uint32_t a2,
                                            uint32_t a3,
                                            uint32_t *resultAddress)
{
    (void)callToken;
    (void)address;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    if (resultAddress)
    {
        *resultAddress = 0u;
    }
    return false;
}

void PS2IopHostAdapter::log(ps2x::iop::LogLevel level, std::string_view message)
{
    const char *prefix = "[ps2xIOP]";
    if (level == ps2x::iop::LogLevel::Warning)
    {
        prefix = "[ps2xIOP:warning]";
    }
    else if (level == ps2x::iop::LogLevel::Error)
    {
        prefix = "[ps2xIOP:error]";
    }
    std::cerr << prefix << ' ' << message << std::endl;
}
