#include "Common.h"
#include "FileIO.h"
#include "runtime/ps2_disc.h"

namespace ps2_syscalls
{
    // Session 22: `cdrom0:` files on the game disc (ps2disc::current(), the release layout). They
    // share the descriptor numbers with host files. A no-wait read (PS2_FIO_O_NOWAIT, how the game's
    // AsyncFile opens everything) from a DRIVE that has not got the data yet is accepted at once and
    // lands when the game polls sceIoctl(fd, 1) - as on the console, whose drive was slow too.
    struct DiscFile
    {
        uint32_t lsn = 0;
        uint32_t size = 0;
        uint64_t position = 0;
        bool noWait = false;
        bool pending = false;       // an accepted read still on its way
        uint64_t pendingOffset = 0; // on the disc
        uint32_t pendingBytes = 0;
        uint32_t pendingBuf = 0;    // guest address
    };
    static std::unordered_map<int, DiscFile> g_discFiles; // under g_fd_mutex

    static bool isDiscPath(const char *ps2Path)
    {
        if (ps2disc::current() == nullptr || ps2Path == nullptr)
            return false;
        const std::string lower = toLowerAscii(ps2Path);
        return lower.rfind("cdrom0:", 0) == 0 || lower.rfind("cdrom:", 0) == 0;
    }

    static void landDiscRead(uint8_t *rdram, DiscFile &file)
    {
        if (!file.pending)
            return;
        file.pending = false;
        if (uint8_t *dst = getMemPtr(rdram, file.pendingBuf))
            ps2disc::current()->readBytes(file.pendingOffset, file.pendingBytes, dst);
    }

    bool discFileBusy(uint8_t *rdram, int ps2Fd)
    {
        std::lock_guard<std::mutex> lock(g_fd_mutex);
        auto it = g_discFiles.find(ps2Fd);
        if (it == g_discFiles.end() || !it->second.pending)
            return false;
        DiscFile &file = it->second;
        if (!ps2disc::current()->ready(file.pendingOffset, file.pendingBytes))
            return true;
        landDiscRead(rdram, file);
        return false;
    }

    static int allocatePs2Fd(FILE *file)
    {
        if (!file)
            return -1;

        std::lock_guard<std::mutex> lock(g_fd_mutex);
        int fd = g_nextFd++;
        g_fileDescriptors[fd] = file;
        return fd;
    }

    static int openDiscFile(const char *ps2Path, int flags)
    {
        if ((flags & 3) != static_cast<int>(PS2_FIO_O_RDONLY) || (flags & static_cast<int>(PS2_FIO_O_CREAT)) != 0)
            return -1; // the disc is read-only
        ps2disc::Entry entry;
        if (!ps2disc::current()->find(ps2Path, entry) || entry.directory)
            return -1;
        std::lock_guard<std::mutex> lock(g_fd_mutex);
        const int fd = g_nextFd++;
        DiscFile file;
        file.lsn = entry.lsn;
        file.size = entry.size;
        file.noWait = (flags & static_cast<int>(PS2_FIO_O_NOWAIT)) != 0;
        g_discFiles[fd] = file;
        return fd;
    }

    static FILE *getHostFile(int ps2Fd)
    {
        std::lock_guard<std::mutex> lock(g_fd_mutex);
        auto it = g_fileDescriptors.find(ps2Fd);
        if (it != g_fileDescriptors.end())
        {
            return it->second;
        }
        return nullptr;
    }

    static void releasePs2Fd(int ps2Fd)
    {
        std::lock_guard<std::mutex> lock(g_fd_mutex);
        g_fileDescriptors.erase(ps2Fd);
    }

    struct VagAccumEntry
    {
        std::vector<uint8_t> data;
        uint32_t firstBufAddr = 0;
    };
    static std::unordered_map<int, VagAccumEntry> g_vagAccum;
    static std::mutex g_vagAccumMutex;
    static constexpr size_t kVagAccumMaxBytes = 16 * 1024 * 1024;

