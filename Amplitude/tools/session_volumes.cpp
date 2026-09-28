// Lists the default playback device's audio sessions with their process and volume (session 20):
// a loopback recording is scaled by the endpoint volume AND each app's own mixer volume, so
// comparing two apps' recordings needs both. Build: cl /nologo /O2 /EHsc session_volumes.cpp ole32.lib
#define NOMINMAX
#include <windows.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <psapi.h>

#include <cstdio>

int main()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *enumerator = nullptr;
    IMMDevice *device = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void **>(&enumerator))) ||
        FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)))
        return 1;
    IAudioEndpointVolume *endpoint = nullptr;
    if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&endpoint))))
    {
        float scalar = 0.0f, db = 0.0f;
        endpoint->GetMasterVolumeLevelScalar(&scalar);
        endpoint->GetMasterVolumeLevel(&db);
        std::printf("endpoint volume: scalar %.4f (%.2f dB)\n", scalar, db);
        endpoint->Release();
    }
    IAudioSessionManager2 *manager = nullptr;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&manager))))
        return 1;
    IAudioSessionEnumerator *sessions = nullptr;
    manager->GetSessionEnumerator(&sessions);
    int count = 0;
    sessions->GetCount(&count);
    for (int i = 0; i < count; ++i)
    {
        IAudioSessionControl *control = nullptr;
        if (FAILED(sessions->GetSession(i, &control)))
            continue;
        IAudioSessionControl2 *control2 = nullptr;
        ISimpleAudioVolume *volume = nullptr;
        control->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void **>(&control2));
        control->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void **>(&volume));
        DWORD pid = 0;
        if (control2)
            control2->GetProcessId(&pid);
        char name[MAX_PATH] = "?";
        if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid))
        {
            DWORD size = MAX_PATH;
            QueryFullProcessImageNameA(process, 0, name, &size);
            CloseHandle(process);
        }
        float level = -1.0f;
        BOOL mute = FALSE;
        if (volume)
        {
            volume->GetMasterVolume(&level);
            volume->GetMute(&mute);
        }
        AudioSessionState state = AudioSessionStateInactive;
        control->GetState(&state);
        std::printf("session pid %5lu  volume %.4f%s  %s  %s\n", pid, level, mute ? " (muted)" : "",
                    state == AudioSessionStateActive ? "active  " : "inactive", name);
        if (volume)
            volume->Release();
        if (control2)
            control2->Release();
        control->Release();
    }
    sessions->Release();
    manager->Release();
    device->Release();
    enumerator->Release();
    CoUninitialize();
    return 0;
}
