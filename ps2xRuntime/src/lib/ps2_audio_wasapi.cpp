// Our own WASAPI output for the mixer - see runtime/ps2_audio_wasapi.h (session 23).
// This file must not include raylib (its names collide with <windows.h>).

#include "runtime/ps2_audio_wasapi.h"
#include "runtime/ps2_capture.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <propsys.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")

namespace
{
    // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT / _PCM without pulling in ksmedia.h.
    const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    const GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    // PKEY_Device_FriendlyName
    const PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

    template <typename T>
    void release(T *&p)
    {
        if (p != nullptr)
        {
            p->Release();
            p = nullptr;
        }
    }

    enum class Sample
    {
        Float32,
        Int16,
        Int32,
        Unsupported
    };

    std::thread g_thread;
    std::atomic<bool> g_run{false};
    std::atomic<bool> g_running{false};
    std::atomic<float> g_volume{1.0f};
    std::atomic<bool> g_wantExclusive{false};
    std::atomic<bool> g_exclusiveActive{false};
    ps2wasapi::RenderFn g_render = nullptr;
    uint32_t g_rate = 48000u;
    std::mutex g_statusMutex;
    ps2wasapi::Status g_status;

    struct Stream
    {
        IMMDevice *device = nullptr;
        IAudioClient *client = nullptr;
        IAudioRenderClient *render = nullptr;
        IAudioEndpointVolume *endpoint = nullptr; // exclusive + no hardware volume: Windows' slider, applied by us
        bool softwareVolume = false;              // ... its slider (the device has no hardware volume)
        bool softwareMute = false;                // ... its mute (no hardware mute)
        float endpointGain = 1.0f;                // Windows' volume x mute while we apply them, else 1
        float appliedGain = -1.0f;                // the gain the last write ended on (-1: start at the target)
        HANDLE event = nullptr;
        std::wstring id;
        uint32_t bufferFrames = 0;
        uint32_t period = 0;
        uint32_t target = 0; // frames kept queued after each write
        uint32_t channels = 2;
        Sample sample = Sample::Float32;
        bool exclusive = false;      // opened in exclusive mode
        bool exclusiveAsked = false; // what was asked for when it was opened
        // Session 29: the device's clock, to measure the output path (see notePathSample).
        IAudioClock *clock = nullptr;
        uint64_t clockFrequency = 0;
        uint64_t written = 0;     // frames handed to WASAPI since the stream started
        int64_t lastRenderNs = 0; // when the mixer last rendered (QPC ns)

        void close()
        {
            if (client != nullptr)
                client->Stop();
            release(clock);
            release(render);
            release(endpoint);
            release(client);
            release(device);
            if (event != nullptr)
            {
                CloseHandle(event);
                event = nullptr;
            }
        }
    };