    static const char *translateFioMode(int ps2Flags)
    {
        bool read = (ps2Flags & PS2_FIO_O_RDONLY) || (ps2Flags & PS2_FIO_O_RDWR);
        bool write = (ps2Flags & PS2_FIO_O_WRONLY) || (ps2Flags & PS2_FIO_O_RDWR);
        bool append = (ps2Flags & PS2_FIO_O_APPEND);
        bool create = (ps2Flags & PS2_FIO_O_CREAT);
        bool truncate = (ps2Flags & PS2_FIO_O_TRUNC);

        if (read && write)
        {
            if (create && truncate)
                return "w+b";
            if (create)
                return "a+b";
            return "r+b";
        }
        else if (write)
        {
            if (append)
                return "ab";
            if (create && truncate)
                return "wb";
            if (create)
                return "wx";
            return "r+b";
        }
        else if (read)
        {
            return "rb";
        }
        return "rb";
    }

    void fioOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t pathAddr = getRegU32(ctx, 4); // $a0
        int flags = (int)getRegU32(ctx, 5);    // $a1 (PS2 FIO flags)

        const char *ps2Path = reinterpret_cast<const char *>(getConstMemPtr(rdram, pathAddr));
        if (!ps2Path)
        {
            std::cerr << "fioOpen error: Invalid path address" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        if (isDiscPath(ps2Path))
        {
            const int fd = openDiscFile(ps2Path, flags);
            RUNTIME_LOG("fioOpen: disc '" << ps2Path << "' flags=0x" << std::hex << flags << std::dec << " -> " << fd);
            setReturnS32(ctx, fd);
            return;
        }

        std::string hostPath = translatePs2Path(ps2Path);
        if (hostPath.empty())
        {
            std::cerr << "fioOpen error: Failed to translate path '" << ps2Path << "'" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        const char *mode = translateFioMode(flags);
        RUNTIME_LOG("fioOpen: '" << hostPath << "' flags=0x" << std::hex << flags << std::dec << " mode='" << mode << "'");

        FILE *fp = ::fopen(hostPath.c_str(), mode);
        if (!fp)
        {
            std::cerr << "fioOpen error: fopen failed for '" << hostPath << "' (guest '" << ps2Path
                      << "' ra=0x" << std::hex << getRegU32(ctx, 31) << std::dec << "): " << strerror(errno) << std::endl;
            setReturnS32(ctx, -1); // e.g., -ENOENT, -EACCES
            return;
        }

        int ps2Fd = allocatePs2Fd(fp);
        if (ps2Fd < 0)
        {
            std::cerr << "fioOpen error: Failed to allocate PS2 file descriptor" << std::endl;
            ::fclose(fp);
            setReturnS32(ctx, -1); // e.g., -EMFILE
            return;
        }

        // returns the PS2 file descriptor
        setReturnS32(ctx, ps2Fd);
    }

    void fioClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        int ps2Fd = (int)getRegU32(ctx, 4);

        {
            std::lock_guard<std::mutex> lock(g_fd_mutex);
            auto it = g_discFiles.find(ps2Fd);
            if (it != g_discFiles.end())
            {
                landDiscRead(rdram, it->second); // a close waits for a read in flight
                g_discFiles.erase(it);
                setReturnS32(ctx, 0);
                return;
            }
        }

        FILE *fp = getHostFile(ps2Fd);
        if (!fp)
        {
            std::cerr << "fioClose warning: Invalid PS2 file descriptor " << ps2Fd << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        int ret = ::fclose(fp);
        releasePs2Fd(ps2Fd);

        {
            std::lock_guard<std::mutex> lock(g_vagAccumMutex);
            auto it = g_vagAccum.find(ps2Fd);
            if (it != g_vagAccum.end())
            {
                VagAccumEntry &e = it->second;
                if (e.data.size() >= 48)
                {
                    const uint32_t magic = (static_cast<uint32_t>(e.data[0]) << 24) |
                                           (static_cast<uint32_t>(e.data[1]) << 16) |
                                           (static_cast<uint32_t>(e.data[2]) << 8) |
                                           static_cast<uint32_t>(e.data[3]);
                    const uint32_t magicLE = (static_cast<uint32_t>(e.data[3]) << 24) |
                                             (static_cast<uint32_t>(e.data[2]) << 16) |
                                             (static_cast<uint32_t>(e.data[1]) << 8) |
                                             static_cast<uint32_t>(e.data[0]);
                    if (magic == 0x56414770u || magicLE == 0x56414770u)
                    {
                        if (runtime)
                            runtime->audioBackend().onVagTransferFromBuffer(
                                e.data.data(), static_cast<uint32_t>(e.data.size()),
                                e.firstBufAddr ? e.firstBufAddr : 0u);
                    }
                }
                g_vagAccum.erase(it);
            }
        }

        setReturnS32(ctx, ret == 0 ? 0 : -1);
    }

    void fioRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        int ps2Fd = (int)getRegU32(ctx, 4);   // $a0
        uint32_t bufAddr = getRegU32(ctx, 5); // $a1
        size_t size = getRegU32(ctx, 6);      // $a2

        uint8_t *hostBuf = getMemPtr(rdram, bufAddr);

        if (!hostBuf)
        {
            std::cerr << "fioRead error: Invalid buffer address for fd " << ps2Fd << std::endl;
            setReturnS32(ctx, -1); // -EFAULT
            return;
        }

        {
            std::unique_lock<std::mutex> lock(g_fd_mutex);
            auto it = g_discFiles.find(ps2Fd);
            if (it != g_discFiles.end())
            {
                DiscFile &file = it->second;
                landDiscRead(rdram, file); // one read at a time per file
                const uint64_t left = file.position < file.size ? file.size - file.position : 0u;
                const uint32_t bytes = static_cast<uint32_t>(std::min<uint64_t>(left, size));
                const uint64_t offset = static_cast<uint64_t>(file.lsn) * ps2disc::kSectorSize + file.position;
                file.position += bytes;
                ps2disc::Disc *disc = ps2disc::current();
                if (bytes != 0u)
                {
                    if (file.noWait && disc->slow() && !disc->ready(offset, bytes))
                    {
                        disc->request(offset, bytes);
                        file.pending = true;
                        file.pendingOffset = offset;
                        file.pendingBytes = bytes;
                        file.pendingBuf = bufAddr;
                    }
                    else
                    {
                        lock.unlock(); // a blocking drive read must not hold every descriptor
                        disc->readBytes(offset, bytes, hostBuf);
                    }
                }
                setReturnS32(ctx, static_cast<int32_t>(bytes));
                return;
            }
        }

        FILE *fp = getHostFile(ps2Fd);
        if (!fp)
        {
            std::cerr << "fioRead error: Invalid file descriptor " << ps2Fd << std::endl;
            setReturnS32(ctx, -1); // -EBADF
            return;
        }
        if (size == 0)
        {
            setReturnS32(ctx, 0); // Read 0 bytes
            return;
        }

        size_t bytesRead = 0;
        {
            std::lock_guard<std::mutex> lock(g_sys_fd_mutex);
            bytesRead = fread(hostBuf, 1, size, fp);
        }
        if (bytesRead > 0)
        {
            ps2TraceGuestRangeWrite(rdram, bufAddr, static_cast<uint32_t>(bytesRead), "fioRead", ctx);
        }

        if (bytesRead < size && ferror(fp))
        {
            std::cerr << "fioRead error: fread failed for fd " << ps2Fd << ": " << strerror(errno) << std::endl;
            clearerr(fp);
            setReturnS32(ctx, -1);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(g_vagAccumMutex);
            auto it = g_vagAccum.find(ps2Fd);
            if (it != g_vagAccum.end())
            {
                VagAccumEntry &e = it->second;
                if (e.data.size() + bytesRead <= kVagAccumMaxBytes)
                    e.data.insert(e.data.end(), hostBuf, hostBuf + bytesRead);
            }
            else if (bytesRead >= 4)
            {
                const uint32_t magic = (static_cast<uint32_t>(hostBuf[0]) << 24) |
                                       (static_cast<uint32_t>(hostBuf[1]) << 16) |
                                       (static_cast<uint32_t>(hostBuf[2]) << 8) |
                                       static_cast<uint32_t>(hostBuf[3]);
                const uint32_t magicLE = (static_cast<uint32_t>(hostBuf[3]) << 24) |
                                         (static_cast<uint32_t>(hostBuf[2]) << 16) |
                                         (static_cast<uint32_t>(hostBuf[1]) << 8) |
                                         static_cast<uint32_t>(hostBuf[0]);
                if (magic == 0x56414770u || magicLE == 0x56414770u)
                {
                    VagAccumEntry &e = g_vagAccum[ps2Fd];
                    e.firstBufAddr = bufAddr;
                    if (bytesRead <= kVagAccumMaxBytes)
                        e.data.assign(hostBuf, hostBuf + bytesRead);
                }
            }
        }

        setReturnS32(ctx, (int32_t)bytesRead);
    }

