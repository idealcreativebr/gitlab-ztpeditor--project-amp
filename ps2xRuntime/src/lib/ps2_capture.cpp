// PERFORMANCE CAPTURE - see runtime/ps2_capture.h. Its own translation unit: it needs <windows.h>,
// DXGI, PDH and the power APIs, none of which may share one with raylib.

#include "runtime/ps2_capture.h"
#include "runtime/ps2_latency.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <dxgi1_6.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <powrprof.h>
#include <dbghelp.h>
#include <fcntl.h>
#include <intrin.h>
#include <io.h>
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace capture
{
#if defined(_WIN32)
    namespace
    {
        // ---- small helpers -----------------------------------------------------------------------
        int64_t nowNs()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        std::string format(const char *fmt, ...)
        {
            char buffer[1024];
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(buffer, sizeof(buffer), fmt, args);
            va_end(args);
            return buffer;
        }

        std::string utf8(const wchar_t *text, int length = -1)
        {
            if (text == nullptr)
                return {};
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
            if (bytes <= 0)
                return {};
            std::string out(static_cast<size_t>(bytes), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), bytes, nullptr, nullptr);
            if (length < 0 && !out.empty() && out.back() == '\0')
                out.pop_back();
            return out;
        }

        std::wstring wide(const std::string &text)
        {
            const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
            if (count <= 0)
                return {};
            std::wstring out(static_cast<size_t>(count), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), count);
            out.pop_back();
            return out;
        }

        std::string trim(std::string s)
        {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
                s.pop_back();
            size_t i = 0;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
                ++i;
            return s.substr(i);
        }

        std::string csvField(std::string s)
        {
            for (char &c : s)
                if (c == ',' || c == '"' || c == '\n' || c == '\r')
                    c = ' ';
            return s;
        }

        bool regDword(HKEY root, const wchar_t *key, const wchar_t *value, DWORD &out)
        {
            DWORD size = sizeof(out);
            return RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &out, &size) == ERROR_SUCCESS;
        }

        std::string regString(HKEY root, const wchar_t *key, const wchar_t *value)
        {
            wchar_t buffer[512] = {};
            DWORD size = sizeof(buffer);
            if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS)
                return {};
            return utf8(buffer);
        }

        std::string moduleBaseName(HMODULE module)
        {
            wchar_t path[MAX_PATH * 2] = {};
            if (GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path))) == 0)
                return "?";
            const wchar_t *slash = wcsrchr(path, L'\\');
            return utf8(slash ? slash + 1 : path);
        }

        std::string moduleOfAddress(const void *address, uintptr_t *offset = nullptr)
        {
            HMODULE module = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<LPCWSTR>(address), &module) ||
                module == nullptr)
                return "?";
            if (offset != nullptr)
                *offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module);
            return moduleBaseName(module);
        }

        using GetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
        using SetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
        GetThreadDescriptionFn getThreadDescription()
        {
            static const auto s_fn = reinterpret_cast<GetThreadDescriptionFn>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
            return s_fn;
        }

        std::string threadDescription(HANDLE thread)
        {
            std::string name;
            if (auto get = getThreadDescription())
            {
                PWSTR text = nullptr;
                if (SUCCEEDED(get(thread, &text)) && text != nullptr)
                {
                    name = utf8(text);
                    LocalFree(text);
                }
            }
            return name;
        }

        // ---- NT queries ------------------------------------------------------------------------
        struct UStr
        {
            USHORT Length, MaximumLength;
            PWSTR Buffer;
        };
        struct SpThread // SYSTEM_THREAD_INFORMATION (x64)
        {
            LARGE_INTEGER KernelTime, UserTime, CreateTime;
            ULONG WaitTime;
            PVOID StartAddress;
            HANDLE UniqueProcess, UniqueThread;
            LONG Priority, BasePriority;
            ULONG ContextSwitches, ThreadState, WaitReason;
        };
        struct SpProcess // SYSTEM_PROCESS_INFORMATION (x64)
        {
            ULONG NextEntryOffset, NumberOfThreads;
            LARGE_INTEGER WorkingSetPrivateSize;
            ULONG HardFaultCount, NumberOfThreadsHighWatermark;
            ULONGLONG CycleTime;
            LARGE_INTEGER CreateTime, UserTime, KernelTime;
            UStr ImageName;
            LONG BasePriority;
            HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
            ULONG HandleCount, SessionId;
            ULONG_PTR UniqueProcessKey;
            SIZE_T PeakVirtualSize, VirtualSize;
            ULONG PageFaultCount;
            SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
                QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivatePageCount;
            LARGE_INTEGER ReadOperationCount, WriteOperationCount, OtherOperationCount, ReadTransferCount,
                WriteTransferCount, OtherTransferCount;
        };
        struct SpCpu // SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION
        {
            LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
            ULONG InterruptCount;
        };
        static_assert(sizeof(void *) != 8 || sizeof(SpThread) == 80, "SYSTEM_THREAD_INFORMATION layout");
        static_assert(sizeof(void *) != 8 || sizeof(SpProcess) == 256, "SYSTEM_PROCESS_INFORMATION layout");

        using NtQuerySystemInformationFn = LONG(NTAPI *)(ULONG, PVOID, ULONG, PULONG);
        using NtQueryInformationThreadFn = LONG(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        using NtQueryTimerResolutionFn = LONG(NTAPI *)(PULONG, PULONG, PULONG);
        template <typename Fn>
        Fn ntdll(const char *name)
        {
            return reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
        }

        uint64_t li(const LARGE_INTEGER &v) { return static_cast<uint64_t>(v.QuadPart); }

        // ---- state -----------------------------------------------------------------------------
        std::atomic<bool> g_on{false};
        std::atomic<bool> g_finished{false};
        std::string g_folder;
        std::wstring g_folderW;
        int64_t g_startNs = 0;
        std::string g_profile; // %USERPROFILE%, masked in everything written
        std::string g_startedLocal;
        DWORD g_pid = 0;
        uint32_t g_logicalCpus = 1;

        double secondsNow() { return static_cast<double>(nowNs() - g_startNs) * 1e-9; }

        std::string mask(std::string text)
        {
            if (g_profile.size() < 4)
                return text;
            for (size_t at = 0;;)
            {
                size_t found = std::string::npos;
                for (size_t i = at; i + g_profile.size() <= text.size(); ++i)
                    if (_strnicmp(text.c_str() + i, g_profile.c_str(), g_profile.size()) == 0)
                    {
                        found = i;
                        break;
                    }
                if (found == std::string::npos)
                    return text;
                text.replace(found, g_profile.size(), "%USERPROFILE%");
                at = found + 13;
            }
        }

        HANDLE openOut(const wchar_t *name, bool append = false)
        {
            const std::wstring path = g_folderW + L"\\" + name;
            return CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }

        void writeAll(HANDLE file, const std::string &text)
        {
            if (file == INVALID_HANDLE_VALUE || text.empty())
                return;
            DWORD written = 0;
            WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        }

        void writeFile(const wchar_t *name, const std::string &text)
        {
            HANDLE file = openOut(name);
            writeAll(file, text);
            if (file != INVALID_HANDLE_VALUE)
                CloseHandle(file);
        }

        // ---- the log: stderr -> a pipe -> stamped lines ---------------------------------------
        HANDLE g_pipeRead = nullptr;
        HANDLE g_logFile = INVALID_HANDLE_VALUE;
        std::mutex g_logFileMutex;
        HANDLE g_logThread = nullptr;

        void logWrite(const std::string &text)
        {
            std::lock_guard<std::mutex> lock(g_logFileMutex);
            writeAll(g_logFile, text);
        }

        DWORD WINAPI logThreadMain(void *)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            nameThisThread("CaptureLog");
            std::string pending, out;
            std::vector<char> buffer(1 << 16);
            uint32_t linesThisSecond = 0, dropped = 0;
            int64_t secondStart = nowNs();
            for (;;)
            {
                DWORD got = 0;
                if (!ReadFile(g_pipeRead, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) || got == 0)
                    break;
                const int64_t now = nowNs();
                if (now - secondStart >= 1000000000ll)
                {
                    if (dropped != 0u)
                        out += format("[%9.3f] [capture] %u log lines dropped (more than 4000 in a second)\n",
                                      static_cast<double>(now - g_startNs) * 1e-9, dropped);
                    secondStart = now;
                    linesThisSecond = dropped = 0;
                }
                pending.append(buffer.data(), got);
                const std::string stamp = format("[%9.3f] ", static_cast<double>(now - g_startNs) * 1e-9);
                size_t begin = 0;
                for (;;)
                {
                    const size_t nl = pending.find('\n', begin);
                    if (nl == std::string::npos)
                        break;
                    size_t end = nl;
                    if (end > begin && pending[end - 1] == '\r')
                        --end;
                    if (++linesThisSecond <= 4000u)
                        out += stamp + mask(pending.substr(begin, end - begin)) + "\n";
                    else
                        ++dropped;
                    begin = nl + 1;
                }
                pending.erase(0, begin);
                if (pending.size() > (1u << 16))
                {
                    out += stamp + mask(pending) + "\n";
                    pending.clear();
                }
                logWrite(out);
                out.clear();
            }
            if (!pending.empty())
                logWrite(format("[%9.3f] ", secondsNow()) + mask(pending) + "\n");
            return 0;
        }

        bool redirectStderr()
        {
            HANDLE readEnd = nullptr, writeEnd = nullptr;
            if (!CreatePipe(&readEnd, &writeEnd, nullptr, 1u << 20))
                return false;
            std::fflush(stderr);
            int target = _fileno(stderr);
            if (target < 0)
            {
                FILE *ignored = nullptr;
                freopen_s(&ignored, "NUL", "w", stderr);
                target = _fileno(stderr);
            }
            const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(writeEnd), _O_WRONLY | _O_BINARY);
            if (target < 0 || fd < 0 || _dup2(fd, target) != 0)
            {
                if (fd >= 0)
                    _close(fd);
                else
                    CloseHandle(writeEnd);
                CloseHandle(readEnd);
                return false;
            }
            _close(fd); // the duplicate on stderr's descriptor stays
            std::setvbuf(stderr, nullptr, _IONBF, 0);
            g_pipeRead = readEnd;
            g_logThread = CreateThread(nullptr, 0, logThreadMain, nullptr, 0, nullptr);
            return g_logThread != nullptr;
        }

        void drainLog()
        {
            if (g_logThread == nullptr)
                return;
            std::fflush(stderr);
            // Point stderr at NUL: that closes the pipe's last write end, the reader sees its end.
            const int target = _fileno(stderr);
            const int nul = _open("NUL", _O_WRONLY | _O_BINARY);
            if (target >= 0 && nul >= 0)
            {
                _dup2(nul, target);
                _close(nul);
            }
            WaitForSingleObject(g_logThread, 3000);
            CloseHandle(g_logThread);
            g_logThread = nullptr;
        }

        // ---- system.txt ------------------------------------------------------------------------
        std::mutex g_sysMutex;
        std::vector<std::pair<std::string, std::string>> g_sections; // title, body
        std::string g_shortCpu, g_shortMemory, g_shortGpu, g_shortDisplay, g_shortWindows, g_shortPower, g_shortDisc;

        void setSection(const std::string &title, const std::string &body)
        {
            std::lock_guard<std::mutex> lock(g_sysMutex);
            auto it = std::find_if(g_sections.begin(), g_sections.end(), [&](const auto &s) { return s.first == title; });
            if (it != g_sections.end())
                it->second = body;
            else
                g_sections.emplace_back(title, body);
            std::string text = "Project Amp performance capture - the machine\nStarted " + g_startedLocal + "\n";
            for (const auto &[t, b] : g_sections)
                text += "\n[" + t + "]\n" + b;
            writeFile(L"system.txt", mask(text));
        }

        std::string cpuSection(std::string &shortText)
        {
            std::string out;
            int regs[4] = {};
            __cpuid(regs, 0);
            const int maxLeaf = regs[0];
            char vendor[13] = {};
            std::memcpy(vendor, &regs[1], 4);
            std::memcpy(vendor + 4, &regs[3], 4);
            std::memcpy(vendor + 8, &regs[2], 4);
            char brand[49] = {};
            __cpuid(regs, static_cast<int>(0x80000000u));
            if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
                for (int i = 0; i < 3; ++i)
                {
                    __cpuid(regs, static_cast<int>(0x80000002u) + i);
                    std::memcpy(brand + 16 * i, regs, 16);
                }
            __cpuid(regs, 1);
            const unsigned eax = static_cast<unsigned>(regs[0]), ecx1 = static_cast<unsigned>(regs[2]),
                           edx1 = static_cast<unsigned>(regs[3]);
            unsigned family = (eax >> 8) & 0xF, model = (eax >> 4) & 0xF;
            if (family == 0xF)
                family += (eax >> 20) & 0xFF;
            if (family == 0x6 || family >= 0xF)
                model |= ((eax >> 16) & 0xF) << 4;
            unsigned ebx7 = 0;
            if (maxLeaf >= 7)
            {
                __cpuidex(regs, 7, 0);
                ebx7 = static_cast<unsigned>(regs[1]);
            }
            std::string features;
            auto feature = [&](bool has, const char *name)
            {
                if (has)
                    features += std::string(features.empty() ? "" : " ") + name;
            };
            feature(edx1 & (1u << 26), "SSE2");
            feature(ecx1 & (1u << 9), "SSSE3");
            feature(ecx1 & (1u << 19), "SSE4.1");
            feature(ecx1 & (1u << 20), "SSE4.2");
            feature(ecx1 & (1u << 23), "POPCNT");
            feature(ecx1 & (1u << 28), "AVX");
            feature(ecx1 & (1u << 12), "FMA");
            feature(ebx7 & (1u << 5), "AVX2");
            feature(ebx7 & (1u << 8), "BMI2");
            feature(ebx7 & (1u << 16), "AVX-512F");

            // Cores (performance/efficiency classes), threads, caches, packages.
            uint32_t cores = 0, logical = 0, packages = 0, smtCores = 0;
            std::map<int, uint32_t> coresByClass;
            uint64_t l2 = 0, l3 = 0;
            uint32_t l3count = 0;
            DWORD length = 0;
            GetLogicalProcessorInformationEx(RelationAll, nullptr, &length);
            std::vector<uint8_t> info(length);
            if (length != 0u &&
                GetLogicalProcessorInformationEx(RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(info.data()),
                                                 &length))
            {
                for (DWORD at = 0; at < length;)
                {
                    const auto *e = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(info.data() + at);
                    if (e->Relationship == RelationProcessorCore)
                    {
                        ++cores;
                        coresByClass[e->Processor.EfficiencyClass]++;
                        if (e->Processor.Flags & LTP_PC_SMT)
                            ++smtCores;
                        for (WORD g = 0; g < e->Processor.GroupCount; ++g)
                            logical += static_cast<uint32_t>(__popcnt64(e->Processor.GroupMask[g].Mask));
                    }
                    else if (e->Relationship == RelationProcessorPackage)
                        ++packages;
                    else if (e->Relationship == RelationCache && (e->Cache.Type == CacheUnified || e->Cache.Type == CacheData))
                    {
                        if (e->Cache.Level == 2)
                            l2 += e->Cache.CacheSize;
                        else if (e->Cache.Level == 3)
                        {
                            l3 += e->Cache.CacheSize;
                            ++l3count;
                        }
                    }
                    at += e->Size;
                }
            }
            g_logicalCpus = std::max<uint32_t>(1u, logical);
            std::string classes;
            if (coresByClass.size() > 1u)
            {
                // A higher EfficiencyClass is the faster core (Intel's P-cores, ARM's big cores).
                for (auto it = coresByClass.rbegin(); it != coresByClass.rend(); ++it)
                    classes += format("%s%u %s", classes.empty() ? "" : " + ", it->second,
                                      it == coresByClass.rbegin() ? "performance" : "efficiency");
                classes = " (" + classes + ")";
            }
            DWORD baseMhz = 0;
            regDword(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz", baseMhz);
            struct Ppi
            {
                ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
            };
            std::vector<Ppi> ppi(g_logicalCpus);
            ULONG maxMhz = 0, limitMhz = 0;
            if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, ppi.data(),
                                       static_cast<ULONG>(ppi.size() * sizeof(Ppi))) == 0)
            {
                maxMhz = ppi[0].MaxMhz;
                limitMhz = ppi[0].MhzLimit;
            }
            const std::string name = trim(brand);
            out += "Model: " + (name.empty() ? std::string("?") : name) + "\n";
            out += format("Vendor %s, family 0x%X model 0x%X stepping %u\n", vendor, family, model, eax & 0xF);
            out += format("Cores: %u%s, threads: %u, packages: %u%s\n", cores, classes.c_str(), logical, packages,
                          smtCores ? " (Hyper-Threading / SMT on)" : "");
            out += format("Clock: base %lu MHz (registry), Windows says max %lu MHz, limit now %lu MHz\n", baseMhz, maxMhz,
                          limitMhz);
            out += format("Cache: L2 %.1f MB, L3 %.1f MB (%u)\n", l2 / 1048576.0, l3 / 1048576.0, l3count);
            out += "Features: " + features + "\n";
            shortText = format("%s - %u cores / %u threads%s, base %lu MHz", name.c_str(), cores, logical, classes.c_str(),
                               baseMhz);
            return out;
        }

        // SMBIOS type 17 (memory devices): size, type, speed of each installed module.
        std::string memoryModules(uint32_t &populated, std::string &summary)
        {
            populated = 0;
            const UINT size = GetSystemFirmwareTable('RSMB', 0, nullptr, 0);
            if (size == 0u)
                return "Modules: (SMBIOS not readable)\n";
            std::vector<uint8_t> raw(size);
            if (GetSystemFirmwareTable('RSMB', 0, raw.data(), size) != size || size < 8u)
                return "Modules: (SMBIOS not readable)\n";
            const uint8_t *table = raw.data() + 8;
            const size_t tableLength = std::min<size_t>(*reinterpret_cast<const DWORD *>(raw.data() + 4), size - 8u);
            std::string out;
            std::map<std::string, uint32_t> kinds;
            for (size_t at = 0; at + 4u <= tableLength;)
            {
                const uint8_t type = table[at], length = table[at + 1];
                if (length < 4u || at + length > tableLength)
                    break;
                const uint8_t *s = table + at;
                // The string set after the formatted area: NUL-terminated strings, then one more NUL
                // (just two NULs when there are none).
                std::vector<std::string> strings;
                size_t p = at + length;
                if (p + 1u < tableLength && table[p] == 0 && table[p + 1] == 0)
                    p += 2u;
                else
                {
                    while (p < tableLength && table[p] != 0)
                    {
                        const char *text = reinterpret_cast<const char *>(table + p);
                        const size_t n = strnlen(text, tableLength - p);
                        strings.emplace_back(text, n);
                        p += n + 1u;
                    }
                    p += 1u;
                }
                auto str = [&](uint8_t index) { return index != 0 && index <= strings.size() ? trim(strings[index - 1u]) : std::string(); };
                if (type == 17u && length >= 0x15u)
                {
                    uint32_t mb = *reinterpret_cast<const uint16_t *>(s + 0x0C);
                    if (mb == 0x7FFFu && length >= 0x20u)
                        mb = *reinterpret_cast<const uint32_t *>(s + 0x1C);
                    else if (mb & 0x8000u)
                        mb = (mb & 0x7FFFu) / 1024u;
                    if (mb != 0u && mb != 0xFFFFu)
                    {
                        ++populated;
                        const uint8_t memType = s[0x12];
                        const char *kind = memType == 0x18 ? "DDR3" : memType == 0x1A ? "DDR4" : memType == 0x22 ? "DDR5"
                                           : memType == 0x1D ? "LPDDR3" : memType == 0x1E ? "LPDDR4" : memType == 0x23 ? "LPDDR5"
                                           : memType == 0x13 ? "DDR2" : "type ?";
                        const unsigned speed = length >= 0x17u ? *reinterpret_cast<const uint16_t *>(s + 0x15) : 0u;
                        const unsigned configured = length >= 0x22u ? *reinterpret_cast<const uint16_t *>(s + 0x20) : 0u;
                        const uint8_t formFactor = s[0x0E];
                        const std::string part = length >= 0x1Bu ? str(s[0x1A]) : std::string();
                        const std::string maker = length >= 0x18u ? str(s[0x17]) : std::string();
                        out += format("  %-14s %-16s %6u MB %-6s %s, rated %u MT/s, running %u MT/s - %s %s\n", str(s[0x10]).c_str(),
                                      str(s[0x11]).c_str(), mb,
                                      kind, formFactor == 0x0D ? "SODIMM" : formFactor == 0x09 ? "DIMM" : "", speed, configured,
                                      maker.c_str(), part.c_str());
                        kinds[format("%u MB %s @ %u MT/s", mb, kind, configured ? configured : speed)]++;
                    }
                }
                if (type == 127u)
                    break;
                at = p;
            }
            for (const auto &[k, n] : kinds)
                summary += format("%s%u x %s", summary.empty() ? "" : ", ", n, k.c_str());
            return "Modules (" + std::to_string(populated) + " installed" +
                   (populated == 1u ? " - ONE module: single channel, which halves an integrated GPU's speed" : "") + "):\n" +
                   (out.empty() ? "  (none listed)\n" : out);
        }

        std::string memorySection(std::string &shortText)
        {
            std::string out;
            ULONGLONG installedKb = 0;
            GetPhysicallyInstalledSystemMemory(&installedKb);
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            out += format("Installed %.1f GB, usable %.1f GB, free now %.1f GB (%lu%% in use)\n", installedKb / 1048576.0,
                          ms.ullTotalPhys / 1073741824.0, ms.ullAvailPhys / 1073741824.0, ms.dwMemoryLoad);
            out += format("Commit limit %.1f GB (RAM + page file), free %.1f GB\n", ms.ullTotalPageFile / 1073741824.0,
                          ms.ullAvailPageFile / 1073741824.0);
            uint32_t populated = 0;
            std::string modules;
            out += memoryModules(populated, modules);
            shortText = format("%.1f GB (%s), %.1f GB free at start", installedKb / 1048576.0,
                               modules.empty() ? "modules ?" : modules.c_str(), ms.ullAvailPhys / 1073741824.0);
            return out;
        }

        // ---- DXGI: adapters, VRAM ----------------------------------------------------------------
        struct Adapter
        {
            IDXGIAdapter3 *adapter3 = nullptr;
            LUID luid{};
            std::string name;
            uint64_t dedicated = 0, sharedSystem = 0;
        };
        std::vector<Adapter> g_adapters;
        std::mutex g_adapterMutex;
        int g_ourAdapter = -1;      // index in g_adapters of the GPU we render on
        std::string g_glRenderer;   // for the name match before the GPU counters say

        std::string lowerAscii(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }

        std::string gpuSection(std::string &shortText)
        {
            std::string out;
            HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
            using CreateFactory = HRESULT(WINAPI *)(REFIID, void **);
            auto create = dxgi ? reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
            IDXGIFactory1 *factory = nullptr;
            if (create == nullptr || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
                return "(DXGI not available)\n";
            for (UINT i = 0;; ++i)
            {
                IDXGIAdapter1 *adapter = nullptr;
                if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
                    break;
                DXGI_ADAPTER_DESC1 d{};
                adapter->GetDesc1(&d);
                const bool software = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
                LARGE_INTEGER umd{};
                std::string driver = "?";
                if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
                    driver = format("%u.%u.%u.%u", HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart),
                                    LOWORD(umd.LowPart));
                const std::string name = utf8(d.Description);
                out += format("Adapter %u: %s%s (LUID %08lX:%08lX)\n", i, name.c_str(), software ? " (software)" : "",
                              static_cast<unsigned long>(d.AdapterLuid.HighPart), d.AdapterLuid.LowPart);
                out += format("  vendor 0x%04X device 0x%04X subsys 0x%08X rev %u, driver %s\n", d.VendorId, d.DeviceId,
                              d.SubSysId, d.Revision, driver.c_str());
                out += format("  dedicated VRAM %.0f MB, dedicated system %.0f MB, shared system %.0f MB%s\n",
                              d.DedicatedVideoMemory / 1048576.0, d.DedicatedSystemMemory / 1048576.0,
                              d.SharedSystemMemory / 1048576.0,
                              !software && d.DedicatedVideoMemory <= (512ull << 20) ? " - looks INTEGRATED (graphics in system RAM)" : "");
                IDXGIAdapter3 *a3 = nullptr;
                if (!software && SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void **>(&a3))))
                {
                    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
                    a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
                    a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal);
                    out += format("  budget for this process at start: local %.0f MB, non-local %.0f MB\n",
                                  local.Budget / 1048576.0, nonLocal.Budget / 1048576.0);
                    std::lock_guard<std::mutex> lock(g_adapterMutex);
                    Adapter a;
                    a.adapter3 = a3;
                    a.luid = d.AdapterLuid;
                    a.name = name;
                    a.dedicated = d.DedicatedVideoMemory;
                    a.sharedSystem = d.SharedSystemMemory;
                    g_adapters.push_back(a);
                }
                for (UINT o = 0;; ++o)
                {
                    IDXGIOutput *output = nullptr;
                    if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND)
                        break;
                    DXGI_OUTPUT_DESC od{};
                    output->GetDesc(&od);
                    std::string hdr;
                    IDXGIOutput6 *o6 = nullptr;
                    if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&o6))))
                    {
                        DXGI_OUTPUT_DESC1 od1{};
                        if (SUCCEEDED(o6->GetDesc1(&od1)))
                            hdr = format(", %u bits per colour%s", od1.BitsPerColor,
                                         od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? ", HDR ON" : "");
                        o6->Release();
                    }
                    out += format("  drives %s%s\n", utf8(od.DeviceName).c_str(), hdr.c_str());
                    output->Release();
                }
                adapter->Release();
            }
            // Windows' own ranking (Settings > Display > Graphics uses it).
            IDXGIFactory6 *f6 = nullptr;
            if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory6), reinterpret_cast<void **>(&f6))))
            {
                for (int pass = 0; pass < 2; ++pass)
                {
                    IDXGIAdapter1 *first = nullptr;
                    if (SUCCEEDED(f6->EnumAdapterByGpuPreference(0, pass == 0 ? DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE
                                                                           : DXGI_GPU_PREFERENCE_MINIMUM_POWER,
                                                                 __uuidof(IDXGIAdapter1), reinterpret_cast<void **>(&first))))
                    {
                        DXGI_ADAPTER_DESC1 d{};
                        first->GetDesc1(&d);
                        out += format("Windows' %s GPU: %s\n", pass == 0 ? "high-performance" : "power-saving",
                                      utf8(d.Description).c_str());
                        first->Release();
                    }
                }
                f6->Release();
            }
            factory->Release();
            {
                std::lock_guard<std::mutex> lock(g_adapterMutex);
                for (const Adapter &a : g_adapters)
                    shortText += format("%s%s (%.0f MB VRAM)", shortText.empty() ? "" : "; ", a.name.c_str(),
                                        a.dedicated / 1048576.0);
            }
            return out;
        }

        // ---- displays (DisplayConfig: friendly names, refresh, HDR, which GPU) -----------------
        std::string displaySection(std::string &shortText)
        {
            std::string out;
            UINT32 pathCount = 0, modeCount = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
                return "(display configuration not readable)\n";
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
            if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
                ERROR_SUCCESS)
                return "(display configuration not readable)\n";
            for (UINT32 i = 0; i < pathCount; ++i)
            {
                const DISPLAYCONFIG_PATH_INFO &p = paths[i];
                DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
                target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                target.header.size = sizeof(target);
                target.header.adapterId = p.targetInfo.adapterId;
                target.header.id = p.targetInfo.id;
                DisplayConfigGetDeviceInfo(&target.header);
                DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                source.header.size = sizeof(source);
                source.header.adapterId = p.sourceInfo.adapterId;
                source.header.id = p.sourceInfo.id;
                DisplayConfigGetDeviceInfo(&source.header);
                DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
                color.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
                color.header.size = sizeof(color);
                color.header.adapterId = p.targetInfo.adapterId;
                color.header.id = p.targetInfo.id;
                const bool haveColor = DisplayConfigGetDeviceInfo(&color.header) == ERROR_SUCCESS;
                int width = 0, height = 0;
                bool primary = false;
                if (p.sourceInfo.modeInfoIdx < modeCount && modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                {
                    const DISPLAYCONFIG_SOURCE_MODE &sm = modes[p.sourceInfo.modeInfoIdx].sourceMode;
                    width = static_cast<int>(sm.width);
                    height = static_cast<int>(sm.height);
                    primary = sm.position.x == 0 && sm.position.y == 0;
                }
                const double hz = p.targetInfo.refreshRate.Denominator
                                      ? static_cast<double>(p.targetInfo.refreshRate.Numerator) / p.targetInfo.refreshRate.Denominator
                                      : 0.0;
                const auto tech = p.targetInfo.outputTechnology;
                const char *link = tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI                    ? "HDMI"
                                   : tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL  ? "DisplayPort"
                                   : tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED  ? "built-in (eDP)"
                                   : tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL               ? "built-in"
                                   : tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI                    ? "DVI"
                                   : tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED         ? "indirect (USB/virtual)"
                                   : tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST               ? "Miracast"
                                                                                                    : "other";
                std::string gpu = "?";
                {
                    std::lock_guard<std::mutex> lock(g_adapterMutex);
                    for (const Adapter &a : g_adapters)
                        if (a.luid.LowPart == p.targetInfo.adapterId.LowPart && a.luid.HighPart == p.targetInfo.adapterId.HighPart)
                            gpu = a.name;
                }
                const std::string monitor = utf8(target.monitorFriendlyDeviceName);
                out += format("%s %s: %dx%d @ %.3f Hz, %s%s%s, on %s\n", utf8(source.viewGdiDeviceName).c_str(),
                              monitor.empty() ? "(unnamed)" : monitor.c_str(), width, height, hz, link,
                              primary ? ", primary" : "",
                              haveColor ? (color.advancedColorEnabled ? ", HDR on" : (color.advancedColorSupported ? ", HDR off (supported)" : "")) : "",
                              gpu.c_str());
                shortText += format("%s%s %dx%d @ %.0f Hz%s", shortText.empty() ? "" : "; ", monitor.empty() ? "display" : monitor.c_str(),
                                    width, height, hz, primary ? " (primary)" : "");
            }
            return out;
        }

        std::string guidText(const GUID &g)
        {
            return format("%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
                          g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        }

        std::string windowsSection(std::string &shortText, std::string &powerText)
        {
            std::string out;
            const wchar_t *cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
            std::string product = regString(HKEY_LOCAL_MACHINE, cv, L"ProductName");
            const std::string display = regString(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion");
            const std::string build = regString(HKEY_LOCAL_MACHINE, cv, L"CurrentBuildNumber");
            DWORD ubr = 0;
            regDword(HKEY_LOCAL_MACHINE, cv, L"UBR", ubr);
            if (std::atoi(build.c_str()) >= 22000 && product.find("Windows 10") != std::string::npos)
                product.replace(product.find("Windows 10"), 10, "Windows 11"); // the registry still says 10
            out += format("%s %s, build %s.%lu\n", product.c_str(), display.c_str(), build.c_str(), ubr);
            shortText = format("%s %s (build %s)", product.c_str(), display.c_str(), build.c_str());

            DWORD v = 0;
            const bool hags = regDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode", v);
            out += "Hardware-accelerated GPU scheduling: " +
                   std::string(hags ? (v == 2 ? "on" : "off") : "not set (driver default)") + "\n";
            v = 1;
            const bool gm = regDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"AutoGameModeEnabled", v);
            out += "Game Mode: " + std::string(!gm || v != 0 ? "on" : "off") + "\n";
            DWORD dvr = 0, appCapture = 0, background = 0;
            const bool haveDvr = regDword(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_Enabled", dvr);
            regDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled", appCapture);
            regDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"HistoricalCaptureEnabled", background);
            out += format("Game Bar captures: %s, app capture %s, background recording %s\n",
                          haveDvr ? (dvr ? "on" : "off") : "?", appCapture ? "on" : "off", background ? "ON (records all the time)" : "off");
            v = 0;
            const bool hvci = regDword(HKEY_LOCAL_MACHINE,
                                       L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity",
                                       L"Enabled", v);
            out += "Memory integrity (HVCI): " + std::string(hvci ? (v ? "on" : "off") : "not set") + "\n";

            GUID *scheme = nullptr;
            std::string plan = "?";
            if (PowerGetActiveScheme(nullptr, &scheme) == ERROR_SUCCESS && scheme != nullptr)
            {
                wchar_t name[256] = {};
                DWORD size = sizeof(name);
                if (PowerReadFriendlyName(nullptr, scheme, nullptr, nullptr, reinterpret_cast<UCHAR *>(name), &size) == ERROR_SUCCESS)
                    plan = utf8(name);
                plan += " {" + guidText(*scheme) + "}";
                LocalFree(scheme);
            }
            std::string overlay;
            using OverlayFn = DWORD(WINAPI *)(GUID *);
            if (auto get = reinterpret_cast<OverlayFn>(GetProcAddress(GetModuleHandleW(L"powrprof.dll"), "PowerGetEffectiveOverlayScheme")))
            {
                GUID g{};
                if (get(&g) == ERROR_SUCCESS)
                {
                    const std::string id = guidText(g);
                    overlay = id == "00000000-0000-0000-0000-000000000000"   ? "balanced (default)"
                              : id == "ded574b5-45a0-4f42-8737-46345c09c238" ? "best performance"
                                                                              : "{" + id + "}";
                }
            }
            SYSTEM_POWER_STATUS ps{};
            std::string ac = "?";
            if (GetSystemPowerStatus(&ps))
            {
                ac = ps.ACLineStatus == 1 ? "plugged in" : (ps.ACLineStatus == 0 ? "ON BATTERY" : "?");
                if (ps.BatteryLifePercent <= 100)
                    ac += format(", battery %u%%", ps.BatteryLifePercent);
                if (ps.SystemStatusFlag & 1)
                    ac += ", BATTERY SAVER ON";
            }
            out += "Power plan: " + plan + (overlay.empty() ? "" : ", power mode: " + overlay) + "\n";
            out += "Power: " + ac + "\n";
            powerText = ac + ", plan " + plan.substr(0, plan.find(" {")) + (overlay.empty() ? "" : ", mode " + overlay);

            if (auto query = ntdll<NtQueryTimerResolutionFn>("NtQueryTimerResolution"))
            {
                ULONG maxRes = 0, minRes = 0, cur = 0;
                if (query(&maxRes, &minRes, &cur) == 0)
                    out += format("Timer resolution now %.3f ms (finest %.3f ms)\n", cur / 10000.0, minRes / 10000.0);
            }
            out += format("Up for %.1f hours\n", GetTickCount64() / 3600000.0);
            return out;
        }

        // The drive a path lives on: local SSD / HDD / USB / network / optical.
        std::string driveOf(const std::wstring &path)
        {
            if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\' && path.rfind(L"\\\\.\\", 0) != 0 &&
                path.rfind(L"\\\\?\\", 0) != 0)
                return "network share";
            wchar_t volume[MAX_PATH] = {};
            if (!GetVolumePathNameW(path.c_str(), volume, MAX_PATH))
                return "?";
            std::string out = utf8(volume);
            const UINT type = GetDriveTypeW(volume);
            out += type == DRIVE_FIXED ? " fixed" : type == DRIVE_REMOVABLE ? " removable" : type == DRIVE_REMOTE ? " network"
                   : type == DRIVE_CDROM ? " optical" : type == DRIVE_RAMDISK ? " RAM disk" : " ?";
            std::wstring device = L"\\\\.\\" + std::wstring(volume);
            if (!device.empty() && device.back() == L'\\')
                device.pop_back();
            HANDLE h = CreateFileW(device.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE)
            {
                STORAGE_PROPERTY_QUERY q{};
                q.PropertyId = StorageDeviceSeekPenaltyProperty;
                q.QueryType = PropertyStandardQuery;
                DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
                DWORD got = 0;
                if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &seek, sizeof(seek), &got, nullptr) &&
                    got >= sizeof(seek))
                    out += seek.IncursSeekPenalty ? ", HARD DISK (spinning)" : ", SSD";
                q.PropertyId = StorageDeviceProperty;
                std::vector<uint8_t> buffer(1024);
                if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buffer.data(), static_cast<DWORD>(buffer.size()),
                                    &got, nullptr) &&
                    got >= sizeof(STORAGE_DEVICE_DESCRIPTOR))
                {
                    const auto *d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(buffer.data());
                    const int bus = d->BusType;
                    out += bus == BusTypeNvme ? ", NVMe" : bus == BusTypeSata ? ", SATA" : bus == BusTypeUsb ? ", USB"
                           : bus == BusTypeSd ? ", SD card" : bus == BusTypeRAID ? ", RAID" : bus == BusTypeAtapi ? ", ATAPI"
                           : bus == BusTypeVirtual || bus == BusTypeFileBackedVirtual ? ", virtual" : "";
                    if (d->ProductIdOffset != 0 && d->ProductIdOffset < got)
                        out += ", " + trim(reinterpret_cast<const char *>(buffer.data() + d->ProductIdOffset));
                }
                CloseHandle(h);
            }
            ULARGE_INTEGER freeBytes{};
            if (GetDiskFreeSpaceExW(volume, &freeBytes, nullptr, nullptr))
                out += format(", %.1f GB free", freeBytes.QuadPart / 1073741824.0);
            return out;
        }

        std::string processSection()
        {
            std::string out;
            wchar_t exe[MAX_PATH * 2] = {};
            GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            std::string exeTime = "?";
            uint64_t exeSize = 0;
            if (GetFileAttributesExW(exe, GetFileExInfoStandard, &fa))
            {
                SYSTEMTIME st{};
                FILETIME local{};
                FileTimeToLocalFileTime(&fa.ftLastWriteTime, &local);
                FileTimeToSystemTime(&local, &st);
                exeTime = format("%04u-%02u-%02u %02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
                exeSize = (static_cast<uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
            }
            out += format("Program: %s (%.1f MB, %s; capture code built %s %s)\n", utf8(exe).c_str(), exeSize / 1048576.0,
                          exeTime.c_str(), __DATE__, __TIME__);
            out += "Program drive: " + driveOf(exe) + "\n";
            out += "Command line: " + utf8(GetCommandLineW()) + "\n";
            DWORD_PTR processMask = 0, systemMask = 0;
            GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask);
            const DWORD pc = GetPriorityClass(GetCurrentProcess());
            out += format("Priority class 0x%lX%s, affinity %llu of %llu processors\n", pc,
                          pc == NORMAL_PRIORITY_CLASS ? " (normal)" : "", static_cast<unsigned long long>(__popcnt64(processMask)),
                          static_cast<unsigned long long>(__popcnt64(systemMask)));
            return out;
        }

        // ---- frames ----------------------------------------------------------------------------
        struct Row
        {
            uint64_t index = 0, serial = 0, tick = 0;
            int64_t dtick = 0;
            double tMs = 0, intervalMs = -1, postMs = -1, waitMs = -1, pumpMs = 0, pumpMaxMs = 0, flipWaitMs = -1,
                   uploadMs = -1, drawMs = -1, fenceMs = -1, swapMs = -1, flipMs = -1, vbLateMs = 0, gsExecMs = 0, holdMs = 0;
            uint32_t pumps = 0;
            uint64_t gs[GsCount] = {};
            bool prevFenceDone = true, skipped = false, marked = false;
        };
        std::mutex g_frameMutex;
        std::vector<Row> g_rows;      // main thread -> sampler
        struct GpuSlot
        {
            uint64_t serial = 0;
            float ms = -1.0f;
        };
        GpuSlot g_gpu[1024];          // under g_frameMutex
        // Main thread only.
        Frame g_prevFrame;
        bool g_havePrev = false;
        int64_t g_prevSwapEnd = 0;
        uint64_t g_frameIndex = 0;
        std::atomic<bool> g_markPending{false};
        std::atomic<int64_t> g_markToastUntilNs{0};
        std::atomic<int64_t> g_noteUntilNs{0};

        // Other threads.
        std::atomic<int64_t> g_vbLateMaxUs{0}; // since the last frame (main thread exchanges)
        std::atomic<uint32_t> g_vbCount{0}, g_vbLate8{0};
        std::atomic<int64_t> g_vbLateMaxWindowUs{0};
        std::atomic<uint64_t> g_discReads{0}, g_discBytes{0}, g_discSlow{0};
        std::atomic<int64_t> g_discMaxNs{0}, g_discSumNs{0};
        std::atomic<uint32_t> g_marks{0};

        void atomicMax(std::atomic<int64_t> &target, int64_t value)
        {
            int64_t seen = target.load(std::memory_order_relaxed);
            while (value > seen && !target.compare_exchange_weak(seen, value, std::memory_order_relaxed))
            {
            }
        }

        // ---- context (song / screen / configuration) ------------------------------------------
        std::mutex g_contextMutex;
        std::string g_screen = "(starting)";
        std::string g_config = "(starting)";
        const uint8_t *g_rdram = nullptr;
        std::string g_settingsPath;

        // ---- the sampler -----------------------------------------------------------------------
        HANDLE g_stopEvent = nullptr;
        HANDLE g_samplerThread = nullptr;
        HANDLE g_framesFile = INVALID_HANDLE_VALUE, g_samplesFile = INVALID_HANDLE_VALUE, g_threadsFile = INVALID_HANDLE_VALUE,
               g_processesFile = INVALID_HANDLE_VALUE;

        struct ContextStats
        {
            double secs = 0, cpuSum = 0, gpuSum = 0, vramMax = 0, worstMs = 0, intervalSum = 0;
            uint64_t frames = 0, hitches = 0, bigHitches = 0, skippedTicks = 0, repeats = 0, catchups = 0, samples = 0,
                     gpuSamples = 0, intervals = 0;
            double firstT = -1, lastT = 0;
        };
        struct Worst
        {
            double intervalMs = 0;
            Row row;
            std::string context;
        };

        struct Sampler
        {
            NtQuerySystemInformationFn query = nullptr;
            NtQueryInformationThreadFn threadQuery = nullptr;
            std::vector<uint8_t> buffer = std::vector<uint8_t>(4u << 20);
            int64_t lastNs = 0;
            // previous totals
            uint64_t procCpu = 0, procPageFaults = 0, procHardFaults = 0, procRead = 0;
            bool haveProc = false;
            std::vector<SpCpu> cpus;
            std::unordered_map<uint64_t, uint64_t> threadCpu;      // tid -> 100 ns
            std::unordered_map<uint64_t, uint32_t> threadSwitches; // tid -> count
            struct Label
            {
                std::string text;
                int64_t firstSeenNs = 0;
                bool final = false;
            };
            std::unordered_map<uint64_t, Label> threadLabel;
            std::unordered_map<uint64_t, std::pair<std::string, uint64_t>> otherProcs; // pid -> name, cpu
            // PDH
            PDH_HQUERY cpuQuery = nullptr, gpuQuery = nullptr;
            PDH_HCOUNTER perf = nullptr, freq = nullptr, engine = nullptr, adapterDedicated = nullptr, adapterShared = nullptr;
            int gpuEvery = 1, gpuCountdown = 0;
            bool gpuPrimed = false;
            LUID ourLuid{};
            bool haveLuid = false;
            // guest
            float lastSongTicks = 0.0f;
            uint64_t lastFlips = 0; // latency::flipCount(): the game's own frames (DISPFB writes)
            // frames
            std::deque<Row> pendingRows;
            std::map<std::string, ContextStats> contexts;
            std::vector<std::string> contextOrder;
            std::vector<Worst> worst;
            std::vector<std::pair<double, std::string>> marks;
            uint64_t totalFrames = 0;
            double lastSampleCpuPct = 0, lastSampleGpuPct = -1, lastVramMb = 0;
        };
        Sampler *g_sampler = nullptr;

        std::string threadLabelFor(Sampler &s, uint64_t tid, int64_t now)
        {
            auto it = s.threadLabel.find(tid);
            if (it != s.threadLabel.end() && it->second.final)
                return it->second.text;
            Sampler::Label label = it != s.threadLabel.end() ? it->second : Sampler::Label{};
            if (label.firstSeenNs == 0)
                label.firstSeenNs = now;
            HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(tid));
            std::string text;
            if (thread != nullptr)
            {
                text = threadDescription(thread);
                if (text.empty() && s.threadQuery != nullptr)
                {
                    void *start = nullptr;
                    if (s.threadQuery(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) == 0 &&
                        start != nullptr)
                        text = "(" + moduleOfAddress(start) + ")";
                }
                CloseHandle(thread);
            }
            if (text.empty())
                text = "(unknown)";
            label.text = text;
            // A thread names itself right after it starts: keep asking for its first 10 s.
            label.final = text[0] != '(' || now - label.firstSeenNs > 10000000000ll;
            s.threadLabel[tid] = label;
            return text;
        }

        std::string currentContext(Sampler &s, std::string &song, double &songPos, std::string &screen, std::string &config)
        {
            {
                std::lock_guard<std::mutex> lock(g_contextMutex);
                screen = g_screen;
                config = g_config;
            }
            song.clear();
            songPos = 0;
            if (const uint8_t *ram = g_rdram)
            {
                auto u32 = [ram](uint32_t a) -> uint32_t
                {
                    a &= 0x01FFFFFFu;
                    if (a < 0x1000u || a + 4u > 0x02000000u)
                        return 0u;
                    uint32_t v = 0;
                    std::memcpy(&v, ram + a, 4);
                    return v;
                };
                // Amplitude: *(0x440D44) = the song object; +0x20 its name symbol, +0x158 the song
                // position in ticks (16 per VBlank, 960 a second).
                const uint32_t song0 = u32(0x440D44u) & 0x01FFFFFFu;
                if (song0 >= 0x100000u && song0 < 0x01FFF000u)
                {
                    const uint32_t name = u32(song0 + 0x20u) & 0x01FFFFFFu;
                    float ticks = 0.0f;
                    const uint32_t bits = u32(song0 + 0x158u);
                    std::memcpy(&ticks, &bits, 4);
                    if (name >= 0x100000u && name < 0x01FFFF00u && ticks == ticks && ticks > 0.0f && ticks != s.lastSongTicks)
                    {
                        for (uint32_t i = 0; i < 31u; ++i)
                        {
                            const char c = static_cast<char>(ram[name + i]);
                            if (c == 0)
                                break;
                            if (c < 32 || c > 126)
                            {
                                song.clear();
                                break;
                            }
                            song += c;
                        }
                        songPos = ticks / 960.0;
                    }
                    s.lastSongTicks = ticks;
                }
            }
            // The menus play songs too (their music): a song in the game is screen 'blank' + its name.
            return config + " | " + screen + (song.empty() ? std::string() : " / " + song);
        }

        void addContext(Sampler &s, const std::string &key)
        {
            if (s.contexts.find(key) == s.contexts.end())
            {
                s.contexts[key] = ContextStats{};
                s.contextOrder.push_back(key);
            }
        }

        std::string rowCsv(const Row &r, float gpuMs)
        {
            return format("%llu,%.2f,%llu,%lld,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu,"
                          "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.2f,%d,%d,%d,%.2f,%llu,%.2f\n",
                          static_cast<unsigned long long>(r.index), r.tMs, static_cast<unsigned long long>(r.tick),
                          static_cast<long long>(r.dtick), r.intervalMs, r.postMs, r.waitMs, r.pumpMs, r.pumpMaxMs, r.pumps,
                          r.flipWaitMs, r.uploadMs, r.drawMs, r.fenceMs, r.swapMs, r.flipMs, r.vbLateMs, gpuMs,
                          static_cast<unsigned long long>(r.gs[GsDraws]), static_cast<unsigned long long>(r.gs[GsPrims]),
                          static_cast<unsigned long long>(r.gs[GsTexDecodes]), static_cast<unsigned long long>(r.gs[GsTexels] / 1024u),
                          static_cast<unsigned long long>(r.gs[GsWritebacks]), static_cast<unsigned long long>(r.gs[GsTargetSeeds]),
                          static_cast<unsigned long long>(r.gs[GsSeedsInPlace]), static_cast<unsigned long long>(r.gs[GsTransfers]),
                          static_cast<unsigned long long>(r.gs[GsUploads]), static_cast<unsigned long long>(r.gs[GsSyncWaits]),
                          static_cast<unsigned long long>(r.gs[GsStaleRefreshes]), r.gsExecMs, r.prevFenceDone ? 1 : 0,
                          r.skipped ? 1 : 0, r.marked ? 1 : 0, static_cast<double>(r.gs[GsFlipWaitUs]) / 1000.0,
                          static_cast<unsigned long long>(r.gs[GsTexHashHits]), r.holdMs);
        }

        // Which stage of the present loop a slow frame spent its time in, in words.
        std::string blame(const Row &r)
        {
            struct Part
            {
                double ms;
                const char *what;
            };
            const double waitOnly = std::max(0.0, r.waitMs - r.pumpMs);
            const Part parts[] = {{waitOnly, "waiting for the game's next frame (the game thread / VBlank)"},
                                  {r.pumpMs, "running the game's GS work (graphics commands) on the main thread"},
                                  {r.flipWaitMs, "waiting for the game to flip"},
                                  {r.uploadMs, "presenting the frame"},
                                  {r.drawMs, "drawing the window"},
                                  {r.fenceMs, "waiting for the GPU to finish the previous frame"},
                                  {r.swapMs, "the driver's swap (SwapBuffers)"},
                                  {r.postMs, "after the swap (texture pool, window events)"}};
            const Part *best = &parts[0];
            for (const Part &p : parts)
                if (p.ms > best->ms)
                    best = &p;
            std::string text = format("%.1f ms %s", best->ms, best->what);
            if (r.vbLateMs > 4.0)
                text += format("; a VBlank came %.1f ms late", r.vbLateMs);
            if (r.gs[GsWritebacks] != 0u)
                text += format("; %llu GPU readback(s)", static_cast<unsigned long long>(r.gs[GsWritebacks]));
            if (r.gs[GsTargetSeeds] != 0u)
                text += format("; %llu render-target upload(s)", static_cast<unsigned long long>(r.gs[GsTargetSeeds]));
            if (r.gs[GsTexDecodes] > 40u)
                text += format("; %llu texture decodes", static_cast<unsigned long long>(r.gs[GsTexDecodes]));
            return text;
        }

        // Takes the frames handed over since the last call (returned in `rows`), adds them to the
        // context's totals and writes the ones old enough for their GPU time to be in.
        void processRows(Sampler &s, const std::string &context, bool all, std::vector<Row> &rows)
        {
            rows.clear();
            {
                std::lock_guard<std::mutex> lock(g_frameMutex);
                rows.swap(g_rows);
            }
            ContextStats &cs = s.contexts[context];
            for (const Row &r : rows)
            {
                ++s.totalFrames;
                ++cs.frames;
                if (r.skipped)
                    ++cs.catchups;
                if (!r.skipped && r.intervalMs > 0.0)
                {
                    cs.intervalSum += r.intervalMs;
                    ++cs.intervals;
                    cs.worstMs = std::max(cs.worstMs, r.intervalMs);
                    if (r.intervalMs > 25.0)
                        ++cs.hitches;
                    if (r.intervalMs > 50.0)
                        ++cs.bigHitches;
                    if (r.intervalMs > 25.0)
                    {
                        Worst w{r.intervalMs, r, context};
                        s.worst.push_back(w);
                        std::sort(s.worst.begin(), s.worst.end(), [](const Worst &a, const Worst &b) { return a.intervalMs > b.intervalMs; });
                        if (s.worst.size() > 25u)
                            s.worst.pop_back();
                    }
                }
                if (r.dtick == 0)
                    ++cs.repeats;
                else if (r.dtick > 1)
                    cs.skippedTicks += static_cast<uint64_t>(r.dtick - 1);
                if (r.marked)
                    s.marks.emplace_back(r.tMs / 1000.0, context);
                s.pendingRows.push_back(r);
            }
            // Written once their GPU time is in (read back a few frames later).
            std::string text;
            const double cutoffMs = all ? 1e300 : secondsNow() * 1000.0 - 300.0;
            while (!s.pendingRows.empty() && s.pendingRows.front().tMs <= cutoffMs)
            {
                const Row &r = s.pendingRows.front();
                float gpuMs = -1.0f;
                {
                    std::lock_guard<std::mutex> lock(g_frameMutex);
                    const GpuSlot &slot = g_gpu[r.serial % std::size(g_gpu)];
                    if (slot.serial == r.serial)
                        gpuMs = slot.ms;
                }
                text += rowCsv(r, gpuMs);
                s.pendingRows.pop_front();
            }
            writeAll(g_framesFile, text);
        }

        void collectGpu(Sampler &s, double &ours3d, double &all3d, double &oursCopy, double &adapterDedicatedMb,
                        double &adapterSharedMb, std::unordered_map<uint64_t, double> &perPid)
        {
            ours3d = all3d = oursCopy = adapterDedicatedMb = adapterSharedMb = -1.0;
            if (s.gpuQuery == nullptr)
                return;
            if (s.gpuCountdown-- > 0)
                return;
            s.gpuCountdown = s.gpuEvery - 1;
            const int64_t t0 = nowNs();
            if (PdhCollectQueryData(s.gpuQuery) != ERROR_SUCCESS)
                return;
            const double costMs = static_cast<double>(nowNs() - t0) * 1e-6;
            // GPU counters are heavy on a machine with many processes: back off rather than add load.
            if (costMs > 30.0 && s.gpuEvery < 5)
            {
                s.gpuEvery = 5;
                std::fprintf(stderr, "[capture] the GPU counters took %.1f ms to read - every 5 s from now\n", costMs);
            }
            if (!s.gpuPrimed)
            {
                s.gpuPrimed = true; // utilization is a rate: the first collection has nothing to compare
                return;
            }
            DWORD size = 0, count = 0;
            std::vector<uint8_t> buffer;
            auto array = [&](PDH_HCOUNTER counter) -> const PDH_FMT_COUNTERVALUE_ITEM_W *
            {
                size = count = 0;
                if (counter == nullptr ||
                    PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, nullptr) != PDH_MORE_DATA)
                    return nullptr;
                buffer.resize(size);
                if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                                 reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data())) != ERROR_SUCCESS)
                    return nullptr;
                return reinterpret_cast<const PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data());
            };
            // Engine instances: pid_<pid>_luid_0x<high>_0x<low>_phys_<n>_eng_<n>_engtype_<type>
            std::map<uint64_t, double> luid3d;
            std::map<uint64_t, std::map<uint64_t, double>> pid3dByLuid;
            double ours3dSum = 0, oursCopySum = 0;
            std::map<uint64_t, double> ours3dByLuid;
            if (const auto *items = array(s.engine))
            {
                for (DWORD i = 0; i < count; ++i)
                {
                    const std::string name = utf8(items[i].szName);
                    unsigned long long pid = 0, hi = 0, lo = 0;
                    if (std::sscanf(name.c_str(), "pid_%llu_luid_0x%llx_0x%llx", &pid, &hi, &lo) != 3)
                        continue;
                    const double v = items[i].FmtValue.doubleValue;
                    if (!(v >= 0.0 && v <= 400.0)) // PDH's garbage for a new instance now and then
                        continue;
                    const uint64_t luid = (hi << 32) | lo;
                    const bool is3d = name.find("engtype_3D") != std::string::npos;
                    const bool isCopy = name.find("engtype_Copy") != std::string::npos;
                    if (is3d)
                    {
                        luid3d[luid] += v;
                        pid3dByLuid[luid][pid] += v;
                    }
                    if (pid == g_pid)
                    {
                        if (is3d)
                        {
                            ours3dSum += v;
                            ours3dByLuid[luid] += v;
                        }
                        if (isCopy)
                            oursCopySum += v;
                    }
                }
            }
            // Our GPU = the adapter our 3D work runs on.
            if (!ours3dByLuid.empty())
            {
                const auto best = std::max_element(ours3dByLuid.begin(), ours3dByLuid.end(),
                                                   [](const auto &a, const auto &b) { return a.second < b.second; });
                if (best->second > 0.5)
                {
                    const LUID l{static_cast<DWORD>(best->first & 0xFFFFFFFFu), static_cast<LONG>(best->first >> 32)};
                    if (!s.haveLuid || l.LowPart != s.ourLuid.LowPart || l.HighPart != s.ourLuid.HighPart)
                    {
                        s.ourLuid = l;
                        s.haveLuid = true;
                        std::lock_guard<std::mutex> lock(g_adapterMutex);
                        for (size_t i = 0; i < g_adapters.size(); ++i)
                            if (g_adapters[i].luid.LowPart == l.LowPart && g_adapters[i].luid.HighPart == l.HighPart)
                            {
                                if (g_ourAdapter != static_cast<int>(i))
                                    std::fprintf(stderr, "[capture] the game renders on %s\n", g_adapters[i].name.c_str());
                                g_ourAdapter = static_cast<int>(i);
                            }
                    }
                }
            }
            ours3d = ours3dSum;
            oursCopy = oursCopySum;
            const uint64_t ourKey = s.haveLuid ? ((static_cast<uint64_t>(static_cast<uint32_t>(s.ourLuid.HighPart)) << 32) | s.ourLuid.LowPart)
                                               : (luid3d.empty() ? 0u : luid3d.begin()->first);
            all3d = luid3d.count(ourKey) ? luid3d[ourKey] : 0.0;
            for (const auto &[pid, v] : pid3dByLuid[ourKey])
                perPid[pid] = v;
            auto adapterValue = [&](PDH_HCOUNTER counter) -> double
            {
                const auto *items = array(counter);
                if (items == nullptr)
                    return -1.0;
                double best = -1.0;
                for (DWORD i = 0; i < count; ++i)
                {
                    const std::string name = utf8(items[i].szName);
                    unsigned long long hi = 0, lo = 0;
                    if (std::sscanf(name.c_str(), "luid_0x%llx_0x%llx", &hi, &lo) == 2 && ((hi << 32) | lo) == ourKey)
                        best = std::max(best, items[i].FmtValue.doubleValue);
                }
                return best >= 0.0 ? best / 1048576.0 : -1.0;
            };
            adapterDedicatedMb = adapterValue(s.adapterDedicated);
            adapterSharedMb = adapterValue(s.adapterShared);
        }

        void sampleOnce(Sampler &s, bool final)
        {
            const int64_t t0 = nowNs();
            const double elapsedS = s.lastNs != 0 ? static_cast<double>(t0 - s.lastNs) * 1e-9 : 1.0;
            s.lastNs = t0;
            const double tS = static_cast<double>(t0 - g_startNs) * 1e-9;
            std::string song, screen, config;
            double songPos = 0;
            const std::string context = currentContext(s, song, songPos, screen, config);
            addContext(s, context);

            // Frames of the last second.
            std::vector<Row> windowRows;
            processRows(s, context, final, windowRows);
            uint32_t frames = 0, repeats = 0, skips = 0, hitches = 0, catchups = 0, marked = 0;
            // The game's own frame rate: its flips. (A frame row's "flip" is only the flip seen by the
            // time the frame was latched - with the VIF1/GS work on the game thread most come later.)
            const uint64_t flipsNow = latency::flipCount();
            const uint32_t gameFrames = s.lastFlips != 0u && flipsNow >= s.lastFlips ? static_cast<uint32_t>(flipsNow - s.lastFlips) : 0u;
            s.lastFlips = flipsNow;
            double worst = 0;
            for (const Row &r : windowRows)
            {
                ++frames;
                if (r.skipped)
                {
                    ++catchups;
                    continue;
                }
                if (r.dtick == 0)
                    ++repeats;
                else if (r.dtick > 1)
                    skips += static_cast<uint32_t>(r.dtick - 1);
                if (r.intervalMs > 25.0)
                    ++hitches;
                worst = std::max(worst, r.intervalMs);
                if (r.marked)
                    ++marked;
            }

            // Processes and our threads (one NT snapshot).
            double procPct = -1, procCores = -1, wsMb = -1, privMb = -1, readMb = -1;
            long long hardFaults = -1, pageFaults = -1;
            std::string threadsText, processesText;
            std::unordered_map<uint64_t, std::pair<std::string, double>> otherNow; // pid -> name, cpu% of a core
            if (s.query != nullptr)
            {
                ULONG needed = 0;
                LONG status = 0;
                for (int attempt = 0; attempt < 4; ++attempt)
                {
                    status = s.query(5 /* SystemProcessInformation */, s.buffer.data(), static_cast<ULONG>(s.buffer.size()), &needed);
                    if (status != static_cast<LONG>(0xC0000004L)) // STATUS_INFO_LENGTH_MISMATCH
                        break;
                    s.buffer.resize(std::max<size_t>(needed + (1u << 20), s.buffer.size() * 2u));
                }
                if (status == 0)
                {
                    std::unordered_map<uint64_t, std::pair<std::string, uint64_t>> procsNow;
                    std::map<std::string, std::pair<double, uint64_t>> byLabel; // label -> cpu%, switches
                    for (size_t at = 0;;)
                    {
                        const auto *p = reinterpret_cast<const SpProcess *>(s.buffer.data() + at);
                        const uint64_t pid = reinterpret_cast<uint64_t>(p->UniqueProcessId);
                        const uint64_t cpu = li(p->UserTime) + li(p->KernelTime);
                        if (pid == g_pid)
                        {
                            if (s.haveProc)
                            {
                                procPct = 100.0 * static_cast<double>(cpu - s.procCpu) / 1e7 / elapsedS / g_logicalCpus;
                                procCores = static_cast<double>(cpu - s.procCpu) / 1e7 / elapsedS;
                                pageFaults = static_cast<long long>(p->PageFaultCount) - static_cast<long long>(s.procPageFaults);
                                hardFaults = static_cast<long long>(p->HardFaultCount) - static_cast<long long>(s.procHardFaults);
                                readMb = static_cast<double>(li(p->ReadTransferCount) - s.procRead) / 1048576.0;
                            }
                            s.procCpu = cpu;
                            s.procPageFaults = p->PageFaultCount;
                            s.procHardFaults = p->HardFaultCount;
                            s.procRead = li(p->ReadTransferCount);
                            s.haveProc = true;
                            wsMb = p->WorkingSetSize / 1048576.0;
                            privMb = p->PrivatePageCount / 1048576.0;
                            const auto *threads = reinterpret_cast<const SpThread *>(reinterpret_cast<const uint8_t *>(p) + sizeof(SpProcess));
                            std::unordered_map<uint64_t, uint64_t> cpuNow;
                            std::unordered_map<uint64_t, uint32_t> switchesNow;
                            for (ULONG i = 0; i < p->NumberOfThreads; ++i)
                            {
                                const SpThread &th = threads[i];
                                const uint64_t tid = reinterpret_cast<uint64_t>(th.UniqueThread);
                                const uint64_t tcpu = li(th.UserTime) + li(th.KernelTime);
                                cpuNow[tid] = tcpu;
                                switchesNow[tid] = th.ContextSwitches;
                                auto prev = s.threadCpu.find(tid);
                                if (prev == s.threadCpu.end())
                                    continue;
                                const double pct = 100.0 * static_cast<double>(tcpu - prev->second) / 1e7 / elapsedS;
                                const uint32_t sw = th.ContextSwitches - s.threadSwitches[tid];
                                auto &slot = byLabel[threadLabelFor(s, tid, t0)];
                                slot.first += pct;
                                slot.second += sw;
                            }
                            s.threadCpu.swap(cpuNow);
                            s.threadSwitches.swap(switchesNow);
                        }
                        else if (pid != 0u)
                        {
                            procsNow[pid] = {utf8(p->ImageName.Buffer, p->ImageName.Length / 2), cpu};
                        }
                        if (p->NextEntryOffset == 0u)
                            break;
                        at += p->NextEntryOffset;
                    }
                    for (const auto &[label, v] : byLabel)
                        if (v.first >= 0.3 || label == "GameThread" || label == "MainThread" || label == "Vif1Worker" ||
                            label == "GifWorker")
                            threadsText += format("%.1f,%s,%.1f,%llu\n", tS, csvField(label).c_str(), v.first,
                                                  static_cast<unsigned long long>(v.second));
                    for (const auto &[pid, info] : procsNow)
                    {
                        auto prev = s.otherProcs.find(pid);
                        if (prev != s.otherProcs.end() && prev->second.second <= info.second)
                            otherNow[pid] = {info.first, 100.0 * static_cast<double>(info.second - prev->second.second) / 1e7 / elapsedS};
                    }
                    s.otherProcs.swap(procsNow);
                }
            }

            // Every logical processor: busy, DPC, interrupt time.
            double sysPct = -1, coreMax = -1, dpcPct = -1, intrPct = -1;
            int busy90 = -1;
            if (s.query != nullptr)
            {
                std::vector<SpCpu> now(256);
                ULONG got = 0;
                if (s.query(8 /* SystemProcessorPerformanceInformation */, now.data(), static_cast<ULONG>(now.size() * sizeof(SpCpu)), &got) == 0)
                {
                    now.resize(got / sizeof(SpCpu));
                    if (s.cpus.size() == now.size())
                    {
                        double totalAll = 0, busyAll = 0, dpcAll = 0, intrAll = 0;
                        coreMax = 0;
                        busy90 = 0;
                        for (size_t i = 0; i < now.size(); ++i)
                        {
                            const double total = static_cast<double>(li(now[i].KernelTime) + li(now[i].UserTime) -
                                                                     li(s.cpus[i].KernelTime) - li(s.cpus[i].UserTime));
                            const double idle = static_cast<double>(li(now[i].IdleTime) - li(s.cpus[i].IdleTime));
                            const double busyFrac = total > 0 ? std::clamp((total - idle) / total, 0.0, 1.0) : 0.0;
                            totalAll += total;
                            busyAll += total - idle;
                            dpcAll += static_cast<double>(li(now[i].DpcTime) - li(s.cpus[i].DpcTime));
                            intrAll += static_cast<double>(li(now[i].InterruptTime) - li(s.cpus[i].InterruptTime));
                            coreMax = std::max(coreMax, 100.0 * busyFrac);
                            busy90 += busyFrac > 0.9 ? 1 : 0;
                        }
                        if (totalAll > 0)
                        {
                            sysPct = 100.0 * busyAll / totalAll;
                            dpcPct = 100.0 * dpcAll / totalAll;
                            intrPct = 100.0 * intrAll / totalAll;
                        }
                    }
                    s.cpus = now;
                }
            }

            // Clock: % of nominal (PDH), Windows' limit.
            double perfPct = -1, nominalMhz = -1;
            if (s.cpuQuery != nullptr && PdhCollectQueryData(s.cpuQuery) == ERROR_SUCCESS)
            {
                PDH_FMT_COUNTERVALUE v{};
                if (s.perf && PdhGetFormattedCounterValue(s.perf, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, nullptr, &v) == ERROR_SUCCESS)
                    perfPct = v.doubleValue;
                if (s.freq && PdhGetFormattedCounterValue(s.freq, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS)
                    nominalMhz = v.doubleValue;
            }
            ULONG limitMhz = 0;
            {
                struct Ppi
                {
                    ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
                };
                std::vector<Ppi> ppi(g_logicalCpus);
                if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, ppi.data(), static_cast<ULONG>(ppi.size() * sizeof(Ppi))) == 0)
                {
                    limitMhz = ppi[0].MhzLimit;
                    for (const Ppi &p : ppi)
                        limitMhz = std::min(limitMhz, p.MhzLimit);
                }
            }

            // GPU engines and memory.
            double ours3d = -1, all3d = -1, oursCopy = -1, adapterDed = -1, adapterShared = -1;
            std::unordered_map<uint64_t, double> gpuPerPid;
            collectGpu(s, ours3d, all3d, oursCopy, adapterDed, adapterShared, gpuPerPid);
            double vramMb = -1, vramBudget = -1, sharedMb = -1, sharedBudget = -1;
            {
                std::lock_guard<std::mutex> lock(g_adapterMutex);
                int index = g_ourAdapter;
                if (index < 0 && !g_glRenderer.empty())
                {
                    const std::string r = lowerAscii(g_glRenderer.substr(0, g_glRenderer.find('/')));
                    for (size_t i = 0; i < g_adapters.size(); ++i)
                    {
                        const std::string a = lowerAscii(g_adapters[i].name);
                        if (!a.empty() && (r.find(a) != std::string::npos || a.find(trim(r)) != std::string::npos))
                            index = static_cast<int>(i);
                    }
                }
                if (index < 0 && !g_adapters.empty())
                    index = 0;
                if (index >= 0)
                {
                    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
                    if (SUCCEEDED(g_adapters[static_cast<size_t>(index)].adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)))
                    {
                        vramMb = local.CurrentUsage / 1048576.0;
                        vramBudget = local.Budget / 1048576.0;
                    }
                    if (SUCCEEDED(g_adapters[static_cast<size_t>(index)].adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal)))
                    {
                        sharedMb = nonLocal.CurrentUsage / 1048576.0;
                        sharedBudget = nonLocal.Budget / 1048576.0;
                    }
                }
            }

            // Other programs busy on the CPU or our GPU.
            {
                std::vector<std::tuple<double, uint64_t, std::string, double>> list; // cpu, pid, name, gpu
                std::unordered_map<uint64_t, bool> listed;
                for (const auto &[pid, info] : otherNow)
                {
                    const auto g = gpuPerPid.find(pid);
                    const double gpu = g != gpuPerPid.end() ? g->second : 0.0;
                    if (info.second >= 2.0 || gpu >= 1.0)
                        list.emplace_back(info.second, pid, info.first, gpu);
                }
                std::sort(list.begin(), list.end(), [](const auto &a, const auto &b) { return std::get<0>(a) + std::get<3>(a) > std::get<0>(b) + std::get<3>(b); });
                for (size_t i = 0; i < list.size() && i < 10u; ++i)
                    processesText += format("%.1f,%s,%llu,%.1f,%.1f\n", tS, csvField(std::get<2>(list[i])).c_str(),
                                            static_cast<unsigned long long>(std::get<1>(list[i])), std::get<0>(list[i]), std::get<3>(list[i]));
            }

            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            GlobalMemoryStatusEx(&ms);
            SYSTEM_POWER_STATUS ps{};
            GetSystemPowerStatus(&ps);

            const uint32_t vbCount = g_vbCount.exchange(0), vbLate8 = g_vbLate8.exchange(0);
            const double vbLateMax = static_cast<double>(g_vbLateMaxWindowUs.exchange(0)) / 1000.0;
            const uint64_t discReads = g_discReads.exchange(0), discBytes = g_discBytes.exchange(0), discSlow = g_discSlow.exchange(0);
            const double discMaxMs = static_cast<double>(g_discMaxNs.exchange(0)) * 1e-6;
            g_discSumNs.exchange(0);

            const double samplerMs = static_cast<double>(nowNs() - t0) * 1e-6;
            const std::string line = format(
                "%.1f,%s,%.1f,%s,%s,%u,%.1f,%.1f,%u,%u,%u,%.1f,%u,%u,%.1f,%.2f,%.1f,%.1f,%d,%.2f,%.2f,%.1f,%.0f,%lu,%.0f,%lu,%.0f,%.0f,%.0f,%lld,%lld,"
                "%.1f,%.1f,%.1f,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%u,%u,%.1f,%llu,%.2f,%.1f,%llu,%.2f,%d,%d,%.1f\n",
                tS, csvField(song).c_str(), songPos, csvField(screen).c_str(), csvField(config).c_str(), frames,
                frames ? static_cast<double>(frames - catchups) / elapsedS : 0.0, static_cast<double>(gameFrames) / elapsedS, repeats, skips,
                hitches, worst, catchups, marked, procPct, procCores, sysPct, coreMax, busy90, dpcPct, intrPct, perfPct, nominalMhz,
                limitMhz, ms.ullAvailPhys / 1048576.0, ms.dwMemoryLoad, wsMb, privMb,
                ms.ullTotalPageFile ? 100.0 * (1.0 - static_cast<double>(ms.ullAvailPageFile) / static_cast<double>(ms.ullTotalPageFile)) : -1.0,
                hardFaults, pageFaults, ours3d, all3d, oursCopy, vramMb, vramBudget, sharedMb, sharedBudget, adapterDed, adapterShared,
                vbCount, vbLate8, vbLateMax, static_cast<unsigned long long>(discReads), discBytes / 1048576.0, discMaxMs,
                static_cast<unsigned long long>(discSlow), readMb, ps.ACLineStatus == 1 ? 1 : (ps.ACLineStatus == 0 ? 0 : -1),
                ps.BatteryLifePercent <= 100 ? static_cast<int>(ps.BatteryLifePercent) : -1, samplerMs);
            writeAll(g_samplesFile, line);
            writeAll(g_threadsFile, threadsText);
            writeAll(g_processesFile, processesText);

            ContextStats &cs = s.contexts[context];
            if (cs.firstT < 0)
                cs.firstT = tS;
            cs.lastT = tS;
            cs.secs += elapsedS;
            ++cs.samples;
            if (procPct >= 0)
                cs.cpuSum += procPct;
            if (ours3d >= 0)
            {
                cs.gpuSum += ours3d;
                ++cs.gpuSamples;
            }
            cs.vramMax = std::max(cs.vramMax, vramMb);
        }

        void writeSummary(Sampler &s, bool crashed)
        {
            std::string out = "Project Amp performance capture - summary\n";
            char stamp[64] = {};
            const std::time_t now = std::time(nullptr);
            std::tm tm{};
            localtime_s(&tm, &now);
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M", &tm);
            out += format("Started %s, ended %s, %.1f minutes, %llu frames%s\n\n", g_startedLocal.c_str(), stamp, secondsNow() / 60.0,
                          static_cast<unsigned long long>(s.totalFrames), crashed ? " - THE GAME CRASHED (crash.dmp)" : "");
            {
                std::lock_guard<std::mutex> lock(g_sysMutex);
                out += "Machine\n";
                out += "  CPU:      " + g_shortCpu + "\n";
                out += "  Memory:   " + g_shortMemory + "\n";
                out += "  GPUs:     " + g_shortGpu + "\n";
                out += "  Renders:  " + (g_glRenderer.empty() ? std::string("?") : g_glRenderer) + "\n";
                out += "  Displays: " + g_shortDisplay + "\n";
                out += "  Windows:  " + g_shortWindows + "\n";
                out += "  Power:    " + g_shortPower + "\n";
                if (!g_shortDisc.empty())
                    out += "  Disc:     " + g_shortDisc + "\n";
            }
            out += "\nFrames by configuration and screen / song (a hitch = a frame shown more than 25 ms after the one before;\n"
                   "60 frames a second is 16.7 ms each; screen 'blank' with a song = playing that song - the menus play\n"
                   "songs as their music)\n";
            out += format("  %-66s %6s %7s %8s %8s %7s %7s %7s %7s %6s %7s %8s\n", "where", "secs", "frames", "avg ms", "hitch",
                          ">50ms", "worst", "skipped", "repeat", "c-up", "cpu %", "gpu3d %");
            for (const std::string &key : s.contextOrder)
            {
                const ContextStats &c = s.contexts[key];
                if (c.frames == 0u && c.secs < 1.0)
                    continue;
                out += format("  %-66.66s %6.0f %7llu %8.2f %8llu %7llu %7.1f %7llu %7llu %6llu %7.1f %8s\n", key.c_str(), c.secs,
                              static_cast<unsigned long long>(c.frames), c.intervals ? c.intervalSum / c.intervals : 0.0,
                              static_cast<unsigned long long>(c.hitches), static_cast<unsigned long long>(c.bigHitches), c.worstMs,
                              static_cast<unsigned long long>(c.skippedTicks), static_cast<unsigned long long>(c.repeats),
                              static_cast<unsigned long long>(c.catchups), c.samples ? c.cpuSum / c.samples : 0.0,
                              c.gpuSamples ? format("%.1f", c.gpuSum / c.gpuSamples).c_str() : "-");
            }
            out += "\nThe worst moments (frame interval, where, what took the time)\n";
            for (const Worst &w : s.worst)
                out += format("  t=%8.2f s  %6.1f ms  %-56.56s  %s\n", w.row.tMs / 1000.0, w.intervalMs, w.context.c_str(),
                              blame(w.row).c_str());
            if (s.worst.empty())
                out += "  (no frame over 25 ms)\n";
            out += "\nF9 marks\n";
            for (const auto &[t, where] : s.marks)
                out += format("  t=%8.2f s  %s\n", t, where.c_str());
            if (s.marks.empty())
                out += "  (none)\n";
            out += "\nFiles: system.txt (the machine), frames.csv (every frame), samples.csv (every second: CPU, GPU, memory,\n"
                   "VRAM, disc), threads.csv, processes.csv (other busy programs), log.txt (the runtime's log, same clock).\n";
            writeFile(L"summary.txt", mask(out));
        }

        DWORD WINAPI samplerMain(void *)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            nameThisThread("CaptureSampler");
            Sampler &s = *g_sampler;
            for (;;)
            {
                const bool stop = WaitForSingleObject(g_stopEvent, 1000) == WAIT_OBJECT_0;
                sampleOnce(s, stop);
                if (stop)
                    break;
            }
            writeSummary(s, false);
            return 0;
        }

        // ---- crash -----------------------------------------------------------------------------
        LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;
        LONG WINAPI crashFilter(EXCEPTION_POINTERS *ep)
        {
            static std::atomic<bool> s_once{false};
            if (!s_once.exchange(true) && ep != nullptr && ep->ExceptionRecord != nullptr)
            {
                uintptr_t offset = 0;
                const std::string module = moduleOfAddress(ep->ExceptionRecord->ExceptionAddress, &offset);
                const std::string thread = threadDescription(GetCurrentThread());
                const std::string line = format("[%9.3f] [capture] CRASH: exception 0x%08lX at %s+0x%llX on thread %s - crash.dmp\n",
                                                secondsNow(), ep->ExceptionRecord->ExceptionCode, module.c_str(),
                                                static_cast<unsigned long long>(offset), thread.empty() ? "(unnamed)" : thread.c_str());
                writeAll(g_logFile, line); // directly: the pipe's reader may not get another turn
                using DumpFn = BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                              PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
                if (HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll"))
                    if (auto dump = reinterpret_cast<DumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump")))
                    {
                        HANDLE file = openOut(L"crash.dmp");
                        if (file != INVALID_HANDLE_VALUE)
                        {
                            MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), ep, FALSE};
                            dump(GetCurrentProcess(), GetCurrentProcessId(), file,
                                 static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory |
                                                            MiniDumpWithUnloadedModules),
                                 &info, nullptr, nullptr);
                            CloseHandle(file);
                        }
                    }
                writeFile(L"CRASHED.txt", line);
            }
            return g_previousFilter != nullptr ? g_previousFilter(ep) : EXCEPTION_CONTINUE_SEARCH;
        }
    }

    bool enabled()
    {
        return g_on.load(std::memory_order_relaxed);
    }

    void nameThisThread(const char *name)
    {
        static const auto s_set = reinterpret_cast<SetThreadDescriptionFn>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"));
        if (s_set != nullptr && name != nullptr)
            s_set(GetCurrentThread(), wide(name).c_str());
    }

    std::string programFolder()
    {
        wchar_t module[MAX_PATH * 4] = {};
        const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
        if (length == 0u || length >= std::size(module))
            return {};
        if (wchar_t *slash = wcsrchr(module, L'\\'))
            *slash = 0;
        return utf8(module);
    }

    std::string argumentAfter(const char *prefix)
    {
        int count = 0;
        LPWSTR *args = CommandLineToArgvW(GetCommandLineW(), &count);
        if (args == nullptr)
            return {};
        const std::wstring wanted = wide(prefix);
        std::string value;
        for (int i = 1; i < count; ++i)
            if (wcsncmp(args[i], wanted.c_str(), wanted.size()) == 0)
            {
                value = utf8(args[i] + wanted.size());
                break;
            }
        LocalFree(args);
        return value;
    }

    std::string environment(const char *name)
    {
        const std::wstring key = wide(name);
        const DWORD needed = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
        if (needed == 0u)
            return {};
        std::wstring value(needed, L'\0');
        const DWORD got = GetEnvironmentVariableW(key.c_str(), value.data(), needed);
        value.resize(got);
        return utf8(value.c_str());
    }

    void writeForBatchFile(const std::string &path, const std::string &line)
    {
        const std::wstring text = wide(line) + L"\r\n";
        const int bytes = WideCharToMultiByte(CP_OEMCP, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        std::string oem(static_cast<size_t>(std::max(bytes, 0)), '\0');
        WideCharToMultiByte(CP_OEMCP, 0, text.c_str(), static_cast<int>(text.size()), oem.data(), bytes, nullptr, nullptr);
        HANDLE file = CreateFileW(wide(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return;
        writeAll(file, oem);
        CloseHandle(file);
    }

    bool start(const std::string &folder)
    {
        if (g_on.load())
            return true;
        g_startNs = nowNs();
        g_pid = GetCurrentProcessId();
        g_folder = folder;
        g_folderW = wide(folder);
        {
            wchar_t profile[MAX_PATH] = {};
            if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0)
                g_profile = utf8(profile);
        }
        // Make the folder (and its parents).
        for (size_t i = 0; i <= g_folderW.size(); ++i)
            if (i == g_folderW.size() || g_folderW[i] == L'\\' || g_folderW[i] == L'/')
            {
                const std::wstring part = g_folderW.substr(0, i);
                if (!part.empty() && part.back() != L':')
                    CreateDirectoryW(part.c_str(), nullptr);
            }
        const DWORD attributes = GetFileAttributesW(g_folderW.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        {
            std::fprintf(stderr, "[capture] cannot make the folder %s - capture off\n", folder.c_str());
            return false;
        }
        {
            char stamp[64] = {};
            const std::time_t now = std::time(nullptr);
            std::tm tm{};
            localtime_s(&tm, &now);
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
            g_startedLocal = stamp;
        }
        g_logFile = openOut(L"log.txt");
        if (g_logFile != INVALID_HANDLE_VALUE)
        {
            logWrite(format("Project Amp log (performance capture), started %s. [seconds since the capture began]\n",
                            g_startedLocal.c_str()));
            if (!redirectStderr())
                logWrite("[capture] could not take over stderr - the log is elsewhere\n");
        }
        g_on.store(true);
        std::fprintf(stderr, "[capture] performance capture on: %s\n", folder.c_str());
        // Session 34: the capture's time 0 on the steady clock (QPC) - other tools' timings line up with it.
        std::fprintf(stderr, "[capture] time 0 = steady clock %lld ns\n", static_cast<long long>(g_startNs));

        g_framesFile = openOut(L"frames.csv");
        writeAll(g_framesFile,
                 "frame,t_ms,tick,dtick,interval_ms,post_ms,wait_ms,pump_ms,pump_max_ms,pumps,flipwait_ms,upload_ms,draw_ms,fence_ms,"
                 "swap_ms,flip_ms,vb_late_ms,gpu_ms,draws,prims,texdec,texels_k,writebacks,target_seeds,seeds_in_place,transfers,"
                 "uploads,sync_waits,stale,gs_exec_ms,prev_fence_done,skipped,mark,gpu_wait_ms,tex_hash_hits,hold_ms\n");
        g_samplesFile = openOut(L"samples.csv");
        writeAll(g_samplesFile,
                 "t_s,song,song_pos_s,screen,config,frames,fps_shown,fps_game,repeats,skipped_ticks,hitches,worst_ms,catchups,marks,"
                 "cpu_proc_pct,cpu_proc_cores,cpu_sys_pct,core_max_pct,cores_busy90,dpc_pct,intr_pct,cpu_perf_pct,cpu_nominal_mhz,"
                 "cpu_limit_mhz,mem_avail_mb,mem_load_pct,ws_mb,private_mb,commit_pct,hard_faults,page_faults,gpu3d_ours_pct,"
                 "gpu3d_all_pct,gpucopy_ours_pct,vram_ours_mb,vram_budget_mb,shared_ours_mb,shared_budget_mb,adapter_dedicated_mb,"
                 "adapter_shared_mb,vblanks,vblanks_late8,vblank_late_max_ms,disc_reads,disc_mb,disc_max_ms,disc_slow,io_read_mb,"
                 "ac_power,battery_pct,sampler_ms\n");
        g_threadsFile = openOut(L"threads.csv");
        writeAll(g_threadsFile, "t_s,thread,cpu_pct_of_one_core,context_switches\n");
        g_processesFile = openOut(L"processes.csv");
        writeAll(g_processesFile, "t_s,process,pid,cpu_pct_of_one_core,gpu3d_pct\n");

        // The machine.
        {
            std::string cpuShort, memShort, gpuShort, displayShort, windowsShort, powerShort;
            const std::string cpu = cpuSection(cpuShort);
            const std::string memory = memorySection(memShort);
            const std::string gpus = gpuSection(gpuShort);
            const std::string displays = displaySection(displayShort);
            const std::string windows = windowsSection(windowsShort, powerShort);
            {
                std::lock_guard<std::mutex> lock(g_sysMutex);
                g_shortCpu = cpuShort;
                g_shortMemory = memShort;
                g_shortGpu = gpuShort;
                g_shortDisplay = displayShort;
                g_shortWindows = windowsShort;
                g_shortPower = powerShort;
            }
            setSection("CPU", cpu);
            setSection("Memory", memory);
            setSection("GPUs (DXGI)", gpus);
            setSection("Displays", displays);
            setSection("Windows", windows);
            setSection("This program", processSection());
        }
        g_previousFilter = SetUnhandledExceptionFilter(crashFilter);

        g_sampler = new Sampler();
        Sampler &s = *g_sampler;
        s.query = ntdll<NtQuerySystemInformationFn>("NtQuerySystemInformation");
        s.threadQuery = ntdll<NtQueryInformationThreadFn>("NtQueryInformationThread");
        if (PdhOpenQueryW(nullptr, 0, &s.cpuQuery) == ERROR_SUCCESS)
        {
            if (PdhAddEnglishCounterW(s.cpuQuery, L"\\Processor Information(_Total)\\% Processor Performance", 0, &s.perf) != ERROR_SUCCESS)
                s.perf = nullptr;
            if (PdhAddEnglishCounterW(s.cpuQuery, L"\\Processor Information(_Total)\\Processor Frequency", 0, &s.freq) != ERROR_SUCCESS)
                s.freq = nullptr;
            PdhCollectQueryData(s.cpuQuery);
        }
        if (PdhOpenQueryW(nullptr, 0, &s.gpuQuery) == ERROR_SUCCESS)
        {
            if (PdhAddEnglishCounterW(s.gpuQuery, L"\\GPU Engine(*)\\Utilization Percentage", 0, &s.engine) != ERROR_SUCCESS)
                s.engine = nullptr;
            if (PdhAddEnglishCounterW(s.gpuQuery, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &s.adapterDedicated) != ERROR_SUCCESS)
                s.adapterDedicated = nullptr;
            if (PdhAddEnglishCounterW(s.gpuQuery, L"\\GPU Adapter Memory(*)\\Shared Usage", 0, &s.adapterShared) != ERROR_SUCCESS)
                s.adapterShared = nullptr;
            if (s.engine == nullptr)
            {
                PdhCloseQuery(s.gpuQuery);
                s.gpuQuery = nullptr;
                std::fprintf(stderr, "[capture] no GPU counters on this Windows (GPU engine use not recorded)\n");
            }
        }
        sampleOnce(s, false); // the baselines
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_samplerThread = CreateThread(nullptr, 0, samplerMain, nullptr, 0, nullptr);
        g_noteUntilNs.store(0);
        return true;
    }

    void finish()
    {
        if (!g_on.load() || g_finished.exchange(true))
            return;
        std::fprintf(stderr, "[capture] finishing\n");
        if (g_stopEvent != nullptr)
            SetEvent(g_stopEvent);
        if (g_samplerThread != nullptr)
        {
            WaitForSingleObject(g_samplerThread, 5000);
            CloseHandle(g_samplerThread);
            g_samplerThread = nullptr;
        }
        if (!g_settingsPath.empty())
            CopyFileW(wide(g_settingsPath).c_str(), (g_folderW + L"\\settings.ini").c_str(), FALSE);
        for (HANDLE *h : {&g_framesFile, &g_samplesFile, &g_threadsFile, &g_processesFile})
            if (*h != INVALID_HANDLE_VALUE)
            {
                CloseHandle(*h);
                *h = INVALID_HANDLE_VALUE;
            }
        std::fprintf(stderr, "[capture] done\n");
        drainLog();
        std::lock_guard<std::mutex> lock(g_logFileMutex);
        if (g_logFile != INVALID_HANDLE_VALUE)
        {
            CloseHandle(g_logFile);
            g_logFile = INVALID_HANDLE_VALUE;
        }
    }

    void noteGl(const char *vendor, const char *renderer, const char *version, const char *glsl, const std::string &extras)
    {
        if (!enabled())
            return;
        {
            std::lock_guard<std::mutex> lock(g_adapterMutex);
            g_glRenderer = renderer ? renderer : "?";
        }
        std::string body = format("Renderer: %s\nVersion: %s\nVendor: %s\nGLSL: %s\n", renderer ? renderer : "?", version ? version : "?",
                                  vendor ? vendor : "?", glsl ? glsl : "?");
        body += extras;
        setSection("OpenGL (what the game renders with)", body);
    }

    void noteDisc(bool drive, const std::string &description)
    {
        if (!enabled())
            return;
        std::string body;
        if (drive)
            body = "A disc in the drive " + description + ": " + driveOf(wide(description.substr(0, 2) + "\\")) + "\n";
        else
            body = "Disc image " + description + "\nOn: " + driveOf(wide(description)) + "\n";
        {
            std::lock_guard<std::mutex> lock(g_sysMutex);
            g_shortDisc = trim(body.substr(body.find(drive ? ": " : "On: ") + (drive ? 2 : 4)));
        }
        setSection("Disc", body);
    }

    void noteSettingsFile(const std::string &path)
    {
        if (!enabled())
            return;
        g_settingsPath = path;
        CopyFileW(wide(path).c_str(), (g_folderW + L"\\settings-start.ini").c_str(), FALSE);
    }

    void setGuestRam(const uint8_t *rdram)
    {
        g_rdram = rdram;
    }

    void screen(const char *name)
    {
        if (!enabled() || name == nullptr)
            return;
        std::string text;
        for (int i = 0; i < 40 && name[i] != 0; ++i)
            text += (name[i] >= 32 && name[i] < 127) ? name[i] : '?';
        std::lock_guard<std::mutex> lock(g_contextMutex);
        g_screen = text;
    }

    void config(const std::string &key)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_contextMutex);
        g_config = key;
    }

    void frame(const Frame &f)
    {
        if (!enabled())
            return;
        Row r;
        r.index = g_frameIndex++;
        r.serial = f.serial;
        r.tick = f.tick;
        r.skipped = f.skipped;
        r.prevFenceDone = f.prevFenceDone;
        r.marked = g_markPending.exchange(false);
        auto ms = [](int64_t from, int64_t to) { return from != 0 && to != 0 && to >= from ? static_cast<double>(to - from) * 1e-6 : -1.0; };
        const int64_t end = f.swapEnd != 0 ? f.swapEnd : (f.uploaded != 0 ? f.uploaded : nowNs());
        r.tMs = static_cast<double>(end - g_startNs) * 1e-6;
        r.dtick = g_havePrev ? static_cast<int64_t>(f.tick) - static_cast<int64_t>(g_prevFrame.tick) : 1;
        if (!f.skipped)
        {
            r.intervalMs = ms(g_prevSwapEnd, f.swapEnd);
            r.postMs = ms(g_prevSwapEnd, f.loopTop);
        }
        r.waitMs = ms(f.loopTop, f.tickSeen);
        r.pumpMs = static_cast<double>(f.pumpNs) * 1e-6;
        r.pumpMaxMs = static_cast<double>(f.pumpMaxNs) * 1e-6;
        r.holdMs = static_cast<double>(f.holdNs) * 1e-6;
        r.pumps = f.pumps;
        r.flipWaitMs = ms(f.tickSeen, f.stage0);
        r.uploadMs = ms(f.stage0, f.uploaded);
        r.drawMs = ms(f.uploaded, f.drawn);
        r.fenceMs = ms(f.drawn, f.fenceDone);
        if (r.fenceMs >= 0.0)
            r.fenceMs = std::max(0.0, r.fenceMs - static_cast<double>(f.holdNs) * 1e-6); // session 34: the hold is hold_ms
        r.swapMs = ms(f.swapBegin, f.swapEnd);
        r.flipMs = ms(f.vblank, f.flip);
        r.vbLateMs = static_cast<double>(g_vbLateMaxUs.exchange(0)) / 1000.0;
        if (g_havePrev)
        {
            for (int i = 0; i < GsCount; ++i)
                r.gs[i] = f.gs[i] >= g_prevFrame.gs[i] ? f.gs[i] - g_prevFrame.gs[i] : 0u;
            r.gsExecMs = std::max(0.0, f.gsExecMs - g_prevFrame.gsExecMs);
        }
        g_prevFrame = f;
        g_havePrev = true;
        if (f.swapEnd != 0)
            g_prevSwapEnd = f.swapEnd;
        std::lock_guard<std::mutex> lock(g_frameMutex);
        g_rows.push_back(r);
    }

    void gpuTime(uint64_t serial, double ms)
    {
        if (!enabled())
            return;
        std::lock_guard<std::mutex> lock(g_frameMutex);
        GpuSlot &slot = g_gpu[serial % std::size(g_gpu)];
        slot.serial = serial;
        slot.ms = static_cast<float>(ms);
    }

    void vblank(double lateMs)
    {
        if (!enabled())
            return;
        const int64_t us = static_cast<int64_t>(std::max(0.0, lateMs) * 1000.0);
        atomicMax(g_vbLateMaxUs, us);
        atomicMax(g_vbLateMaxWindowUs, us);
        g_vbCount.fetch_add(1u, std::memory_order_relaxed);
        if (lateMs > 8.0)
            g_vbLate8.fetch_add(1u, std::memory_order_relaxed);
    }

    void discRead(uint64_t bytes, int64_t ns)
    {
        if (!enabled())
            return;
        g_discReads.fetch_add(1u, std::memory_order_relaxed);
        g_discBytes.fetch_add(bytes, std::memory_order_relaxed);
        g_discSumNs.fetch_add(ns, std::memory_order_relaxed);
        atomicMax(g_discMaxNs, ns);
        if (ns > 30000000ll)
        {
            g_discSlow.fetch_add(1u, std::memory_order_relaxed);
            std::fprintf(stderr, "[capture] slow disc read: %.1f ms for %llu KB\n", static_cast<double>(ns) * 1e-6,
                         static_cast<unsigned long long>(bytes / 1024u));
        }
    }

    void mark()
    {
        if (!enabled())
            return;
        g_markPending.store(true);
        g_marks.fetch_add(1u);
        g_markToastUntilNs.store(nowNs() + 2000000000ll);
        std::fprintf(stderr, "[capture] F9 MARK #%u - the player saw something here\n", g_marks.load());
    }

    const char *overlayText()
    {
        if (!enabled())
            return nullptr;
        const int64_t now = nowNs();
        if (now < g_markToastUntilNs.load(std::memory_order_relaxed))
            return "Marked (F9)";
        int64_t until = g_noteUntilNs.load(std::memory_order_relaxed);
        if (until == 0)
        {
            until = now + 12000000000ll; // from the first frame drawn
            g_noteUntilNs.store(until);
        }
        return now < until ? "Performance capture is on - press F9 right after you see a stutter" : nullptr;
    }
#else
    bool enabled() { return false; }
    bool start(const std::string &) { return false; }
    void finish() {}
    void nameThisThread(const char *) {}
    std::string programFolder() { return {}; }
    std::string argumentAfter(const char *) { return {}; }
    void writeForBatchFile(const std::string &, const std::string &) {}
    std::string environment(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr ? std::string(value) : std::string();
    }
    void noteGl(const char *, const char *, const char *, const char *, const std::string &) {}
    void noteDisc(bool, const std::string &) {}
    void noteSettingsFile(const std::string &) {}
    void setGuestRam(const uint8_t *) {}
    void screen(const char *) {}
    void config(const std::string &) {}
    void frame(const Frame &) {}
    void gpuTime(uint64_t, double) {}
    void vblank(double) {}
    void discRead(uint64_t, int64_t) {}
    void mark() {}
    const char *overlayText() { return nullptr; }
#endif
}
