// Per-process WASAPI loopback recorder (session 21): captures ONLY what one process (and its
// children) plays - AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK, Windows 10 2004+ - so a capture of
// PCSX2 or our runner is not mixed with whatever else the machine is playing (wasapi_loopback.exe
// records the whole device).
//
// Build: cl /nologo /O2 /EHsc /std:c++17 process_loopback.cpp ole32.lib mmdevapi.lib
// Usage: process_loopback.exe <pid> <out.wav> <seconds>
// Writes 32-bit float stereo at 48 kHz (the format is ours to pick: the engine converts).

#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace
{
    class Completion : public IActivateAudioInterfaceCompletionHandler, public IAgileObject
    {
    public:
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HRESULT result = E_FAIL;
        IAudioClient *client = nullptr;

        STDMETHODIMP QueryInterface(REFIID riid, void **ppv) override
        {
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler))
                *ppv = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
            else if (riid == __uuidof(IAgileObject))
                *ppv = static_cast<IAgileObject *>(this);
            else
            {
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            return S_OK;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return 2; }
        STDMETHODIMP_(ULONG) Release() override { return 1; }
        STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation *op) override
        {
            HRESULT activateResult = E_FAIL;
            IUnknown *unknown = nullptr;
            if (SUCCEEDED(op->GetActivateResult(&activateResult, &unknown)) && SUCCEEDED(activateResult) && unknown)
            {
                result = unknown->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void **>(&client));
                unknown->Release();
            }
            else
                result = FAILED(activateResult) ? activateResult : E_FAIL;
            SetEvent(done);
            return S_OK;
        }
    };

    void writeU32(FILE *f, uint32_t v) { std::fwrite(&v, 4, 1, f); }
    void writeU16(FILE *f, uint16_t v) { std::fwrite(&v, 2, 1, f); }
}

int main(int argc, char **argv)
{
    if (argc < 4)
    {
        std::fprintf(stderr, "usage: process_loopback <pid> <out.wav> <seconds>\n");
        return 2;
    }
    const DWORD pid = static_cast<DWORD>(std::strtoul(argv[1], nullptr, 10));
    const double seconds = std::atof(argv[3]);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    AUDIOCLIENT_ACTIVATION_PARAMS params = {};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT activate = {};
    activate.vt = VT_BLOB;
    activate.blob.cbSize = sizeof(params);
    activate.blob.pBlobData = reinterpret_cast<BYTE *>(&params);

    Completion completion;
    IActivateAudioInterfaceAsyncOperation *op = nullptr;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &activate,
                                             &completion, &op);
    if (FAILED(hr))
    {
        std::fprintf(stderr, "ActivateAudioInterfaceAsync failed 0x%08lX\n", hr);
        return 1;
    }
    WaitForSingleObject(completion.done, 10000);
    if (FAILED(completion.result) || completion.client == nullptr)
    {
        std::fprintf(stderr, "process loopback activation failed 0x%08lX\n", completion.result);
        return 1;
    }
    IAudioClient *client = completion.client;

    WAVEFORMATEX format = {};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = 2;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 32;
    format.nBlockAlign = 8;
    format.nAvgBytesPerSec = 48000 * 8;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                            10000000, 0, &format, nullptr);
    IAudioCaptureClient *capture = nullptr;
    if (FAILED(hr) || FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(&capture))))
    {
        std::fprintf(stderr, "initialize failed 0x%08lX\n", hr);
        return 1;
    }
    std::printf("process %lu: capturing 48000 Hz float stereo for %.1f s\n", pid, seconds);
    std::fflush(stdout);

    std::vector<float> pcm;
    const uint64_t wanted = static_cast<uint64_t>(seconds * 48000.0);
    pcm.reserve(static_cast<size_t>(wanted * 2u));
    uint64_t packets = 0, silent = 0, discontinuities = 0;
    client->Start();
    const ULONGLONG start = GetTickCount64();
    const ULONGLONG deadline = start + static_cast<ULONGLONG>(seconds * 1000.0);
    while (GetTickCount64() < deadline)
    {
        Sleep(5);
        UINT32 next = 0;
        while (SUCCEEDED(capture->GetNextPacketSize(&next)) && next != 0)
        {
            BYTE *data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr)))
                break;
            ++packets;
            if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)
                ++discontinuities;
            const bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            if (isSilent)
                ++silent;
            const float *f = reinterpret_cast<const float *>(data);
            for (UINT32 i = 0; i < frames * 2u; ++i)
                pcm.push_back(isSilent ? 0.0f : f[i]);
            capture->ReleaseBuffer(frames);
        }
        // A process loopback delivers nothing while the process is silent: pad with silence so the
        // file stays on the wall clock (alignment between captures depends on it).
        const uint64_t due = static_cast<uint64_t>((GetTickCount64() - start) * 48ull);
        if (pcm.size() / 2u + 4800u < due)
            pcm.resize(static_cast<size_t>(due) * 2u, 0.0f);
    }
    client->Stop();

    FILE *out = std::fopen(argv[2], "wb");
    if (!out)
    {
        std::fprintf(stderr, "cannot write %s\n", argv[2]);
        return 1;
    }
    const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 4u);
    std::fwrite("RIFF", 1, 4, out);
    writeU32(out, 36u + bytes);
    std::fwrite("WAVEfmt ", 1, 8, out);
    writeU32(out, 16u);
    writeU16(out, 3u);
    writeU16(out, 2u);
    writeU32(out, 48000u);
    writeU32(out, 48000u * 8u);
    writeU16(out, 8u);
    writeU16(out, 32u);
    std::fwrite("data", 1, 4, out);
    writeU32(out, bytes);
    std::fwrite(pcm.data(), 4, pcm.size(), out);
    std::fclose(out);
    std::printf("captured %.1f s: %llu packets, %llu silent, %llu discontinuities\n",
                static_cast<double>(pcm.size() / 2u) / 48000.0, (unsigned long long)packets,
                (unsigned long long)silent, (unsigned long long)discontinuities);
    capture->Release();
    client->Release();
    if (op)
        op->Release();
    CoUninitialize();
    return 0;
}