    void fioWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        int ps2Fd = (int)getRegU32(ctx, 4);   // $a0
        uint32_t bufAddr = getRegU32(ctx, 5); // $a1
        size_t size = getRegU32(ctx, 6);      // $a2

        const uint8_t *hostBuf = getConstMemPtr(rdram, bufAddr);
        if (!hostBuf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        FILE *fp = getHostFile(ps2Fd);
        if (!fp)
        {
            setReturnS32(ctx, -1); // -EFAULT
            return;
        }

        if (size == 0)
        {
            setReturnS32(ctx, 0); // Wrote 0 bytes
            return;
        }

        size_t bytesWritten = 0;
        {
            std::lock_guard<std::mutex> lock(g_sys_fd_mutex);
            bytesWritten = ::fwrite(hostBuf, 1, size, fp);
            if (bytesWritten < size && ferror(fp))
            {
                clearerr(fp);
                setReturnS32(ctx, -1); // -EIO, -ENOSPC etc.
                return;
            }
        }

        // returns number of bytes written
        setReturnS32(ctx, (int32_t)bytesWritten);
    }

    void fioLseek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        int ps2Fd = (int)getRegU32(ctx, 4);  // $a0
        int32_t offset = getRegU32(ctx, 5);  // $a1 (PS2 seems to use 32-bit offset here commonly)
        int whence = (int)getRegU32(ctx, 6); // $a2 (PS2 FIO_SEEK constants)

