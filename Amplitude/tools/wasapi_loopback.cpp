// WASAPI loopback recorder (session 20): captures what the default playback device actually plays,
// after every buffer, glitch and resample on the way - the thing PS2X_AUDIO_RECORD (which records
// the mixer's output inside the callback) cannot see. movie_audio_diff.py then compares it with the
// disc's PCM.
//
// Build: cl /nologo /O2 /EHsc wasapi_loopback.cpp ole32.lib
// Usage: wasapi_loopback.exe <out.wav> <seconds> [float]
// Writes 16-bit PCM (or, with "float", the engine's 32-bit float samples unrounded - session 21: a
// clipped source keeps its flat tops exactly), the first two channels, at the device's mix rate.
// Prints the mix format and how many packets the engine flagged as discontinuous (a capture-side
// glitch, which would make the recording itself suspect).

#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
    void writeU32(FILE *f, uint32_t v) { std::fwrite(&v, 4, 1, f); }
    void writeU16(FILE *f, uint16_t v) { std::fwrite(&v, 2, 1, f); }

    void writeWav(const char *path, const std::vector<int16_t> &pcm, uint32_t rate)
    {
        FILE *f = std::fopen(path, "wb");
        if (!f)
        {
            std::fprintf(stderr, "cannot write %s\n", path);
            std::exit(1);
        }
        const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 2u);
        std::fwrite("RIFF", 1, 4, f);
        writeU32(f, 36u + bytes);
        std::fwrite("WAVEfmt ", 1, 8, f);
        writeU32(f, 16u);
        writeU16(f, 1u);
        writeU16(f, 2u);
        writeU32(f, rate);
        writeU32(f, rate * 4u);
        writeU16(f, 4u);
        writeU16(f, 16u);
        std::fwrite("data", 1, 4, f);
        writeU32(f, bytes);
        std::fwrite(pcm.data(), 2, pcm.size(), f);
        std::fclose(f);
    }

    void writeWavFloat(const char *path, const std::vector<float> &pcm, uint32_t rate)
    {
        FILE *f = std::fopen(path, "wb");
        if (!f)
        {
            std::fprintf(stderr, "cannot write %s\n", path);
            std::exit(1);
        }
        const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 4u);
        std::fwrite("RIFF", 1, 4, f);
        writeU32(f, 36u + bytes);
        std::fwrite("WAVEfmt ", 1, 8, f);
        writeU32(f, 16u);
        writeU16(f, 3u); // WAVE_FORMAT_IEEE_FLOAT
        writeU16(f, 2u);
        writeU32(f, rate);
        writeU32(f, rate * 8u);
        writeU16(f, 8u);
        writeU16(f, 32u);
        std::fwrite("data", 1, 4, f);
        writeU32(f, bytes);
        std::fwrite(pcm.data(), 4, pcm.size(), f);
        std::fclose(f);
    }
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "usage: wasapi_loopback <out.wav> <seconds>\n");
        return 2;
    }
    const double seconds = std::atof(argv[2]);
    const bool writeFloat = argc > 3 && std::strcmp(argv[3], "float") == 0;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMMDeviceEnumerator *enumerator = nullptr;
    IMMDevice *device = nullptr;
    IAudioClient *client = nullptr;
    IAudioCaptureClient *capture = nullptr;
    WAVEFORMATEX *format = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void **>(&enumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) ||
        FAILED(client->GetMixFormat(&format)))
    {
        std::fprintf(stderr, "no default render device\n");
        return 1;
    }
    IPropertyStore *props = nullptr;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)))
    {
        PROPVARIANT name;
        PropVariantInit(&name);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR)
            std::printf("device: %ls\n", name.pwszVal);
        PropVariantClear(&name);
        props->Release();
    }
    bool isFloat = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE)
    {
        const WAVEFORMATEXTENSIBLE *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(format);
        static const GUID kFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
        isFloat = IsEqualGUID(ext->SubFormat, kFloat) != 0;
    }
    std::printf("mix format: %lu Hz, %u ch, %u bits, %s\n", format->nSamplesPerSec, format->nChannels,
                format->wBitsPerSample, isFloat ? "float" : "int");
    std::fflush(stdout);
    if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 10000000, 0, format, nullptr)) ||
        FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(&capture))))
    {
        std::fprintf(stderr, "loopback initialize failed\n");
        return 1;
    }

    const uint32_t rate = format->nSamplesPerSec;
    const uint32_t channels = format->nChannels;
    const uint64_t wanted = static_cast<uint64_t>(seconds * rate);
    std::vector<int16_t> pcm;
    pcm.reserve(static_cast<size_t>(wanted * 2u));
    std::vector<float> pcmFloat;
    if (writeFloat)
        pcmFloat.reserve(static_cast<size_t>(wanted * 2u));
    uint64_t discontinuities = 0, silentPackets = 0, packets = 0;
    client->Start();
    // Loopback only delivers packets while something plays, so stop on the wall clock as well.
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000.0);
    while (pcm.size() / 2u < wanted && GetTickCount64() < deadline)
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
            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            if (silent)
                ++silentPackets;
            for (UINT32 i = 0; i < frames; ++i)
            {
                for (uint32_t c = 0; c < 2u; ++c)
                {
                    const uint32_t src = std::min(c, channels - 1u);
                    int16_t value = 0;
                    float exact = 0.0f;
                    if (!silent)
                    {
                        if (isFloat && format->wBitsPerSample == 32)
                        {
                            const float v = reinterpret_cast<const float *>(data)[i * channels + src];
                            exact = v;
                            value = static_cast<int16_t>(std::clamp(v * 32767.0f, -32768.0f, 32767.0f));
                        }
                        else if (format->wBitsPerSample == 16)
                            value = reinterpret_cast<const int16_t *>(data)[i * channels + src];
                        else if (format->wBitsPerSample == 32)
                            value = static_cast<int16_t>(reinterpret_cast<const int32_t *>(data)[i * channels + src] >> 16);
                        if (!(isFloat && format->wBitsPerSample == 32))
                            exact = static_cast<float>(value) / 32768.0f;
                    }
                    pcm.push_back(value);
                    if (writeFloat)
                        pcmFloat.push_back(exact);
                }
            }
            capture->ReleaseBuffer(frames);
        }
    }
    client->Stop();
    if (writeFloat)
        writeWavFloat(argv[1], pcmFloat, rate);
    else
        writeWav(argv[1], pcm, rate);
    std::printf("captured %.1f s: %llu packets, %llu silent, %llu discontinuities\n",
                static_cast<double>(pcm.size() / 2u) / rate, (unsigned long long)packets,
                (unsigned long long)silentPackets, (unsigned long long)discontinuities);
    CoTaskMemFree(format);
    capture->Release();
    client->Release();
    device->Release();
    enumerator->Release();
    CoUninitialize();
    return 0;
}
