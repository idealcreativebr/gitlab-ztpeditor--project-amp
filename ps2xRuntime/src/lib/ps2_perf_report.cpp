#include "runtime/ps2_perf_report.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#pragma comment(lib, "advapi32.lib")
#endif
#include <cctype>

namespace perfreport
{
    namespace
    {
        struct Segment
        {
            std::string key;
            double presentMs = 0.0;
            uint64_t presents = 0, fresh = 0, repeat = 0, skip = 0;
            uint32_t windows = 0, lockedWindows = 0;
            double periodMs = 0.0;
            uint64_t gpuFrames = 0, gpuOver16 = 0;
            double gpuSumMs = 0.0, gpuMaxMs = 0.0;
            uint64_t fenceWaits = 0;
            double fenceSumMs = 0.0, fenceMaxMs = 0.0;
            double flipMs = 0.0;
            uint64_t flips = 0;
            uint64_t vblanks = 0, late8 = 0, late17 = 0;
            double maxLateMs = 0.0;
            uint64_t readbacks = 0, readbackPixels = 0, syncWaits = 0;
        };

        std::mutex g_mutex;
        std::vector<Segment> g_segments; // in the order first played
        size_t g_current = static_cast<size_t>(-1);
        std::string g_outputPath = "project-amp-perf.txt";
        std::string g_gpu, g_adapters, g_display, g_power, g_windows;
        std::vector<std::string> g_online; // clock-sync changes while online (newest last, capped)
        bool g_haveDrift = false;
        double g_driftLast = 0.0, g_driftMin = 0.0, g_driftMax = 0.0;
        std::chrono::steady_clock::time_point g_lastWrite = std::chrono::steady_clock::now();
        std::string g_highPerformanceGpu, g_powerSavingGpu, g_gpuWarning;

        std::string lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        // An OpenGL renderer string ("NVIDIA GeForce RTX 3070 Ti Laptop GPU/PCIe/SSE2") names this
        // adapter ("NVIDIA GeForce RTX 3070 Ti Laptop GPU").
        bool sameGpu(const std::string &renderer, const std::string &adapter)
        {
            if (adapter.empty())
                return false;
            std::string r = lower(renderer.substr(0, renderer.find('/')));
            const std::string a = lower(adapter);
            while (!r.empty() && r.back() == ' ')
                r.pop_back();
            return r.find(a) != std::string::npos || a.find(r) != std::string::npos;
        }

#if defined(_WIN32)
        // The adapter Windows ranks first for high performance / for power saving (DXGI 1.6),
        // hardware only; "" without DXGI 1.6 (before Windows 10 1803).
        std::string adapterByPreference(bool highPerformance)
        {
            HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
            if (dxgi == nullptr)
                return {};
            std::string name;
            using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
            if (auto create = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")))
            {
                IDXGIFactory6 *factory = nullptr;
                if (SUCCEEDED(create(__uuidof(IDXGIFactory6), reinterpret_cast<void **>(&factory))) && factory != nullptr)
                {
                    const DXGI_GPU_PREFERENCE pref = highPerformance ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE : DXGI_GPU_PREFERENCE_MINIMUM_POWER;
                    for (UINT i = 0; name.empty(); ++i)
                    {
                        IDXGIAdapter1 *adapter = nullptr;
                        if (FAILED(factory->EnumAdapterByGpuPreference(i, pref, __uuidof(IDXGIAdapter1), reinterpret_cast<void **>(&adapter))))
                            break;
                        DXGI_ADAPTER_DESC1 desc{};
                        if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0)
                        {
                            const int bytes = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
                            name.assign(static_cast<size_t>(std::max(bytes, 1) - 1), '\0');
                            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name.data(), bytes, nullptr, nullptr);
                        }
                        adapter->Release();
                    }
                    factory->Release();
                }
            }
            FreeLibrary(dxgi);
            return name;
        }
#endif

        Segment &current()
        {
            if (g_current >= g_segments.size())
            {
                g_segments.push_back(Segment{});
                g_segments.back().key = "(starting up)";
                g_current = g_segments.size() - 1;
            }
            return g_segments[g_current];
        }

        std::string format(const char *fmt, ...)
        {
            char buffer[512];
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(buffer, sizeof(buffer), fmt, args);
            va_end(args);
            return buffer;
        }