        {
            std::lock_guard<std::mutex> lock(g_fd_mutex);
            auto it = g_discFiles.find(ps2Fd);
            if (it != g_discFiles.end())
            {
                DiscFile &file = it->second;
                int64_t base = 0;
                if (whence == PS2_FIO_SEEK_CUR)
                    base = static_cast<int64_t>(file.position);
                else if (whence == PS2_FIO_SEEK_END)
                    base = static_cast<int64_t>(file.size);
                else if (whence != PS2_FIO_SEEK_SET)
                {
                    setReturnS32(ctx, -1);
                    return;
                }
                const int64_t target = base + offset;
                if (target < 0)
                {
                    setReturnS32(ctx, -1);
                    return;
                }
                file.position = static_cast<uint64_t>(target);
                setReturnS32(ctx, static_cast<int32_t>(target));
                return;
            }
        }

        FILE *fp = getHostFile(ps2Fd);
        if (!fp)
        {
            std::cerr << "fioLseek error: Invalid file descriptor " << ps2Fd << std::endl;
            setReturnS32(ctx, -1); // -EBADF
            return;
        }

        int hostWhence;
        switch (whence)
        {
        case PS2_FIO_SEEK_SET:
            hostWhence = SEEK_SET;
            break;
        case PS2_FIO_SEEK_CUR:
            hostWhence = SEEK_CUR;
            break;
        case PS2_FIO_SEEK_END:
            hostWhence = SEEK_END;
            break;
        default:
            std::cerr << "fioLseek error: Invalid whence value " << whence << " for fd " << ps2Fd << std::endl;
            setReturnS32(ctx, -1); // -EINVAL
            return;
        }

