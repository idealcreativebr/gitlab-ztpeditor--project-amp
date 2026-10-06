#include "runtime/ps2_disc.h"
#include "runtime/ps2_capture.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <list>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace ps2disc
{
    namespace
    {
        std::unique_ptr<Disc> g_current;

        std::filesystem::path utf8Path(const std::string &utf8)
        {
            return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
        }

        std::string pathUtf8(const std::filesystem::path &path)
        {
            const std::u8string text = path.u8string();
            return std::string(text.begin(), text.end());
        }

        std::string toLower(std::string text)
        {
            for (char &c : text)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return text;
        }

        // "\GEN\MAIN.ARK;1" -> {"gen", "main.ark"}
        std::vector<std::string> splitIsoPath(const std::string &path)
        {
            std::string text = path;
            const size_t colon = text.find(':');
            if (colon != std::string::npos && colon < 8u)
                text = text.substr(colon + 1u); // "cdrom0:" and the like
            std::vector<std::string> parts;
            std::string current;
            auto flush = [&]()
            {
                if (current.empty())
                    return;
                const size_t version = current.find(';');
                if (version != std::string::npos)
                    current.resize(version);
                if (!current.empty() && current != ".")
                    parts.push_back(toLower(current));
                current.clear();
            };
            for (char c : text)
            {
                if (c == '\\' || c == '/')
                    flush();
                else
                    current.push_back(c);
            }
            flush();
            return parts;
        }

        // Drives (measured on the user's drive with the Amplitude disc, session 22: seeks 100-240 ms;
        // sequential 2 MB/s in 2 MB requests, 4.9 MB/s in 4 MB ones - the drive only spins up under
        // sustained demand, so reads are large and the read-ahead deep).
        constexpr uint32_t kBlockSectors = 32u;                         // 64 KB cache blocks
        constexpr uint32_t kBlockBytes = kBlockSectors * kSectorSize;
        constexpr uint32_t kMaxRunBlocks = 64u;                         // one device read: up to 4 MB
        constexpr size_t kCacheBlocks = 4096u;                          // 256 MB
        constexpr uint32_t kReadAheadBlocks = 96u;                      // 6 MB beyond each request
    }

    const ExpectedGame &expectedGame()
    {
        static const ExpectedGame s_game;
        return s_game;
    }

    uint32_t crc32(const uint8_t *data, size_t size)
    {
        static uint32_t s_table[256] = {};
        static bool s_ready = false;
        if (!s_ready)
        {
            for (uint32_t i = 0; i < 256u; ++i)
            {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : (c >> 1);
                s_table[i] = c;
            }
            s_ready = true;
        }
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < size; ++i)
            crc = s_table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        return crc ^ 0xFFFFFFFFu;
    }

    struct Disc::Impl
    {
        Kind kind = Kind::Image;
        std::string description;
        uint64_t sectors = 0;
#if defined(_WIN32)
        HANDLE handle = INVALID_HANDLE_VALUE;
#else
        std::FILE *file = nullptr;
#endif
        std::mutex ioMutex; // images: one positional read at a time is plenty
        std::atomic<uint64_t> readErrors{0};
        std::atomic<int64_t> waitingSinceNs{0}; // when a demanded read began failing (0 = it does not)
        unsigned long lastError = 0;            // worker thread: the OS error of the last failed read

        // Drives only: the block cache and its worker.
        std::mutex mutex;
        std::condition_variable arrived;  // a block was cached (or failed)
        std::condition_variable wanted;   // the worker has something to do
        std::unordered_map<uint64_t, std::pair<std::unique_ptr<uint8_t[]>, std::list<uint64_t>::iterator>> blocks;
        std::list<uint64_t> lru;          // front = most recent
        std::deque<uint64_t> demand;      // blocks a reader waits for
        std::deque<uint64_t> ahead;       // read-ahead
        std::unordered_set<uint64_t> queued;
        std::unordered_set<uint64_t> urgent; // the part of `queued` a reader waits for
        std::unordered_set<uint64_t> failed;
        std::thread worker;
        bool stopping = false;

        ~Impl()
        {
            if (worker.joinable())
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stopping = true;
                }
                wanted.notify_all();
                worker.join();
            }