    std::wstring defaultDeviceId(IMMDeviceEnumerator *enumerator)
    {
        IMMDevice *device = nullptr;
        std::wstring id;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)))
        {
            LPWSTR text = nullptr;
            if (SUCCEEDED(device->GetId(&text)) && text != nullptr)
            {
                id = text;
                CoTaskMemFree(text);
            }
        }
        release(device);
        return id;
    }

    Sample sampleOf(const WAVEFORMATEX *wf)
    {
        GUID sub = {};
        if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22)
            sub = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf)->SubFormat;
        else if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
            sub = kSubtypeFloat;
        else if (wf->wFormatTag == WAVE_FORMAT_PCM)
            sub = kSubtypePcm;
        if (sub == kSubtypeFloat && wf->wBitsPerSample == 32)
            return Sample::Float32;
        if (sub == kSubtypePcm && wf->wBitsPerSample == 16)
            return Sample::Int16;
        if (sub == kSubtypePcm && wf->wBitsPerSample == 32 &&
            (wf->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
             reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf)->Samples.wValidBitsPerSample >= 24))
            return Sample::Int32;
        return Sample::Unsupported;
    }

    // Session 28: exclusive mode at the device's smallest period. Tries our rate in float, 24-in-32,
    // 32 and 16-bit PCM. PUSH mode (no event): event-driven exclusive makes the whole device buffer
    // one period, so a wake-up a few ms late is a click (3 and 5.3 ms periods both clicked a few
    // times in 20-30 s here); pushed, the device holds >= 30 ms and we keep ~2 periods queued,
    // topped up from a 1 ms timer and widened after any underrun, as the shared path does. Windows
    // wants the buffer aligned to the device's granularity: AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED gives
    // the size it would take.
    bool openExclusive(Stream &s, const std::string &name)
    {
        struct Try
        {
            Sample sample;
            WORD bits, valid;
            GUID sub;
        };
        const Try tries[] = {{Sample::Float32, 32, 32, kSubtypeFloat},
                             {Sample::Int32, 32, 24, kSubtypePcm},
                             {Sample::Int32, 32, 32, kSubtypePcm},
                             {Sample::Int16, 16, 16, kSubtypePcm}};
        auto fresh = [&]() -> bool
        {
            release(s.client);
            return SUCCEEDED(s.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&s.client)));
        };
        for (const Try &t : tries)
        {
            WAVEFORMATEXTENSIBLE f{};
            f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            f.Format.nChannels = 2;
            f.Format.nSamplesPerSec = g_rate;
            f.Format.wBitsPerSample = t.bits;
            f.Format.nBlockAlign = static_cast<WORD>(2u * t.bits / 8u);
            f.Format.nAvgBytesPerSec = g_rate * f.Format.nBlockAlign;
            f.Format.cbSize = 22;
            f.Samples.wValidBitsPerSample = t.valid;
            f.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            f.SubFormat = t.sub;
            if (s.client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &f.Format, nullptr) != S_OK)
                continue;
            REFERENCE_TIME defaultPeriod = 0, minimumPeriod = 0;
            s.client->GetDevicePeriod(&defaultPeriod, &minimumPeriod);
            const REFERENCE_TIME period = minimumPeriod > 0 ? minimumPeriod : defaultPeriod;
            REFERENCE_TIME buffer = std::max<REFERENCE_TIME>(period * 8, 300000);
            HRESULT hr = s.client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, 0, buffer, period, &f.Format, nullptr);
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
            {
                UINT32 frames = 0;
                s.client->GetBufferSize(&frames);
                buffer = static_cast<REFERENCE_TIME>(10000000.0 * frames / g_rate + 0.5);
                if (!fresh())
                    return false;
                hr = s.client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, 0, buffer, period, &f.Format, nullptr);
            }
            if (SUCCEEDED(hr))
            {
                s.sample = t.sample;
                s.channels = 2;
                s.exclusive = true;
                s.period = static_cast<uint32_t>(period * g_rate / 10000000ll);
                std::fprintf(stderr, "[audio] %s: EXCLUSIVE mode, %u-bit %s, period %.2f ms, buffer %.2f ms\n", name.c_str(),
                             t.valid, t.sample == Sample::Float32 ? "float" : "PCM", period / 10000.0, buffer / 10000.0);
                return true;
            }
            if (!fresh())
                return false;
        }
        std::fprintf(stderr, "[audio] %s: exclusive mode not available - shared mode instead\n", name.c_str());
        return false;
    }

    // Session 28: Windows applies its volume slider and mute in its mixer when the device has no
    // hardware volume - which an exclusive stream bypasses: it played at full level (a jump when
    // switching, the slider dead). The device's own dB level, as the mixer would apply it.
    void readEndpointGain(Stream &s)
    {
        if (s.endpoint == nullptr)
            return;
        float db = 0.0f;
        BOOL mute = FALSE;
        if (s.softwareVolume && FAILED(s.endpoint->GetMasterVolumeLevel(&db)))
            return;
        if (s.softwareMute && FAILED(s.endpoint->GetMute(&mute)))
            mute = FALSE;
        s.endpointGain = mute ? 0.0f : std::clamp(std::pow(10.0f, db / 20.0f), 0.0f, 1.0f);
    }

    void resetPathSamples(); // the measured output path, below

    bool open(IMMDeviceEnumerator *enumerator, Stream &s)
    {
        s.close();
        s.exclusive = false;
        s.exclusiveAsked = g_wantExclusive.load(std::memory_order_relaxed);
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &s.device)))
            return false;
        {
            LPWSTR text = nullptr;
            if (SUCCEEDED(s.device->GetId(&text)) && text != nullptr)
            {
                s.id = text;
                CoTaskMemFree(text);
            }
        }
        std::string name = "default device";
        {
            IPropertyStore *props = nullptr;
            if (SUCCEEDED(s.device->OpenPropertyStore(STGM_READ, &props)))
            {
                PROPVARIANT v;
                PropVariantInit(&v);
                if (SUCCEEDED(props->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal != nullptr)
                {
                    char buffer[128];
                    WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, buffer, sizeof(buffer), nullptr, nullptr);
                    name = buffer;
                }
                PropVariantClear(&v);
                release(props);
            }
        }

        IAudioClient3 *client3 = nullptr;
        if (FAILED(s.device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client3))))
            client3 = nullptr;
        if (client3 != nullptr)
            s.client = client3; // an IAudioClient3 is an IAudioClient
        else if (FAILED(s.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&s.client))))
            return false;

        WAVEFORMATEX *mix = nullptr;
        if (FAILED(s.client->GetMixFormat(&mix)) || mix == nullptr)
            return false;
        const Sample mixSample = sampleOf(mix);
        const bool native = mix->nSamplesPerSec == g_rate && mix->nChannels >= 2 && mixSample != Sample::Unsupported;

        bool lowLatency = false;
        HRESULT hr = E_FAIL;
        if (s.exclusiveAsked)
        {
            if (client3 != nullptr)
            {
                // openExclusive works on a plain IAudioClient; this one is the same object.
                client3 = nullptr;
            }
            if (openExclusive(s, name))
                hr = S_OK;
            else if (s.client == nullptr)
            {
                CoTaskMemFree(mix);
                return false;
            }
        }
        if (FAILED(hr) && native && client3 != nullptr)
        {
            UINT32 def = 0, fundamental = 0, minPeriod = 0, maxPeriod = 0;
            if (SUCCEEDED(client3->GetSharedModeEnginePeriod(mix, &def, &fundamental, &minPeriod, &maxPeriod)) &&
                fundamental != 0u)
            {
                uint32_t want = minPeriod;
                if (const char *value = std::getenv("PS2X_AUDIO_PERIOD"))
                    want = static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
                want = std::clamp<uint32_t>((want + fundamental - 1u) / fundamental * fundamental, minPeriod, maxPeriod);
                hr = client3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, want, mix, nullptr);
                if (SUCCEEDED(hr))
                {
                    lowLatency = want < def;
                    s.period = want;
                }
                std::fprintf(stderr, "[audio] %s: engine periods %u..%u frames (default %u, step %u) - %s %u\n",
                             name.c_str(), minPeriod, maxPeriod, def, fundamental,
                             SUCCEEDED(hr) ? "using" : "could not use", want);
            }
        }
        if (FAILED(hr))
        {
            // An ordinary shared stream: the device's own format when it is ours, else ours
            // converted by Windows.
            WAVEFORMATEXTENSIBLE ours{};
            const WAVEFORMATEX *format = mix;
            DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
            if (!native)
            {
                ours.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                ours.Format.nChannels = 2;
                ours.Format.nSamplesPerSec = g_rate;
                ours.Format.wBitsPerSample = 32;
                ours.Format.nBlockAlign = 8;
                ours.Format.nAvgBytesPerSec = g_rate * 8u;
                ours.Format.cbSize = 22;
                ours.Samples.wValidBitsPerSample = 32;
                ours.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
                ours.SubFormat = kSubtypeFloat;
                format = &ours.Format;
                flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            }
            // A fresh client: a failed InitializeSharedAudioStream may leave the first unusable.
            release(s.client);
            client3 = nullptr;
            if (FAILED(s.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&s.client))))
            {
                CoTaskMemFree(mix);
                return false;
            }
            hr = s.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0 /* the engine's own period */, 0, format, nullptr);
            if (FAILED(hr))
            {
                std::fprintf(stderr, "[audio] %s: WASAPI initialize failed (0x%08lX)\n", name.c_str(), static_cast<unsigned long>(hr));
                CoTaskMemFree(mix);
                return false;
            }
            REFERENCE_TIME defaultPeriod = 0, minimumPeriod = 0;
            s.client->GetDevicePeriod(&defaultPeriod, &minimumPeriod);
            s.period = static_cast<uint32_t>(defaultPeriod * g_rate / 10000000ll);
            s.channels = native ? mix->nChannels : 2u;
            s.sample = native ? mixSample : Sample::Float32;
        }
        else if (!s.exclusive)
        {
            s.channels = mix->nChannels;
            s.sample = mixSample;
        }
        const uint32_t deviceRate = s.exclusive ? g_rate : mix->nSamplesPerSec;
        const uint32_t deviceChannels = s.exclusive ? 2u : mix->nChannels;
        CoTaskMemFree(mix);

        if (FAILED(s.client->GetBufferSize(&s.bufferFrames)) || s.bufferFrames == 0u)
            return false;
        s.endpointGain = 1.0f;
        s.appliedGain = s.exclusiveAsked ? 0.0f : -1.0f; // exclusive fades in (see writeFrames)
        if (s.exclusive &&
            SUCCEEDED(s.device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&s.endpoint))))
        {
            DWORD hardware = 0;
            if (FAILED(s.endpoint->QueryHardwareSupport(&hardware)))
                hardware = 0;
            s.softwareVolume = (hardware & ENDPOINT_HARDWARE_SUPPORT_VOLUME) == 0u;
            s.softwareMute = (hardware & ENDPOINT_HARDWARE_SUPPORT_MUTE) == 0u;
            readEndpointGain(s);
            float slider = 1.0f;
            s.endpoint->GetMasterVolumeLevelScalar(&slider);
            std::fprintf(stderr, "[audio] exclusive: Windows' volume %.0f%% - %s (gain %.3f), mute %s\n", 100.0f * slider,
                         s.softwareVolume ? "applied by the game" : "the device's own", s.endpointGain,
                         s.softwareMute ? "applied by the game" : "the device's own");
            if (!s.softwareVolume && !s.softwareMute)
                release(s.endpoint); // the device follows the slider itself, exclusive or not
        }
        if (s.exclusive)
        {
            // Pushed: woken every millisecond by a high-resolution periodic timer (session 28).
            s.event = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
            LARGE_INTEGER due;
            due.QuadPart = -10000;
            if (s.event == nullptr || !SetWaitableTimer(s.event, &due, 1, nullptr, nullptr, FALSE) ||
                FAILED(s.client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&s.render))))
                return false;
        }
        else
        {
            s.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (s.event == nullptr || FAILED(s.client->SetEventHandle(s.event)) ||
                FAILED(s.client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(&s.render))))
                return false;
        }
        if (s.period == 0u)
            s.period = std::max(1u, s.bufferFrames / 2u);
        // What the engine takes at its next pass, plus a margin for our own wake-up: 128 frames
        // (2.7 ms) on a 10 ms period, a whole period on a small one. An underrun widens it.
        s.target = std::min(s.bufferFrames, s.period + (s.period >= 256u ? 128u : s.period));
        if (s.exclusive)
            s.target = std::min(s.bufferFrames / 2u, 2u * s.period + 96u); // ~2 periods + 2 ms
        REFERENCE_TIME latency = 0;
        s.client->GetStreamLatency(&latency);

        s.clockFrequency = 0;
        if (SUCCEEDED(s.client->GetService(__uuidof(IAudioClock), reinterpret_cast<void **>(&s.clock))))
        {
            UINT64 frequency = 0;
            if (SUCCEEDED(s.clock->GetFrequency(&frequency)))
                s.clockFrequency = frequency;
        }
        s.written = 0;
        s.lastRenderNs = 0;
        resetPathSamples();

        // Start with the queue full of silence, so the first period is never short.
        BYTE *data = nullptr;
        if (SUCCEEDED(s.render->GetBuffer(s.target, &data)))
        {
            s.render->ReleaseBuffer(s.target, AUDCLNT_BUFFERFLAGS_SILENT);
            s.written = s.target;
        }
        if (FAILED(s.client->Start()))
            return false;

        std::lock_guard<std::mutex> lock(g_statusMutex);
        g_status = ps2wasapi::Status{};
        g_status.lowLatency = lowLatency || s.exclusive;
        g_status.exclusive = s.exclusive;
        g_exclusiveActive.store(s.exclusive, std::memory_order_relaxed);
        g_status.periodFrames = s.period;
        g_status.queuedFrames = s.target;
        g_status.streamLatencyMs = static_cast<double>(latency) / 10000.0;
        g_status.deviceRate = deviceRate;
        g_status.deviceChannels = deviceChannels;
        std::snprintf(g_status.device, sizeof(g_status.device), "%s", name.c_str());
        std::fprintf(stderr,
                     "[audio] WASAPI %s stream on %s: %u-frame period (%.2f ms), %u frames queued, buffer %u, stream latency %.2f ms, device %u Hz %u ch\n",
                     s.exclusive ? "exclusive" : lowLatency ? "low-latency" : "shared", name.c_str(), s.period, 1000.0 * s.period / g_rate, s.target,
                     s.bufferFrames, g_status.streamLatencyMs, deviceRate, deviceChannels);
        return true;
    }

    // Session 28: the audio/video sync's hold-back (setExtraDelayMs). Output thread only, but for
    // the two atomics. A ring of the mixer's output read back `delay` frames later; the read moves
    // 0.2% faster or slower than the write while the delay is more than 0.5 ms off its target (a
    // 3-cent pitch change while it glides), then holds on whole samples, so the sound is untouched.
    std::atomic<double> g_delayTargetMs{0.0};
    std::atomic<double> g_delayNowMs{0.0};
    struct DelayLine
    {
        static constexpr uint32_t kFrames = 16384; // 341 ms at 48 kHz
        std::vector<int16_t> ring = std::vector<int16_t>(kFrames * 2u, 0);
        int64_t written = 0; // frames
        double read = 0.0;   // frames, from the same origin
    };
    DelayLine g_delay;

    void holdBack(int16_t *pcm, uint32_t frames)
    {
        DelayLine &d = g_delay;
        constexpr int64_t kMask = DelayLine::kFrames - 1;
        const double target = std::clamp(g_delayTargetMs.load(std::memory_order_relaxed) * 0.001 * g_rate, 0.0,
                                         static_cast<double>(DelayLine::kFrames) - 2.0 * frames - 4.0);
        for (uint32_t i = 0; i < frames; ++i)
        {
            const int64_t at = (d.written + i) & kMask;
            d.ring[static_cast<size_t>(at) * 2u] = pcm[i * 2u];
            d.ring[static_cast<size_t>(at) * 2u + 1u] = pcm[i * 2u + 1u];
        }
        const double delay = static_cast<double>(d.written) - d.read; // for this block's first sample
        d.written += frames;
        if (target < 0.5 && delay < 0.5)
        {
            d.read = static_cast<double>(d.written); // none wanted, none held: the input passes as it is
            g_delayNowMs.store(0.0, std::memory_order_relaxed);
            return;
        }
        const double off = delay - target;
        const double speed = std::fabs(off) < 24.0 ? 1.0 : (off > 0.0 ? 1.002 : 0.998);
        if (speed == 1.0)
            d.read = std::round(d.read);
        for (uint32_t i = 0; i < frames; ++i)
        {
            const double pos = std::min(d.read, static_cast<double>(d.written - frames + i));
            const int64_t i0 = static_cast<int64_t>(std::floor(pos));
            const float f = static_cast<float>(pos - static_cast<double>(i0));
            for (uint32_t c = 0; c < 2u; ++c)
            {
                const float s0 = i0 < 0 ? 0.0f : d.ring[static_cast<size_t>(i0 & kMask) * 2u + c];
                const float s1 = i0 + 1 < 0 ? 0.0f : d.ring[static_cast<size_t>((i0 + 1) & kMask) * 2u + c];
                pcm[i * 2u + c] = static_cast<int16_t>(std::lround(s0 + (s1 - s0) * f));
            }
            d.read += speed;
        }
        g_delayNowMs.store((static_cast<double>(d.written) - d.read) * 1000.0 / g_rate, std::memory_order_relaxed);
    }

    // Session 29: the output path MEASURED - the user heard the music a few ms before the picture,
    // and the path was a model (a period + the frames kept queued + WASAPI's stream latency) that
    // counts too much in exclusive push mode (topped up every ~1 ms, the queue is below its target
    // most of the time). The mixer's clock (framesNow) makes a block's first frame due when the
    // previous block was rendered; the device's clock (IAudioClock) says when that frame plays.
    // Their difference is the path: the median of the last 256.
    int64_t qpcNs()
    {
        static const int64_t s_frequency = []()
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return static_cast<int64_t>(f.QuadPart);
        }();
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        return static_cast<int64_t>(static_cast<double>(c.QuadPart) * 1e9 / static_cast<double>(s_frequency));
    }

    std::atomic<double> g_measuredPathMs{-1.0};
    double g_pathSamples[256] = {};
    uint32_t g_pathCount = 0;

    void notePathSample(double ms)
    {
        if (!(ms > 0.0 && ms < 500.0))
            return;
        g_pathSamples[g_pathCount % 256u] = ms;
        ++g_pathCount;
        if (g_pathCount < 64u || g_pathCount % 32u != 0u)
            return;
        const uint32_t n = std::min<uint32_t>(g_pathCount, 256u);
        double sorted[256];
        std::copy(g_pathSamples, g_pathSamples + n, sorted);
        std::nth_element(sorted, sorted + n / 2u, sorted + n);
        const double median = sorted[n / 2u];
        const double before = g_measuredPathMs.exchange(median, std::memory_order_relaxed);
        if (before < 0.0 || std::fabs(before - median) >= 0.5)
            std::fprintf(stderr, "[audio] output path: %.1f ms to the driver by the device clock (median of %u) + its own %.1f ms "
                                 "(the model said %.1f)\n",
                         median, n, ps2wasapi::status().streamLatencyMs, ps2wasapi::modelPathLatencyMs());
    }

    void resetPathSamples()
    {
        g_pathCount = 0;
        g_measuredPathMs.store(-1.0, std::memory_order_relaxed);
    }

    void writeFrames(Stream &s, uint32_t frames, std::vector<int16_t> &pcm)
    {
        BYTE *data = nullptr;
        if (FAILED(s.render->GetBuffer(frames, &data)) || data == nullptr)
            return;
        pcm.resize(static_cast<size_t>(frames) * 2u);
        const int64_t renderNs = qpcNs();
        const uint64_t first = s.written;
        g_render(pcm.data(), frames);
        holdBack(pcm.data(), frames);
        // Our volume x (exclusive) Windows', ramped across this write from where the last one ended,
        // at most full scale per half second: moving either slider never steps the level mid-wave (a
        // click), and an exclusive stream fades in from silence instead of starting at full level.
        const float target = g_volume.load(std::memory_order_relaxed) * s.endpointGain;
        const float from = s.appliedGain < 0.0f ? target : s.appliedGain;
        const float most = static_cast<float>(frames) * 2.0f / static_cast<float>(g_rate);
        const float to = from + std::clamp(target - from, -most, most);
        const float step = frames > 0u ? (to - from) / static_cast<float>(frames) : 0.0f;
        s.appliedGain = to;
        auto gainAt = [from, step](uint32_t i)
        { return from + step * static_cast<float>(i + 1u); };
        const uint32_t ch = s.channels;
        switch (s.sample)
        {
        case Sample::Float32:
        {
            float *out = reinterpret_cast<float *>(data);
            for (uint32_t i = 0; i < frames; ++i)
            {
                const float scale = gainAt(i) / 32768.0f;
                out[i * ch + 0u] = static_cast<float>(pcm[i * 2u + 0u]) * scale;
                out[i * ch + 1u] = static_cast<float>(pcm[i * 2u + 1u]) * scale;
                for (uint32_t c = 2; c < ch; ++c)
                    out[i * ch + c] = 0.0f;
            }
            break;
        }
        case Sample::Int16:
        {
            int16_t *out = reinterpret_cast<int16_t *>(data);
            for (uint32_t i = 0; i < frames; ++i)
            {
                const float gain = gainAt(i);
                out[i * ch + 0u] = static_cast<int16_t>(std::lround(pcm[i * 2u + 0u] * gain));
                out[i * ch + 1u] = static_cast<int16_t>(std::lround(pcm[i * 2u + 1u] * gain));
                for (uint32_t c = 2; c < ch; ++c)
                    out[i * ch + c] = 0;
            }
            break;
        }
        case Sample::Int32:
        {
            int32_t *out = reinterpret_cast<int32_t *>(data);
            for (uint32_t i = 0; i < frames; ++i)
            {
                const float gain = gainAt(i);
                out[i * ch + 0u] = static_cast<int32_t>(std::lround(pcm[i * 2u + 0u] * gain)) * 65536;
                out[i * ch + 1u] = static_cast<int32_t>(std::lround(pcm[i * 2u + 1u] * gain)) * 65536;
                for (uint32_t c = 2; c < ch; ++c)
                    out[i * ch + c] = 0;
            }
            break;
        }
        default:
            std::memset(data, 0, static_cast<size_t>(frames) * ch * 4u);
            break;
        }
        s.render->ReleaseBuffer(frames, 0);
        s.written += frames;

        UINT64 position = 0, positionQpc = 0;
        if (s.clock != nullptr && s.clockFrequency != 0u && s.lastRenderNs != 0 &&
            SUCCEEDED(s.clock->GetPosition(&position, &positionQpc)) && positionQpc != 0u)
        {
            // positionQpc: the performance counter in 100 ns units when the device was at `position`.
            const double playingFrame = static_cast<double>(position) * g_rate / static_cast<double>(s.clockFrequency);
            const double playsAtNs = static_cast<double>(positionQpc) * 100.0 +
                                     (static_cast<double>(first) - playingFrame) * 1e9 / g_rate;
            // Without the hold-back the block's first frame would play here; with it, this slot
            // carries older sound - the path itself is the same.
            notePathSample((playsAtNs - static_cast<double>(s.lastRenderNs)) * 1e-6);
        }
        s.lastRenderNs = renderNs;
    }

    void threadMain(std::atomic<int> *result)
    {
        capture::nameThisThread("AudioOut");
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator *enumerator = nullptr;
        Stream s;
        bool ok = SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                             reinterpret_cast<void **>(&enumerator))) &&
                  open(enumerator, s);
        result->store(ok ? 1 : -1, std::memory_order_release);
        if (!ok)
        {
            s.close();
            release(enumerator);
            if (SUCCEEDED(com))
                CoUninitialize();
            return;
        }
        g_running.store(true, std::memory_order_release);
        std::vector<int16_t> pcm;
        auto lastDeviceCheck = std::chrono::steady_clock::now();
        auto lastVolumeCheck = lastDeviceCheck;
        while (g_run.load(std::memory_order_acquire))
        {
            const DWORD wait = WaitForSingleObject(s.event, 200);
            if (s.endpoint != nullptr && std::chrono::steady_clock::now() - lastVolumeCheck > std::chrono::milliseconds(50))
            {
                lastVolumeCheck = std::chrono::steady_clock::now();
                readEndpointGain(s); // the slider or the keyboard's volume keys moved
            }
            bool reopen = false;
            if (wait == WAIT_OBJECT_0 || wait == WAIT_TIMEOUT)
            {
                UINT32 padding = 0;
                const HRESULT hr = s.client->GetCurrentPadding(&padding);
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING)
                    reopen = true;
                else if (SUCCEEDED(hr))
                {
                    // Empty when the engine came for more: it played silence (a click). Keep more.
                    const uint32_t most = s.exclusive ? s.bufferFrames / 2u : std::min(s.bufferFrames, 2u * s.period);
                    if (padding == 0u && wait == WAIT_OBJECT_0 && s.target < most)
                    {
                        s.target = std::min(most, s.target + (s.exclusive ? s.period : 128u));
                        std::lock_guard<std::mutex> lock(g_statusMutex);
                        g_status.queuedFrames = s.target;
                        ++g_status.underruns;
                        std::fprintf(stderr, "[audio] output ran dry - now keeping %u frames queued\n", s.target);
                    }
                    if (padding < s.target)
                        writeFrames(s, std::min(s.target - padding, s.bufferFrames - padding), pcm);
                }
            }
            // The default device changed (headphones plugged in, a new default chosen): follow it.
            const auto now = std::chrono::steady_clock::now();
            if (!reopen && now - lastDeviceCheck > std::chrono::seconds(1))
            {
                lastDeviceCheck = now;
                const std::wstring id = defaultDeviceId(enumerator);
                reopen = !id.empty() && id != s.id;
            }
            if (!reopen && g_wantExclusive.load(std::memory_order_relaxed) != s.exclusiveAsked)
                reopen = true; // the Audio tab's exclusive switch
            if (reopen)
            {
                std::fprintf(stderr, "[audio] output device changed or lost - reopening\n");
                while (g_run.load(std::memory_order_acquire) && !open(enumerator, s))
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        }
        s.close();
        release(enumerator);
        g_running.store(false, std::memory_order_release);
        if (SUCCEEDED(com))
            CoUninitialize();
    }
}