        if (::fseek(fp, static_cast<long>(offset), hostWhence) != 0)
        {
            std::cerr << "fioLseek error: fseek failed for fd " << ps2Fd << ": " << strerror(errno) << std::endl;
            setReturnS32(ctx, -1); // Return error code
            return;
        }

        long newPos = ::ftell(fp);
        if (newPos < 0)
        {
            std::cerr << "fioLseek error: ftell failed after fseek for fd " << ps2Fd << ": " << strerror(errno) << std::endl;
            setReturnS32(ctx, -1);
        }
        else
        {
            if (newPos > 0xFFFFFFFFL)
            {
                std::cerr << "fioLseek warning: New position exceeds 32-bit for fd " << ps2Fd << std::endl;
                setReturnS32(ctx, -1);
            }
            else
            {
                setReturnS32(ctx, (int32_t)newPos);
            }
        }
    }

    void fioMkdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t pathAddr = getRegU32(ctx, 4); // $a0
        // int mode = (int)getRegU32(ctx, 5);  // $a1 - ignored on host

        const char *ps2Path = reinterpret_cast<const char *>(getConstMemPtr(rdram, pathAddr));
        if (!ps2Path)
        {
            std::cerr << "fioMkdir error: Invalid path address" << std::endl;
            setReturnS32(ctx, -1); // -EFAULT
            return;
        }
        std::string hostPath = translatePs2Path(ps2Path);
        if (hostPath.empty())
        {
            std::cerr << "fioMkdir error: Failed to translate path '" << ps2Path << "'" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }
        std::error_code ec;
        bool success = std::filesystem::create_directory(hostPath, ec);

        if (!success && ec)
        {
            std::cerr << "fioMkdir error: create_directory failed for '" << hostPath
                      << "': " << ec.message() << std::endl;
            setReturnS32(ctx, -1);
        }
        else
        {
            RUNTIME_LOG("fioMkdir: Created directory '" << hostPath << "'");
            setReturnS32(ctx, 0); // Success
        }
    }

    void fioChdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t pathAddr = getRegU32(ctx, 4); // $a0
        const char *ps2Path = reinterpret_cast<const char *>(getConstMemPtr(rdram, pathAddr));
        if (!ps2Path)
        {
            std::cerr << "fioChdir error: Invalid path address" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        std::string hostPath = translatePs2Path(ps2Path);
        if (hostPath.empty())
        {
            std::cerr << "fioChdir error: Failed to translate path '" << ps2Path << "'" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        std::error_code ec;
        std::filesystem::current_path(hostPath, ec);

        if (ec)
        {
            std::cerr << "fioChdir error: current_path failed for '" << hostPath
                      << "': " << ec.message() << std::endl;
            setReturnS32(ctx, -1);
        }
        else
        {
            RUNTIME_LOG("fioChdir: Changed directory to '" << hostPath << "'");
            setReturnS32(ctx, 0); // Success
        }
    }

    void fioRmdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t pathAddr = getRegU32(ctx, 4); // $a0
        const char *ps2Path = reinterpret_cast<const char *>(getConstMemPtr(rdram, pathAddr));
        if (!ps2Path)
        {
            std::cerr << "fioRmdir error: Invalid path address" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }
        std::string hostPath = translatePs2Path(ps2Path);
        if (hostPath.empty())
        {
            std::cerr << "fioRmdir error: Failed to translate path '" << ps2Path << "'" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        std::error_code ec;
        bool success = std::filesystem::remove(hostPath, ec);

        if (!success || ec)
        {
            std::cerr << "fioRmdir error: remove failed for '" << hostPath
                      << "': " << ec.message() << std::endl;
            setReturnS32(ctx, -1);
        }
        else
        {
            RUNTIME_LOG("fioRmdir: Removed directory '" << hostPath << "'");
            setReturnS32(ctx, 0); // Success
        }
    }

    void fioGetstat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t pathAddr = getRegU32(ctx, 4);    // $a0
        uint32_t statBufAddr = getRegU32(ctx, 5); // $a1

        // sce_stat: mode, attr, size, ctime[8], atime[8], mtime[8], hisize, private[6].
        constexpr uint32_t kStatBytes = 64u;

        const char *ps2Path = reinterpret_cast<const char *>(getConstMemPtr(rdram, pathAddr));
        uint8_t *ps2StatBuf = getMemPtr(rdram, statBufAddr);

        if (!ps2Path)
        {
            std::cerr << "fioGetstat error: Invalid path addr" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }
        if (!ps2StatBuf || !getMemPtr(rdram, statBufAddr + kStatBytes - 1u))
        {
            std::cerr << "fioGetstat error: Invalid buffer addr" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        if (isDiscPath(ps2Path))
        {
            ps2disc::Entry entry;
            if (!ps2disc::current()->find(ps2Path, entry))
            {
                setReturnS32(ctx, -1);
                return;
            }
            const uint32_t mode = (entry.directory ? 0x20u : 0x10u) | 0x05u;
            std::memset(ps2StatBuf, 0, kStatBytes);
            std::memcpy(ps2StatBuf + 0, &mode, sizeof(mode));
            std::memcpy(ps2StatBuf + 8, &entry.size, sizeof(entry.size));
            setReturnS32(ctx, 0);
            return;
        }

        std::string hostPath = translatePs2Path(ps2Path);
        if (hostPath.empty())
        {
            std::cerr << "fioGetstat error: Bad path translate" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        std::error_code ec;
        const std::filesystem::file_status status = std::filesystem::status(hostPath, ec);
        if (ec || !std::filesystem::exists(status))
        {
            RUNTIME_LOG("fioGetstat: not found '" << hostPath << "'");
            setReturnS32(ctx, -1);
            return;
        }

        const bool isDirectory = std::filesystem::is_directory(status);
        uint64_t size = 0;
        if (!isDirectory)
        {
            size = static_cast<uint64_t>(std::filesystem::file_size(hostPath, ec));
            if (ec)
            {
                size = 0;
            }
        }

        // Type bits are 0x10 file / 0x20 directory in both SCE_STM_* and FIO_SO_*. Those two
        // conventions disagree on which low bit means "read", so set both readable bits.
        const uint32_t mode = (isDirectory ? 0x20u : 0x10u) | 0x05u;
        const uint32_t sizeLow = static_cast<uint32_t>(size);
        const uint32_t sizeHigh = static_cast<uint32_t>(size >> 32);

        std::memset(ps2StatBuf, 0, kStatBytes);
        std::memcpy(ps2StatBuf + 0, &mode, sizeof(mode));
        std::memcpy(ps2StatBuf + 8, &sizeLow, sizeof(sizeLow));
        std::memcpy(ps2StatBuf + 36, &sizeHigh, sizeof(sizeHigh));
        setReturnS32(ctx, 0);
    }

    void fioRemove(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t pathAddr = getRegU32(ctx, 4); // $a0
        const char *ps2Path = reinterpret_cast<const char *>(getConstMemPtr(rdram, pathAddr));
        if (!ps2Path)
        {
            std::cerr << "fioRemove error: Invalid path" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        std::string hostPath = translatePs2Path(ps2Path);
        if (hostPath.empty())
        {
            std::cerr << "fioRemove error: Path translate fail" << std::endl;
            setReturnS32(ctx, -1);
            return;
        }

        std::error_code ec;
        bool success = std::filesystem::remove(hostPath, ec);

        if (!success || ec)
        {
            std::cerr << "fioRemove error: remove failed for '" << hostPath
                      << "': " << ec.message() << std::endl;
            setReturnS32(ctx, -1);
        }
        else
        {
            RUNTIME_LOG("fioRemove: Removed file '" << hostPath << "'");
            setReturnS32(ctx, 0); // Success
        }
    }
}
