// PS2X_THREAD_STATS - see runtime/ps2_thread_stats.h. Its own translation unit because it needs
// <windows.h>, which cannot share one with raylib.

#include "runtime/ps2_thread_stats.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    bool threadStatsEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_THREAD_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

#if defined(_WIN32)
    struct Entry
    {
        std::string name;
        HANDLE handle = nullptr;
        uint64_t lastCpu100ns = 0;
    };
    std::mutex g_mutex;
    std::vector<Entry> g_threads;
    std::chrono::steady_clock::time_point g_windowStart = std::chrono::steady_clock::now();

    uint64_t cpuTime100ns(HANDLE handle)
    {
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetThreadTimes(handle, &created, &exited, &kernel, &user))
            return 0;
        const uint64_t k = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
        const uint64_t u = (static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
        return k + u;
    }
#endif
}

void ps2ThreadStatsRegisterCurrent(const char *name)
{
#if defined(_WIN32)
    if (!threadStatsEnabled())
        return;
    HANDLE handle = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &handle,
                         THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0))
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    Entry e;
    e.name = name;
    e.handle = handle;
    e.lastCpu100ns = cpuTime100ns(handle);
    g_threads.push_back(std::move(e));
#else
    (void)name;
#endif
}

void ps2ThreadStatsTick()
{
#if defined(_WIN32)
    if (!threadStatsEnabled())
        return;
    const auto now = std::chrono::steady_clock::now();
    const double wallMs = std::chrono::duration<double, std::milli>(now - g_windowStart).count();
    if (wallMs < 2000.0)
        return;
    g_windowStart = now;
    std::string line = "[threads]";
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Entry &e : g_threads)
    {
        const uint64_t cpu = cpuTime100ns(e.handle);
        const double busyMs = static_cast<double>(cpu - e.lastCpu100ns) / 1.0e4;
        e.lastCpu100ns = cpu;
        char part[96];
        std::snprintf(part, sizeof(part), " %s=%.0f%%", e.name.c_str(), 100.0 * busyMs / wallMs);
        line += part;
    }
    std::fprintf(stderr, "%s (of one core, %.0f ms)\n", line.c_str(), wallMs);
#endif
}