namespace
{
    std::thread g_probeThread;
    std::atomic<bool> g_probeRun{false};

    void probeMain(ps2wasapi::ProbeHeardFn heard)
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IMMDeviceEnumerator *enumerator = nullptr;
        IMMDevice *device = nullptr;
        IAudioClient *client = nullptr;
        IAudioCaptureClient *capture = nullptr;
        WAVEFORMATEX *mix = nullptr;
        bool ok = SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                             reinterpret_cast<void **>(&enumerator))) &&
                  SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
                  SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) &&
                  SUCCEEDED(client->GetMixFormat(&mix)) && sampleOf(mix) == Sample::Float32 &&
                  SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, mix, nullptr)) &&
                  SUCCEEDED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(&capture))) &&
                  SUCCEEDED(client->Start());
        std::fprintf(stderr, "[latency] audio probe: loopback capture %s\n", ok ? "running" : "unavailable");
        const uint32_t channels = ok ? mix->nChannels : 0u;
        const double rate = ok ? static_cast<double>(mix->nSamplesPerSec) : 48000.0;
        float previous = 0.0f;
        int run = 0, cooldown = 0;
        float peak = 0.0f;
        uint64_t captured = 0, silentPackets = 0;
        auto lastLevel = std::chrono::steady_clock::now();
        while (ok && g_probeRun.load(std::memory_order_acquire))
        {
            if (std::chrono::steady_clock::now() - lastLevel > std::chrono::seconds(5))
            {
                lastLevel = std::chrono::steady_clock::now();
                std::fprintf(stderr, "[latency] audio probe: loopback heard %llu frames, peak %.3f, %llu silent packets\n",
                             static_cast<unsigned long long>(captured), peak, static_cast<unsigned long long>(silentPackets));
                peak = 0.0f;
                captured = silentPackets = 0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            UINT32 packet = 0;
            while (SUCCEEDED(capture->GetNextPacketSize(&packet)) && packet != 0u)
            {
                BYTE *data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 devicePosition = 0, qpcPosition = 0; // qpc in 100 ns units
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition)))
                    break;
                const float *samples = reinterpret_cast<const float *>(data);
                captured += frames;
                silentPackets += (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? 1u : 0u;
                for (UINT32 i = 0; i < frames; ++i)
                {
                    const float s = (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? 0.0f : samples[i * channels];
                    peak = std::max(peak, std::fabs(s));
                    if (cooldown > 0)
                    {
                        --cooldown;
                        previous = s;
                        continue;
                    }
                    const bool loud = std::fabs(s) > 0.3f;
                    run = (loud && std::fabs(previous) > 0.3f && ((s > 0.0f) != (previous > 0.0f))) ? run + 1 : (loud ? 1 : 0);
                    previous = s;
                    if (run >= 8)
                    {
                        // The burst began 7 samples before this one.
                        const double startNs = static_cast<double>(qpcPosition) * 100.0 +
                                               (static_cast<double>(i) - 7.0) * 1e9 / rate;
                        heard(static_cast<int64_t>(startNs));
                        run = 0;
                        cooldown = 4800; // 100 ms
                    }
                }
                capture->ReleaseBuffer(frames);
            }
        }
        if (client != nullptr)
            client->Stop();
        release(capture);
        release(client);
        release(device);
        release(enumerator);
        if (mix != nullptr)
            CoTaskMemFree(mix);
        if (SUCCEEDED(com))
            CoUninitialize();
    }
}

