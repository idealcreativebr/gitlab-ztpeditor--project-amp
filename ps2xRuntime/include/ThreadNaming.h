#pragma once

#include <cstdio>
#include <string_view>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WINAPI
#define WINAPI __stdcall
#endif

extern "C"
{
    typedef void *HANDLE;
    typedef void *HMODULE;
    typedef const wchar_t *PCWSTR;
    typedef long HRESULT;

    __declspec(dllimport) HMODULE WINAPI GetModuleHandleW(const wchar_t *lpModuleName);
    __declspec(dllimport) void *WINAPI GetProcAddress(HMODULE hModule, const char *lpProcName);
    __declspec(dllimport) HANDLE WINAPI GetCurrentThread(void);
    __declspec(dllimport) unsigned long WINAPI GetCurrentThreadId(void);
}
#elif defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#endif

// PS2X_THREAD_STATS (runtime/ps2_thread_stats.h, session 20): every named thread is sampled.
void ps2ThreadStatsRegisterCurrent(const char *name);

namespace ThreadNaming
{
    inline void SetCurrentThreadName(std::string_view name)
    {
#if defined(_WIN32) 
        using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);

        HMODULE kernel32 = ::GetModuleHandleW(L"Kernel32.dll");
        auto setThreadDescription =
            reinterpret_cast<SetThreadDescriptionFn>(::GetProcAddress(kernel32, "SetThreadDescription"));

        if (setThreadDescription)
        {
            std::wstring wname(name.begin(), name.end());
            setThreadDescription(::GetCurrentThread(), wname.c_str());
        }

        // The ETW sampling profiler (Amplitude/etw_profile.ps1) attributes samples by thread id,
        // and `xperf -a process` does not list threads, so every named thread announces its own id.
        std::fprintf(stderr, "[thread] %.*s tid=%lu\n", static_cast<int>(name.size()), name.data(),
                     ::GetCurrentThreadId());
        std::fflush(stderr);
        ps2ThreadStatsRegisterCurrent(std::string(name).c_str());

#elif defined(__APPLE__)
        pthread_setname_np(name.data());

#elif defined(__linux__)
        pthread_setname_np(pthread_self(), name.data());
#endif
    }
}