#if defined(_WIN32)
            if (handle != INVALID_HANDLE_VALUE)
                CloseHandle(handle);
#else
            if (file)
                std::fclose(file);
#endif
        }

        // Whole sectors from the device, at a sector offset. Thread-safe (positional).
        bool rawRead(uint64_t lsn, uint32_t count, uint8_t *dst)
        {
            if (count == 0u)
                return true;
#if defined(_WIN32)
            const uint64_t offset = lsn * kSectorSize;
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
            DWORD got = 0;
            const DWORD want = count * kSectorSize;
            std::lock_guard<std::mutex> lock(ioMutex);
            if (!ReadFile(handle, dst, want, &got, &ov) || got != want)
            {
                lastError = GetLastError();
                if (got < want)
                    std::memset(dst + got, 0, want - got);
                return false;
            }
            return true;
#else
            std::lock_guard<std::mutex> lock(ioMutex);
            if (fseeko(file, static_cast<off_t>(lsn * kSectorSize), SEEK_SET) != 0)
                return false;
            const size_t want = static_cast<size_t>(count) * kSectorSize;
            const size_t got = std::fread(dst, 1, want, file);
            if (got < want)
                std::memset(dst + got, 0, want - got);
            return got == want;
#endif
        }

        void touch(uint64_t block)
        {
            auto it = blocks.find(block);
            if (it != blocks.end())
            {
                lru.erase(it->second.second);
                lru.push_front(block);
                it->second.second = lru.begin();
            }
        }

        void workerLoop()
        {
            capture::nameThisThread("DiscReader");
#if defined(_WIN32)
            // The drive read buffer: page-aligned, as some optical drivers insist.
            uint8_t *buffer = static_cast<uint8_t *>(
                VirtualAlloc(nullptr, kMaxRunBlocks * kBlockBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
#else
            uint8_t *buffer = static_cast<uint8_t *>(std::malloc(kMaxRunBlocks * kBlockBytes));
#endif
            const uint64_t totalBlocks = (sectors + kBlockSectors - 1u) / kBlockSectors;
            for (;;)
            {
                uint64_t first = 0;
                uint32_t run = 0;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    wanted.wait(lock, [&]() { return stopping || !demand.empty() || !ahead.empty(); });
                    if (stopping)
                        break;
                    const bool isDemand = !demand.empty();
                    std::deque<uint64_t> &queue = isDemand ? demand : ahead;
                    first = queue.front();
                    queue.pop_front();
                    if (blocks.count(first) != 0u || first >= totalBlocks)
                    {
                        queued.erase(first);
                        urgent.erase(first);
                        continue;
                    }
                    // Extend over the blocks after it that are wanted too (one seek, one read) - for a
                    // reader that waits, only over what it waits for: read-ahead must not delay it.
                    const std::unordered_set<uint64_t> &extendOver = isDemand ? urgent : queued;
                    run = 1u;
                    while (run < kMaxRunBlocks && first + run < totalBlocks && extendOver.count(first + run) != 0u &&
                           blocks.count(first + run) == 0u)
                        ++run;
                }
                const uint64_t lsn = first * kBlockSectors;
                const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(run) * kBlockSectors, sectors - lsn));
                // A read the drive cannot do is retried until it can (the disc is back, or clean) -
                // unless it is only read-ahead, which is simply dropped.
                bool ok = rawRead(lsn, count, buffer);
                bool demanded = false;
                if (!ok)
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    for (uint32_t b = 0; b < run && !demanded; ++b)
                        demanded = urgent.count(first + b) != 0u;
                }
                if (!ok)
                    std::fprintf(stderr, "[disc] %s read of %u sectors at LSN 0x%llX failed (error %lu)%s\n",
                                 description.c_str(), count, static_cast<unsigned long long>(lsn), lastError,
                                 demanded ? " - retrying" : " (read-ahead, dropped)");
                int retries = 0;
                while (!ok && demanded)
                {
                    if (waitingSinceNs.load(std::memory_order_relaxed) == 0)
                        waitingSinceNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch()).count(),
                                             std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (stopping)
                            break;
                    }
                    ok = rawRead(lsn, count, buffer);
                    ++retries;
                }
                if (retries != 0)
                    std::fprintf(stderr, "[disc] %s: %s after %d retries (last error %lu)\n", description.c_str(),
                                 ok ? "read again" : "gave up", retries, lastError);
                waitingSinceNs.store(0, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    for (uint32_t b = 0; b < run; ++b)
                    {
                        const uint64_t block = first + b;
                        queued.erase(block);
                        urgent.erase(block);
                        if (!ok)
                        {
                            failed.insert(block);
                            continue;
                        }
                        failed.erase(block);
                        std::unique_ptr<uint8_t[]> data(new uint8_t[kBlockBytes]);
                        std::memcpy(data.get(), buffer + static_cast<size_t>(b) * kBlockBytes, kBlockBytes);
                        lru.push_front(block);
                        blocks[block] = {std::move(data), lru.begin()};
                        while (blocks.size() > kCacheBlocks)
                        {
                            const uint64_t victim = lru.back();
                            lru.pop_back();
                            blocks.erase(victim);
                        }
                    }
                    if (!ok)
                        readErrors.fetch_add(1u, std::memory_order_relaxed);
                }
                arrived.notify_all();
            }