namespace ps2wasapi
{
    bool startLoopbackProbe(ProbeHeardFn heard)
    {
        if (g_probeRun.exchange(true, std::memory_order_acq_rel))
            return true;
        g_probeThread = std::thread(probeMain, heard);
        return true;
    }

    void stopLoopbackProbe()
    {
        if (!g_probeRun.exchange(false, std::memory_order_acq_rel))
            return;
        if (g_probeThread.joinable())
            g_probeThread.join();
    }

    bool start(uint32_t sampleRate, RenderFn render)
    {
        if (g_run.load(std::memory_order_acquire))
            return g_running.load(std::memory_order_acquire);
        const char *backend = std::getenv("PS2X_AUDIO_BACKEND");
        if (backend != nullptr && std::strcmp(backend, "raylib") == 0)
            return false;
        g_rate = sampleRate;
        g_render = render;
        std::atomic<int> result{0};
        g_run.store(true, std::memory_order_release);
        g_thread = std::thread(threadMain, &result);
        while (result.load(std::memory_order_acquire) == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (result.load() < 0)
        {
            g_run.store(false, std::memory_order_release);
            g_thread.join();
            return false;
        }
        return true;
    }

    void stop()
    {
        if (!g_run.exchange(false, std::memory_order_acq_rel))
            return;
        if (g_thread.joinable())
            g_thread.join();
    }

    bool running()
    {
        return g_running.load(std::memory_order_acquire);
    }

    bool exclusiveActive()
    {
        return g_exclusiveActive.load(std::memory_order_relaxed);
    }

    void setExclusive(bool exclusive)
    {
        g_wantExclusive.store(exclusive, std::memory_order_relaxed);
    }

    void setVolume(float volume)
    {
        g_volume.store(volume, std::memory_order_relaxed);
    }

    void setExtraDelayMs(double ms)
    {
        g_delayTargetMs.store(std::clamp(ms, 0.0, 300.0), std::memory_order_relaxed);
    }

    double extraDelayMs()
    {
        return running() ? g_delayNowMs.load(std::memory_order_relaxed) : 0.0;
    }

    Status status()
    {
        std::lock_guard<std::mutex> lock(g_statusMutex);
        return g_status;
    }

    double outputPathLatencyMs()
    {
        if (!running())
            return 0.0;
        // Session 29: measured by the device clock once there are enough samples (notePathSample),
        // plus what the driver reports beyond it (WASAPI's stream latency: its own buffering, the
        // bus, the converter - the clock counts a frame as played when the driver has taken it);
        // until then the model - a period, the frames kept queued and the stream latency.
        const double measured = g_measuredPathMs.load(std::memory_order_relaxed);
        if (measured > 0.0)
        {
            std::lock_guard<std::mutex> lock(g_statusMutex);
            return measured + g_status.streamLatencyMs;
        }
        return modelPathLatencyMs();
    }

    double modelPathLatencyMs()
    {
        if (!running())
            return 0.0;
        std::lock_guard<std::mutex> lock(g_statusMutex);
        return 1000.0 * static_cast<double>(g_status.periodFrames + g_status.queuedFrames) / static_cast<double>(g_rate) +
               g_status.streamLatencyMs;
    }
}

#else

namespace ps2wasapi
{
    bool start(uint32_t, RenderFn) { return false; }
    void stop() {}
    bool running() { return false; }
    void setVolume(float) {}
    void setExclusive(bool) {}
    void setExtraDelayMs(double) {}
    double extraDelayMs() { return 0.0; }
    bool exclusiveActive() { return false; }
    Status status() { return Status{}; }
    double outputPathLatencyMs() { return 0.0; }
    double modelPathLatencyMs() { return 0.0; }
    bool startLoopbackProbe(ProbeHeardFn) { return false; }
    void stopLoopbackProbe() {}
}

#endif