        void writeLocked()
        {
            std::ostringstream out;
            char stamp[32] = {};
            const std::time_t now = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &now);
#else
            localtime_r(&now, &tm);
#endif
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M", &tm);
            out << "Project Amp diagnostics - " << stamp << "\n"
                << "GPU (OpenGL): " << (g_gpu.empty() ? "?" : g_gpu) << "\n"
                << "Adapters: " << (g_adapters.empty() ? "?" : g_adapters) << "\n"
                << "Display: " << (g_display.empty() ? "?" : g_display) << "\n"
                << "Power: " << (g_power.empty() ? "?" : g_power) << "\n"
                << "Windows: " << (g_windows.empty() ? "?" : g_windows) << "\n";
            if (g_haveDrift)
                out << format("Game clock vs real time: %+.1f ms now (range %+.1f .. %+.1f ms)\n", g_driftLast, g_driftMin,
                              g_driftMax);
            for (const std::string &line : g_online)
                out << "Online: " << line << "\n";
            out << "\n";
            out << format("%-40s %5s %7s %6s %6s %5s %14s %6s %14s %5s %6s %s\n", "configuration", "secs",
                          "shown/s", "game/s", "repeat", "skip", "gpu ms avg/max", ">16.7", "fence avg/max",
                          "late", "rb/s", "lock");
            for (const Segment &s : g_segments)
            {
                const double secs = s.presentMs / 1000.0;
                if (secs < 1.0)
                    continue;
                const double presents = static_cast<double>(std::max<uint64_t>(1u, s.presents));
                const double gpuAvg = s.gpuFrames ? s.gpuSumMs / static_cast<double>(s.gpuFrames) : 0.0;
                const double fenceAvg = s.fenceWaits ? s.fenceSumMs / static_cast<double>(s.fenceWaits) : 0.0;
                const std::string lock = s.windows == 0 ? "-"
                                         : format("%u%% %.2fms", 100u * s.lockedWindows / s.windows, s.periodMs);
                out << format("%-40s %5.0f %7.1f %6.1f %5.1f%% %4.1f%% %7.1f/%-6.1f %5.1f%% %7.1f/%-6.1f %5llu %6.1f %s\n",
                              s.key.c_str(), secs, static_cast<double>(s.fresh + s.skip) / secs,
                              s.flipMs > 0.0 ? static_cast<double>(s.flips) * 1000.0 / s.flipMs : 0.0,
                              100.0 * static_cast<double>(s.repeat) / presents,
                              100.0 * static_cast<double>(s.skip) / presents, gpuAvg, s.gpuMaxMs,
                              s.gpuFrames ? 100.0 * static_cast<double>(s.gpuOver16) / static_cast<double>(s.gpuFrames) : 0.0,
                              fenceAvg, s.fenceMaxMs, static_cast<unsigned long long>(s.late8),
                              static_cast<double>(s.readbacks) / secs, lock.c_str());
            }
            out << "\nshown/s: distinct game frames on screen per second (60 is right). game/s: frames the game drew.\n"
                   "repeat/skip: presents that showed the same frame again / jumped a frame (judder).\n"
                   "gpu ms: GPU time per frame (over 16.7 ms cannot hold 60). fence: the CPU waiting for the GPU.\n"
                   "late: game VBlanks delivered over 8 ms late. rb/s: GPU->CPU readbacks per second. lock: frames\n"
                   "paced to the display's refresh (and the frame period).\n";
            std::ofstream file(g_outputPath, std::ios::trunc);
            file << out.str();
            g_lastWrite = std::chrono::steady_clock::now();
        }

        void maybeWriteLocked()
        {
            if (std::chrono::steady_clock::now() - g_lastWrite >= std::chrono::seconds(10))
                writeLocked();
        }
    }

    bool enabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_DIAGNOSTICS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    void setOutputPath(const std::string &path)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_outputPath = path;
    }

    void logSystem()
    {
        std::string adapters, power, windows, preference;
#if defined(_WIN32)
        // Every display adapter, and which drive a display: a laptop with a discrete GPU usually
        // has its panel on the integrated one (and the NVIDIA/AMD GPU renders through it).
        // One entry per adapter output: fold them to (adapter name, drives any display).
        std::vector<std::pair<std::wstring, bool>> found;
        for (DWORD i = 0;; ++i)
        {
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            if (!EnumDisplayDevicesW(nullptr, i, &dd, 0))
                break;
            const bool attached = (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
            auto it = std::find_if(found.begin(), found.end(), [&](const auto &f) { return f.first == dd.DeviceString; });
            if (it == found.end())
                found.emplace_back(dd.DeviceString, attached);
            else
                it->second = it->second || attached;
        }
        for (const auto &[name, drives] : found)
        {
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string utf8(static_cast<size_t>(std::max(bytes, 1) - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, utf8.data(), bytes, nullptr, nullptr);
            adapters += (adapters.empty() ? "" : "; ") + utf8 + (drives ? " [drives a display]" : "");
        }

        SYSTEM_POWER_STATUS ps{};
        if (GetSystemPowerStatus(&ps))
        {
            power = ps.ACLineStatus == 1 ? "AC power" : (ps.ACLineStatus == 0 ? "ON BATTERY" : "unknown");
            if (ps.BatteryLifePercent <= 100)
                power += format(", battery %u%%", ps.BatteryLifePercent);
            if (ps.SystemStatusFlag & 1)
                power += ", battery saver ON";
        }

        using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        {
            if (auto get = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")))
            {
                OSVERSIONINFOW v{};
                v.dwOSVersionInfoSize = sizeof(v);
                if (get(&v) == 0)
                    windows = format("%lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
            }
        }

        // Session 28: a laptop with two GPUs. Windows names its high-performance and its
        // power-saving adapter; when they differ, OpenGL may still be created on the integrated
        // one (the user's RTX 3070 Ti laptop ran on its iGPU) - the NvOptimusEnablement /
        // AmdPowerXpressRequestHighPerformance exports are only hints that newer hybrid drivers
        // may overrule with Windows' own per-app choice.
        g_highPerformanceGpu = adapterByPreference(true);
        g_powerSavingGpu = adapterByPreference(false);
        const bool hybrid = !g_highPerformanceGpu.empty() && !g_powerSavingGpu.empty() && g_highPerformanceGpu != g_powerSavingGpu;

        // Windows' per-app GPU choice (Settings > Display > Graphics) for this exe, if any.
        wchar_t module[MAX_PATH * 4] = {};
        const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
        if (length > 0u && length < std::size(module))
        {
            constexpr const wchar_t *kKey = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
            wchar_t value[256] = {};
            DWORD size = sizeof(value);
            if (RegGetValueW(HKEY_CURRENT_USER, kKey, module, RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS)
            {
                const std::wstring v(value);
                preference = v.find(L"GpuPreference=2") != std::wstring::npos   ? "high performance"
                             : v.find(L"GpuPreference=1") != std::wstring::npos ? "POWER SAVING"
                                                                                : "let Windows decide";
            }
            else if (hybrid && !(std::getenv("PS2X_GPU_PREFERENCE") && *std::getenv("PS2X_GPU_PREFERENCE") == '0'))
            {
                // Nothing chosen for this exe yet: choose the high-performance GPU, as the player
                // would in Settings > Display > Graphics (and can change there). Read when the
                // OpenGL driver loads - the window is made after this.
                HKEY key = nullptr;
                if (RegCreateKeyExW(HKEY_CURRENT_USER, kKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS)
                {
                    const wchar_t *data = L"GpuPreference=2;";
                    if (RegSetValueExW(key, module, 0, REG_SZ, reinterpret_cast<const BYTE *>(data),
                                       static_cast<DWORD>((wcslen(data) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS)
                        preference = "high performance (set now by Project Amp)";
                    RegCloseKey(key);
                }
            }
        }
#endif
        std::fprintf(stderr, "[system] adapters: %s\n", adapters.empty() ? "?" : adapters.c_str());
        if (!g_highPerformanceGpu.empty() && g_highPerformanceGpu != g_powerSavingGpu)
            std::fprintf(stderr, "[system] two GPUs: high performance %s, power saving %s\n", g_highPerformanceGpu.c_str(),
                         g_powerSavingGpu.c_str());
        std::fprintf(stderr, "[system] power: %s | Windows %s%s%s\n", power.empty() ? "?" : power.c_str(),
                     windows.empty() ? "?" : windows.c_str(), preference.empty() ? "" : " | Windows graphics setting: ",
                     preference.c_str());
        std::lock_guard<std::mutex> lock(g_mutex);
        g_adapters = adapters;
        g_power = power;
        g_windows = windows + (preference.empty() ? "" : " (graphics setting for this app: " + preference + ")");
    }

    void setGpu(const char *vendor, const char *renderer, const char *version)
    {
        const std::string text = std::string(renderer ? renderer : "?") + " | " + (version ? version : "?") + " | " +
                                 (vendor ? vendor : "?");
        std::fprintf(stderr, "[system] OpenGL renderer: %s\n", text.c_str());
        // Session 28: on a two-GPU machine, did OpenGL land on the fast one?
        std::string warning;
        if (renderer != nullptr && !g_highPerformanceGpu.empty() && g_highPerformanceGpu != g_powerSavingGpu &&
            sameGpu(renderer, g_powerSavingGpu) && !sameGpu(renderer, g_highPerformanceGpu))
        {
            warning = "The game is running on " + g_powerSavingGpu + ", not " + g_highPerformanceGpu +
                      ". In Windows: Settings > System > Display > Graphics > Project Amp > High performance (or the "
                      "NVIDIA / AMD control panel), then start the game again.";
            std::fprintf(stderr, "[system] WARNING: OpenGL is on the power-saving GPU (%s), not %s\n",
                         g_powerSavingGpu.c_str(), g_highPerformanceGpu.c_str());
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_gpu = text;
        g_gpuWarning = warning;
    }

    std::string gpuWarning()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_gpuWarning;
    }

    std::string gpuInUse()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_gpu;
    }

    void setDisplay(int width, int height, int refreshHz, const char *monitorName)
    {
        const std::string text = format("%s %dx%d @ %d Hz", monitorName && *monitorName ? monitorName : "monitor",
                                        width, height, refreshHz);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (text == g_display)
            return;
        g_display = text;
        std::fprintf(stderr, "[system] display: %s\n", text.c_str());
    }

    void setConfig(const char *windowMode, int width, int height, uint32_t scale, bool vsync)
    {
        // Main thread, every frame: a new configuration counts once it has held for a second (a
        // window being resized passes through many sizes).
        static std::string s_pending;
        static int s_held = 0;
        static std::string s_committed;
        const std::string key = format("%s %dx%d x%u vsync %s", windowMode, width, height, scale, vsync ? "on" : "off");
        if (key != s_pending)
        {
            s_pending = key;
            s_held = 0;
            return;
        }
        if (++s_held != 60 || key == s_committed)
            return;
        s_committed = key;
        std::fprintf(stderr, "[settings] %s\n", key.c_str());
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = std::find_if(g_segments.begin(), g_segments.end(), [&](const Segment &s) { return s.key == key; });
        if (it == g_segments.end())
        {
            g_segments.push_back(Segment{});
            g_segments.back().key = key;
            g_current = g_segments.size() - 1;
        }
        else
            g_current = static_cast<size_t>(it - g_segments.begin());
    }

    void addPresent(double windowMs, uint32_t presents, uint32_t fresh, uint32_t repeat, uint32_t skip, bool locked,
                    double periodMs)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        Segment &s = current();
        s.presentMs += windowMs;
        s.presents += presents;
        s.fresh += fresh;
        s.repeat += repeat;
        s.skip += skip;
        ++s.windows;
        if (locked)
        {
            ++s.lockedWindows;
            s.periodMs = periodMs;
        }
        maybeWriteLocked();
    }

    void addGpuTime(uint32_t frames, double sumMs, double maxMs, uint32_t over16)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        Segment &s = current();
        s.gpuFrames += frames;
        s.gpuSumMs += sumMs;
        s.gpuMaxMs = std::max(s.gpuMaxMs, maxMs);
        s.gpuOver16 += over16;
    }

    void addFence(uint32_t waits, double sumMs, double maxMs)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        Segment &s = current();
        s.fenceWaits += waits;
        s.fenceSumMs += sumMs;
        s.fenceMaxMs = std::max(s.fenceMaxMs, maxMs);
    }

    void addFlips(double windowMs, uint64_t flips)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        Segment &s = current();
        s.flipMs += windowMs;
        s.flips += flips;
    }

    void addVblank(uint32_t count, uint32_t late8, uint32_t late17, double maxLateMs)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        Segment &s = current();
        s.vblanks += count;
        s.late8 += late8;
        s.late17 += late17;
        s.maxLateMs = std::max(s.maxLateMs, maxLateMs);
    }

    void addReadbacks(uint64_t writebacks, uint64_t pixels, uint64_t syncWaits)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        Segment &s = current();
        s.readbacks += writebacks;
        s.readbackPixels += pixels;
        s.syncWaits += syncWaits;
    }

    void setOnline(const std::string &line)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_online.push_back(line);
        if (g_online.size() > 40u)
            g_online.erase(g_online.begin());
    }

    void addClockDrift(double driftMs)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_driftMin = g_haveDrift ? std::min(g_driftMin, driftMs) : driftMs;
        g_driftMax = g_haveDrift ? std::max(g_driftMax, driftMs) : driftMs;
        g_driftLast = driftMs;
        g_haveDrift = true;
    }

    void flush()
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        writeLocked();
    }
}