#if defined(_WIN32)
            VirtualFree(buffer, 0, MEM_RELEASE);
#else
            std::free(buffer);
#endif
        }

        // Caller holds `mutex`. Queues the blocks of [first, last] that are missing, then the
        // read-ahead after them.
        void queueRange(uint64_t first, uint64_t last, bool isUrgent)
        {
            const uint64_t totalBlocks = (sectors + kBlockSectors - 1u) / kBlockSectors;
            for (uint64_t b = first; b <= last && b < totalBlocks; ++b)
            {
                if (blocks.count(b) != 0u)
                {
                    touch(b);
                    continue;
                }
                if (isUrgent)
                {
                    failed.erase(b);
                    if (urgent.insert(b).second)
                        demand.push_back(b);
                    queued.insert(b);
                }
                else if (queued.insert(b).second)
                    ahead.push_back(b);
            }
            for (uint64_t b = last + 1u; b <= last + kReadAheadBlocks && b < totalBlocks; ++b)
            {
                if (blocks.count(b) == 0u && queued.insert(b).second)
                    ahead.push_back(b);
            }
            wanted.notify_one();
        }

        bool cachedRead(uint64_t offset, size_t size, uint8_t *dst, bool wait)
        {
            const uint64_t firstBlock = offset / kBlockBytes;
            const uint64_t lastBlock = (offset + size - 1u) / kBlockBytes;
            std::unique_lock<std::mutex> lock(mutex);
            queueRange(firstBlock, lastBlock, true);
            for (uint64_t b = firstBlock; b <= lastBlock; ++b)
            {
                if (blocks.count(b) == 0u)
                {
                    if (!wait)
                        return false;
                    arrived.wait(lock, [&]() { return blocks.count(b) != 0u || failed.count(b) != 0u; });
                    if (blocks.count(b) == 0u)
                        return false;
                }
            }
            // Everything is here: copy under the lock (nothing can be evicted meanwhile).
            for (uint64_t b = firstBlock; b <= lastBlock; ++b)
            {
                const uint8_t *data = blocks[b].first.get();
                const uint64_t blockStart = b * kBlockBytes;
                const uint64_t from = std::max(offset, blockStart);
                const uint64_t to = std::min<uint64_t>(offset + size, blockStart + kBlockBytes);
                std::memcpy(dst + (from - offset), data + (from - blockStart), static_cast<size_t>(to - from));
                touch(b);
            }
            return true;
        }
    };

    Disc::Disc() : m_impl(std::make_unique<Impl>()) {}
    Disc::~Disc() = default;

    Disc::Kind Disc::kind() const { return m_impl->kind; }
    const std::string &Disc::description() const { return m_impl->description; }
    uint64_t Disc::sectorCount() const { return m_impl->sectors; }

    uint64_t Disc::takeReadErrors()
    {
        return m_impl->readErrors.exchange(0u, std::memory_order_relaxed);
    }

    bool Disc::waitingForMedia() const
    {
        // Two seconds of failing reads, not one hiccup (a drive spinning back up can refuse a read).
        const int64_t since = m_impl->waitingSinceNs.load(std::memory_order_relaxed);
        if (since == 0)
            return false;
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        return now - since >= 2000000000ll;
    }

    std::unique_ptr<Disc> Disc::openImage(const std::string &path, std::string &error)
    {
        std::unique_ptr<Disc> disc(new Disc());
        Impl &d = *disc->m_impl;
        d.kind = Kind::Image;
        d.description = path;
        const std::filesystem::path fsPath = utf8Path(path);
        std::error_code ec;
        const uint64_t size = std::filesystem::file_size(fsPath, ec);
        if (ec)
        {
            error = "The file could not be opened.";
            return nullptr;
        }
#if defined(_WIN32)
        d.handle = CreateFileW(fsPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (d.handle == INVALID_HANDLE_VALUE)
        {
            error = "The file could not be opened.";
            return nullptr;
        }
#else
        d.file = std::fopen(fsPath.c_str(), "rb");
        if (!d.file)
        {
            error = "The file could not be opened.";
            return nullptr;
        }
#endif
        if (size % kSectorSize != 0u || size < 32u * kSectorSize)
        {
            error = "This is not a DVD image (.iso with 2048-byte sectors).";
            return nullptr;
        }
        d.sectors = size / kSectorSize;
        uint8_t pvd[kSectorSize];
        if (!d.rawRead(16u, 1u, pvd) || pvd[0] != 1u || std::memcmp(pvd + 1, "CD001", 5) != 0)
        {
            error = "This is not a DVD image (.iso with 2048-byte sectors).";
            return nullptr;
        }
        return disc;
    }

    std::unique_ptr<Disc> Disc::openDrive(char letter, std::string &error)
    {
        std::unique_ptr<Disc> disc(new Disc());
        Impl &d = *disc->m_impl;
        d.kind = Kind::Drive;
        letter = static_cast<char>(std::toupper(static_cast<unsigned char>(letter)));
        d.description = std::string(1, letter) + ":";
#if defined(_WIN32)
        const UINT oldMode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
        wchar_t device[] = L"\\\\.\\X:";
        device[4] = static_cast<wchar_t>(letter);
        d.handle = CreateFileW(device, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        SetErrorMode(oldMode);
        if (d.handle == INVALID_HANDLE_VALUE)
        {
            error = "The drive could not be opened.";
            return nullptr;
        }
        // Let the volume be read past what its file system claims (UDF/ISO9660 bridge discs).
        DWORD returned = 0;
        DeviceIoControl(d.handle, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &returned, nullptr);
        // The size from the ISO9660 volume descriptor: robust on every optical driver.
        uint8_t *pvd = static_cast<uint8_t *>(VirtualAlloc(nullptr, kSectorSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        d.sectors = 17u; // enough to read the descriptor
        const bool ok = d.rawRead(16u, 1u, pvd) && pvd[0] == 1u && std::memcmp(pvd + 1, "CD001", 5) == 0;
        uint32_t volumeSectors = 0;
        if (ok)
            std::memcpy(&volumeSectors, pvd + 80, sizeof(volumeSectors));
        VirtualFree(pvd, 0, MEM_RELEASE);
        if (!ok || volumeSectors < 32u)
        {
            error = "No readable disc is in drive " + d.description + ".";
            return nullptr;
        }
        d.sectors = volumeSectors;
        d.worker = std::thread([&d]() { d.workerLoop(); });
        return disc;
#else
        (void)letter;
        error = "Reading a disc drive is only supported on Windows.";
        return nullptr;
#endif
    }

    bool Disc::read(uint64_t lsn, uint32_t sectors, uint8_t *dst)
    {
        return readBytes(lsn * kSectorSize, static_cast<size_t>(sectors) * kSectorSize, dst);
    }

    bool Disc::readBytes(uint64_t offset, size_t size, uint8_t *dst)
    {
        if (size == 0u)
            return true;
        // Session 32: how long each read takes, for the performance capture (a slow drive stalls
        // whichever game thread asked).
        struct Timed
        {
            size_t bytes;
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            ~Timed()
            {
                if (capture::enabled())
                    capture::discRead(bytes, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - start).count());
            }
        } timed{size};
        Impl &d = *m_impl;
        const uint64_t end = d.sectors * kSectorSize;
        if (offset >= end)
        {
            std::memset(dst, 0, size);
            return false;
        }
        size_t inside = static_cast<size_t>(std::min<uint64_t>(size, end - offset));
        bool ok = true;
        if (d.kind == Kind::Drive)
            ok = d.cachedRead(offset, inside, dst, true);
        else if (offset % kSectorSize == 0u && inside % kSectorSize == 0u)
            ok = d.rawRead(offset / kSectorSize, static_cast<uint32_t>(inside / kSectorSize), dst);
        else
        {
            // Unaligned: whole sectors through a bounce buffer.
            const uint64_t firstLsn = offset / kSectorSize;
            const uint64_t lastLsn = (offset + inside - 1u) / kSectorSize;
            std::vector<uint8_t> bounce(static_cast<size_t>(lastLsn - firstLsn + 1u) * kSectorSize);
            ok = d.rawRead(firstLsn, static_cast<uint32_t>(lastLsn - firstLsn + 1u), bounce.data());
            std::memcpy(dst, bounce.data() + (offset - firstLsn * kSectorSize), inside);
        }
        if (inside < size)
        {
            std::memset(dst + inside, 0, size - inside);
            ok = false;
        }
        if (!ok)
            d.readErrors.fetch_add(1u, std::memory_order_relaxed);
        return ok;
    }

    void Disc::request(uint64_t offset, size_t size)
    {
        Impl &d = *m_impl;
        if (d.kind != Kind::Drive || size == 0u)
            return;
        const uint64_t end = d.sectors * kSectorSize;
        if (offset >= end)
            return;
        size = static_cast<size_t>(std::min<uint64_t>(size, end - offset));
        std::lock_guard<std::mutex> lock(d.mutex);
        d.queueRange(offset / kBlockBytes, (offset + size - 1u) / kBlockBytes, true);
    }

    bool Disc::ready(uint64_t offset, size_t size)
    {
        Impl &d = *m_impl;
        if (d.kind != Kind::Drive || size == 0u)
            return true;
        const uint64_t end = d.sectors * kSectorSize;
        if (offset >= end)
            return true;
        size = static_cast<size_t>(std::min<uint64_t>(size, end - offset));
        std::lock_guard<std::mutex> lock(d.mutex);
        for (uint64_t b = offset / kBlockBytes; b <= (offset + size - 1u) / kBlockBytes; ++b)
        {
            if (d.blocks.count(b) == 0u && d.failed.count(b) == 0u)
                return false;
        }
        return true;
    }

    bool Disc::find(const std::string &path, Entry &out)
    {
        uint8_t pvd[kSectorSize];
        if (!read(16u, 1u, pvd) || pvd[0] != 1u || std::memcmp(pvd + 1, "CD001", 5) != 0)
            return false;
        Entry current;
        std::memcpy(&current.lsn, pvd + 156 + 2, 4);
        std::memcpy(&current.size, pvd + 156 + 10, 4);
        current.directory = true;
        for (const std::string &name : splitIsoPath(path))
        {
            if (!current.directory || current.size == 0u || current.size > 16u * 1024u * 1024u)
                return false;
            std::vector<uint8_t> dir(((current.size + kSectorSize - 1u) / kSectorSize) * kSectorSize);
            if (!read(current.lsn, static_cast<uint32_t>(dir.size() / kSectorSize), dir.data()))
                return false;
            bool found = false;
            size_t pos = 0;
            while (pos < current.size)
            {
                const uint8_t length = dir[pos];
                if (length == 0u)
                {
                    pos = (pos / kSectorSize + 1u) * kSectorSize; // records never span sectors
                    continue;
                }
                if (length < 34u || pos + length > dir.size())
                    return false;
                const uint8_t nameLength = dir[pos + 32];
                if (33u + nameLength <= length)
                {
                    std::string entryName(reinterpret_cast<const char *>(&dir[pos + 33]), nameLength);
                    const size_t version = entryName.find(';');
                    if (version != std::string::npos)
                        entryName.resize(version);
                    if (toLower(entryName) == name)
                    {
                        Entry next;
                        std::memcpy(&next.lsn, &dir[pos + 2], 4);
                        std::memcpy(&next.size, &dir[pos + 10], 4);
                        next.directory = (dir[pos + 25] & 0x02u) != 0u;
                        current = next;
                        found = true;
                        break;
                    }
                }
                pos += length;
            }
            if (!found)
                return false;
        }
        out = current;
        return true;
    }

    bool Disc::readFile(const std::string &path, std::vector<uint8_t> &out)
    {
        Entry entry;
        if (!find(path, entry) || entry.directory)
            return false;
        out.resize(entry.size);
        return entry.size == 0u || readBytes(static_cast<uint64_t>(entry.lsn) * kSectorSize, entry.size, out.data());
    }

    Identity Disc::identify()
    {
        Identity id;
        const ExpectedGame &game = expectedGame();
        uint8_t pvd[kSectorSize];
        if (!read(16u, 1u, pvd) || pvd[0] != 1u || std::memcmp(pvd + 1, "CD001", 5) != 0)
        {
            id.message = "The disc could not be read.";
            return id;
        }
        id.readable = true;
        id.volumeLabel.assign(reinterpret_cast<const char *>(pvd + 40), 32);
        while (!id.volumeLabel.empty() && (id.volumeLabel.back() == ' ' || id.volumeLabel.back() == '\0'))
            id.volumeLabel.pop_back();

        std::vector<uint8_t> cnf;
        if (!readFile("SYSTEM.CNF", cnf))
        {
            id.message = "This is not a PlayStation 2 disc (no SYSTEM.CNF).";
            return id;
        }
        const std::string text(cnf.begin(), cnf.end());
        const size_t boot = text.find("BOOT2");
        if (boot == std::string::npos)
        {
            id.message = "This is not a PlayStation 2 game disc.";
            return id;
        }
        size_t start = text.find_first_of("\\/:", boot);
        if (start != std::string::npos && text[start] == ':')
            start = text.find_first_not_of("\\/", start + 1u);
        else if (start != std::string::npos)
            start += 1u;
        size_t stop = start == std::string::npos ? std::string::npos : text.find_first_of(";\r\n", start);
        if (start == std::string::npos || stop == std::string::npos)
        {
            id.message = "This is not a PlayStation 2 game disc.";
            return id;
        }
        id.bootElf = text.substr(start, stop - start);
        std::vector<uint8_t> elf;
        if (!readFile(id.bootElf, elf))
        {
            id.message = "The disc's game program could not be read.";
            return id;
        }
        id.elfCrc32 = crc32(elf.data(), elf.size());
        if (toLower(id.bootElf) != toLower(game.bootElf))
        {
            id.message = "This disc is " + id.bootElf + " - " + game.title + " (" + game.serial + ") is needed.";
            return id;
        }
        if (id.elfCrc32 != game.elfCrc32)
        {
            char crc[16];
            std::snprintf(crc, sizeof(crc), "%08X", id.elfCrc32);
            id.message = std::string("This is a different version of ") + game.title + " (program CRC " + crc +
                         "). This port needs " + game.serial + " version 1.00.";
            return id;
        }
        id.matches = true;
        id.message = std::string(game.title) + " (" + game.serial + ") - ready.";
        return id;
    }

    Disc *current()
    {
        return g_current.get();
    }

    void setCurrent(std::unique_ptr<Disc> disc)
    {
        g_current = std::move(disc);
    }

    std::vector<DriveInfo> listDrives()
    {
        std::vector<DriveInfo> drives;
#if defined(_WIN32)
        const UINT oldMode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            wchar_t root[] = L"X:\\";
            root[0] = static_cast<wchar_t>(L'A' + i);
            if (GetDriveTypeW(root) != DRIVE_CDROM)
                continue;
            DriveInfo info;
            info.letter = static_cast<char>('A' + i);
            wchar_t label[MAX_PATH + 1] = {};
            if (GetVolumeInformationW(root, label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0))
            {
                info.mediaPresent = true;
                const int bytes = WideCharToMultiByte(CP_UTF8, 0, label, -1, nullptr, 0, nullptr, nullptr);
                if (bytes > 1)
                {
                    info.label.resize(static_cast<size_t>(bytes - 1));
                    WideCharToMultiByte(CP_UTF8, 0, label, -1, info.label.data(), bytes, nullptr, nullptr);
                }
            }
            drives.push_back(info);
        }
        SetErrorMode(oldMode);
#endif
        return drives;
    }

    std::string chooseImageFile(void *owner)
    {
#if defined(_WIN32)
        wchar_t file[MAX_PATH * 4] = {};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = static_cast<HWND>(owner);
        ofn.lpstrFilter = L"PlayStation 2 disc images (*.iso, *.img)\0*.iso;*.img\0All files (*.*)\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = static_cast<DWORD>(std::size(file));
        ofn.lpstrTitle = L"Choose your Amplitude disc image";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&ofn))
            return {};
        return pathUtf8(std::filesystem::path(file));
#else
        (void)owner;
        return {};
#endif
    }

    std::string sourceToSetting(const Disc &disc)
    {
        if (disc.kind() == Disc::Kind::Drive)
            return "drive:" + disc.description().substr(0, 1);
        return disc.description();
    }

    std::unique_ptr<Disc> openFromSetting(const std::string &setting, std::string &error)
    {
        if (setting.size() >= 7u && toLower(setting.substr(0, 6)) == "drive:")
            return Disc::openDrive(setting[6], error);
        if (setting.empty())
        {
            error = "No disc has been chosen yet.";
            return nullptr;
        }
        return Disc::openImage(setting, error);
    }

    std::string userDataDirectory()
    {
        static const std::string s_dir = []() -> std::string
        {
            if (const char *overrideDir = std::getenv("PS2X_USERDATA"); overrideDir && *overrideDir)
            {
                std::error_code ec;
                std::filesystem::create_directories(utf8Path(overrideDir), ec);
                return overrideDir;
            }
            std::filesystem::path exeDir;
#if defined(_WIN32)
            wchar_t module[MAX_PATH * 4] = {};
            const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
            if (length > 0u && length < std::size(module))
                exeDir = std::filesystem::path(module).parent_path();
#endif
            auto writable = [](const std::filesystem::path &dir)
            {
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                if (ec)
                    return false;
                const std::filesystem::path probe = dir / ".write-test";
                std::FILE *f = nullptr;
#if defined(_WIN32)
                f = _wfopen(probe.c_str(), L"wb");
#else
                f = std::fopen(probe.c_str(), "wb");
#endif
                if (!f)
                    return false;
                std::fclose(f);
                std::filesystem::remove(probe, ec);
                return true;
            };
            // Portable: the zip ships an empty userdata folder beside the exe. An installed copy has
            // none (and Program Files is not writable), so its data goes to the roaming profile.
            std::error_code ec;
            if (!exeDir.empty() && std::filesystem::is_directory(exeDir / "userdata", ec) && writable(exeDir / "userdata"))
                return pathUtf8(exeDir / "userdata");
#if defined(_WIN32)
            PWSTR roaming = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roaming)) && roaming)
            {
                const std::filesystem::path dir = std::filesystem::path(roaming) / "Project Amp";
                CoTaskMemFree(roaming);
                if (writable(dir))
                    return pathUtf8(dir);
            }
#endif
            return pathUtf8(std::filesystem::current_path());
        }();
        return s_dir;
    }

    std::string memoryCardDirectory()
    {
        return pathUtf8(utf8Path(userDataDirectory()) / "mc0");
    }

    std::filesystem::path documentsFolder()
    {
#if defined(_WIN32)
        PWSTR documents = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)) && documents)
        {
            std::filesystem::path dir(documents);
            CoTaskMemFree(documents);
            return dir;
        }
#endif
        return {};
    }

    std::vector<std::filesystem::path> removableDriveRoots()
    {
        std::vector<std::filesystem::path> roots;
#if defined(_WIN32)
        const UINT oldMode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i)
        {
            if ((mask & (1u << i)) == 0u)
                continue;
            wchar_t root[] = L"X:\\";
            root[0] = static_cast<wchar_t>(L'A' + i);
            if (GetDriveTypeW(root) == DRIVE_REMOVABLE &&
                GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, nullptr, 0))
                roots.emplace_back(root);
        }
        SetErrorMode(oldMode);
#endif
        return roots;
    }

    std::string chooseSaveFile(void *owner)
    {
#if defined(_WIN32)
        wchar_t file[MAX_PATH * 4] = {};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = static_cast<HWND>(owner);
        ofn.lpstrFilter =
            L"PS2 memory cards and saves\0*.ps2;*.mcd;*.mc2;*.bin;*.vmc;*.psu;*.max;*.cbs;*.sps;*.xps;*.psv\0"
            L"Memory cards (PCSX2 .ps2, MemCard PRO .mc2, SD2PSX .mcd, OPL .vmc / .bin)\0*.ps2;*.mcd;*.mc2;*.bin;*.vmc\0"
            L"Save files (.psu .max .cbs .sps .xps .psv)\0*.psu;*.max;*.cbs;*.sps;*.xps;*.psv\0"
            L"All files (*.*)\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = static_cast<DWORD>(std::size(file));
        ofn.lpstrTitle = L"Choose a PS2 memory card or save file";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&ofn))
            return {};
        return pathUtf8(std::filesystem::path(file));
#else
        (void)owner;
        return {};
#endif
    }

    std::string chooseFolder(void *owner, const char *title)
    {
#if defined(_WIN32)
        // The folder picker is a COM dialog that wants a single-threaded apartment; the main thread
        // may already be multithreaded (the audio device), so it runs on a thread of its own while
        // this one waits.
        std::string result;
        const std::filesystem::path titlePath = utf8Path(title ? title : "");
        std::thread picker([&]()
                           {
                               if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
                                   return;
                               IFileOpenDialog *dialog = nullptr;
                               if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                                              IID_PPV_ARGS(&dialog))))
                               {
                                   DWORD options = 0;
                                   dialog->GetOptions(&options);
                                   dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
                                   dialog->SetTitle(titlePath.c_str());
                                   if (SUCCEEDED(dialog->Show(static_cast<HWND>(owner))))
                                   {
                                       IShellItem *item = nullptr;
                                       if (SUCCEEDED(dialog->GetResult(&item)))
                                       {
                                           PWSTR path = nullptr;
                                           if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                                           {
                                               result = pathUtf8(std::filesystem::path(path));
                                               CoTaskMemFree(path);
                                           }
                                           item->Release();
                                       }
                                   }
                                   dialog->Release();
                               }
                               CoUninitialize(); });
        picker.join();
        return result;
#else
        (void)owner;
        (void)title;
        return {};
#endif
    }

    void openInExplorer(const std::string &path)
    {
#if defined(_WIN32)
        std::error_code ec;
        std::filesystem::create_directories(utf8Path(path), ec);
        ShellExecuteW(nullptr, L"open", utf8Path(path).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
        (void)path;
#endif
    }

    bool relaunch(const std::string &argument)
    {
#if defined(_WIN32)
        wchar_t module[MAX_PATH * 4] = {};
        const DWORD length = GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
        if (length == 0u || length >= std::size(module))
            return false;
        std::wstring commandLine = L"\"" + std::wstring(module) + L"\"";
        if (!argument.empty())
            commandLine += L" " + utf8Path(argument).wstring();
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(module, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
            return false;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
#else
        (void)argument;
        return false;
#endif
    }
}
