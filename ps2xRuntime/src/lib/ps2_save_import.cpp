#include "runtime/ps2_save_import.h"
#include "runtime/ps2_disc.h"

#include "raylib.h" // DecompressData (raw DEFLATE) for CodeBreaker saves

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

namespace ps2save
{
    namespace
    {
        uint16_t u16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
        uint32_t u32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }

        // A NUL-terminated name from a fixed field.
        std::string fixedName(const uint8_t *p, size_t size)
        {
            size_t n = 0;
            while (n < size && p[n] != 0)
                ++n;
            return std::string(reinterpret_cast<const char *>(p), n);
        }

        bool startsWith(const std::vector<uint8_t> &bytes, const char *magic, size_t size)
        {
            return bytes.size() >= size && std::memcmp(bytes.data(), magic, size) == 0;
        }

        std::string lower(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
            return s;
        }

        std::string utf8(const std::filesystem::path &path)
        {
            const std::u8string s = path.u8string();
            return std::string(reinterpret_cast<const char *>(s.data()), s.size());
        }

        std::filesystem::path fromUtf8(const std::string &s)
        {
            return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(s.data()), s.size()));
        }

        // The memory card's directory entry modes (mymc's DF_*).
        constexpr uint16_t kModeFile = 0x0010;
        constexpr uint16_t kModeDir = 0x0020;
        constexpr uint16_t kModeExists = 0x8000;
        bool modeIsFile(uint16_t m) { return (m & (kModeFile | kModeDir | kModeExists)) == (kModeFile | kModeExists); }
        bool modeIsDir(uint16_t m) { return (m & (kModeFile | kModeDir | kModeExists)) == (kModeDir | kModeExists); }

        constexpr size_t kDirent = 512; // one directory entry, on cards and in .psu files

        struct Dirent
        {
            uint16_t mode = 0;
            uint32_t length = 0; // bytes (file) or entries (directory)
            uint32_t cluster = 0;
            std::string name;
        };

        Dirent parseDirent(const uint8_t *p)
        {
            Dirent d;
            d.mode = u16(p);
            d.length = u32(p + 4);
            d.cluster = u32(p + 0x10);
            d.name = fixedName(p + 0x40, 32);
            return d;
        }

        bool fail(std::string &error, const std::string &why)
        {
            error = why;
            return false;
        }

        // ---- memory card images -------------------------------------------------------------

        // Sony's "PS2 Memory Card Format 1.2" (the superblock, an indirect FAT, 512-byte directory
        // entries) - read the way tools/ps2mc_extract.py does, bounds-checked throughout.
        class Card
        {
        public:
            explicit Card(const std::vector<uint8_t> &image) : m_image(image) {}

            bool open(std::string &error)
            {
                const uint8_t *sb = m_image.data();
                m_pageLen = u16(sb + 0x28);
                m_pagesPerCluster = u16(sb + 0x2A);
                m_clustersPerCard = u32(sb + 0x30);
                m_allocOffset = u32(sb + 0x34);
                m_rootDir = u32(sb + 0x3C);
                for (int i = 0; i < 32; ++i)
                    m_ifc[i] = u32(sb + 0x50 + i * 4);
                if (m_pageLen < 512u || m_pageLen > 4096u || (m_pageLen % 512u) != 0u || m_pagesPerCluster == 0u ||
                    m_pagesPerCluster > 16u || m_clustersPerCard == 0u || m_clustersPerCard > (1u << 22))
                    return fail(error, "The memory card's format block is damaged.");
                m_clusterLen = static_cast<uint32_t>(m_pageLen) * m_pagesPerCluster;
                m_perCluster = m_clusterLen / 4u;

                // 512 data bytes a page, plus 16 spare (ECC) bytes when the image has them. Some
                // tools write images a little short of the full card, so the size need not match.
                const uint64_t pages = static_cast<uint64_t>(m_clustersPerCard) * m_pagesPerCluster;
                const uint64_t withEcc = m_pageLen + 16u;
                const uint64_t size = m_image.size();
                if (size == pages * withEcc)
                    m_rawPage = static_cast<uint32_t>(withEcc);
                else if (size == pages * m_pageLen)
                    m_rawPage = m_pageLen;
                else if (size % withEcc == 0u && size % m_pageLen != 0u)
                    m_rawPage = static_cast<uint32_t>(withEcc);
                else if (size % m_pageLen == 0u)
                    m_rawPage = m_pageLen;
                else
                    return fail(error, "The memory card image has an unexpected size.");
                return true;
            }

            bool root(std::vector<Dirent> &out, std::string &error)
            {
                std::vector<uint8_t> first;
                if (!readChain(m_rootDir, kDirent, first))
                    return fail(error, "The memory card's root directory cannot be read.");
                const Dirent dot = parseDirent(first.data());
                if (!modeIsDir(dot.mode))
                    return true; // never formatted (PCSX2 makes such cards): no saves
                return listDir(m_rootDir, dot.length, out, error);
            }

            bool listDir(uint32_t cluster, uint32_t count, std::vector<Dirent> &out, std::string &error)
            {
                if (count == 0u || count > m_clustersPerCard * (m_clusterLen / kDirent))
                    return fail(error, "A directory on the memory card is damaged.");
                std::vector<uint8_t> raw;
                if (!readChain(cluster, static_cast<uint64_t>(count) * kDirent, raw))
                    return fail(error, "A directory on the memory card cannot be read.");
                for (uint32_t i = 0; i < count; ++i)
                    out.push_back(parseDirent(raw.data() + i * kDirent));
                return true;
            }

            bool readChain(uint32_t first, uint64_t length, std::vector<uint8_t> &out)
            {
                out.clear();
                if (length > m_image.size())
                    return false;
                std::vector<uint8_t> cluster;
                uint32_t n = first;
                for (uint32_t steps = 0; out.size() < length; ++steps)
                {
                    if (steps > m_clustersPerCard || !readCluster(m_allocOffset + n, cluster))
                        return false;
                    out.insert(out.end(), cluster.begin(), cluster.end());
                    if (out.size() >= length)
                        break;
                    uint32_t entry = 0;
                    if (!fatEntry(n, entry) || entry == 0xFFFFFFFFu || (entry & 0x80000000u) == 0u)
                        return false; // the chain ends before the data does
                    n = entry & 0x7FFFFFFFu;
                }
                out.resize(static_cast<size_t>(length));
                return true;
            }

        private:
            bool readPage(uint64_t page, uint8_t *dst) const
            {
                const uint64_t offset = page * m_rawPage;
                if (offset + m_pageLen > m_image.size())
                    return false;
                std::memcpy(dst, m_image.data() + offset, m_pageLen);
                return true;
            }

            bool readCluster(uint64_t cluster, std::vector<uint8_t> &dst) const
            {
                dst.resize(m_clusterLen);
                for (uint32_t i = 0; i < m_pagesPerCluster; ++i)
                {
                    if (!readPage(cluster * m_pagesPerCluster + i, dst.data() + static_cast<size_t>(i) * m_pageLen))
                        return false;
                }
                return true;
            }

            // The FAT is reached through the indirect FAT cluster list.
            bool fatEntry(uint32_t n, uint32_t &entry)
            {
                const uint32_t fatIndex = n / m_perCluster;
                const uint32_t ifcIndex = fatIndex / m_perCluster;
                if (ifcIndex >= 32u)
                    return false;
                std::vector<uint8_t> indirect;
                if (!readCluster(m_ifc[ifcIndex], indirect))
                    return false;
                const uint32_t fatCluster = u32(indirect.data() + (fatIndex % m_perCluster) * 4u);
                auto it = m_fatCache.find(fatCluster);
                if (it == m_fatCache.end())
                {
                    std::vector<uint8_t> fat;
                    if (!readCluster(fatCluster, fat))
                        return false;
                    it = m_fatCache.emplace(fatCluster, std::move(fat)).first;
                }
                entry = u32(it->second.data() + (n % m_perCluster) * 4u);
                return true;
            }

            const std::vector<uint8_t> &m_image;
            uint32_t m_pageLen = 0, m_pagesPerCluster = 0, m_clustersPerCard = 0, m_allocOffset = 0, m_rootDir = 0;
            uint32_t m_ifc[32] = {};
            uint32_t m_clusterLen = 0, m_perCluster = 0, m_rawPage = 0;
            std::unordered_map<uint32_t, std::vector<uint8_t>> m_fatCache;
        };

        // ---- LZARI ------------------------------------------------------------------------------

        // Okumura's LZARI.C (1989), decoding half: an adaptive arithmetic coder over 314 symbols
        // (256 bytes + 58 match lengths) and a fixed position model.
        class Lzari
        {
        public:
            static constexpr int kN = 4096;
            static constexpr int kF = 60;
            static constexpr int kThreshold = 2;
            static constexpr int kChars = 256 - kThreshold + kF;
            static constexpr uint64_t kQ1 = 1u << 15, kQ2 = 2 * kQ1, kQ3 = 3 * kQ1, kQ4 = 4 * kQ1;
            static constexpr uint32_t kMaxCum = kQ1 - 1;

            Lzari(const uint8_t *src, size_t size) : m_src(src), m_bits(static_cast<uint64_t>(size) * 8u)
            {
                m_symCum[kChars] = 0;
                for (int sym = kChars; sym >= 1; --sym)
                {
                    const int ch = sym - 1;
                    m_charToSym[ch] = sym;
                    m_symToChar[sym] = ch;
                    m_symFreq[sym] = 1;
                    m_symCum[sym - 1] = m_symCum[sym] + m_symFreq[sym];
                }
                m_symFreq[0] = 0; // sentinel, != m_symFreq[1]
                m_positionCum[kN] = 0;
                for (int i = kN; i >= 1; --i)
                    m_positionCum[i - 1] = m_positionCum[i] + 10000u / static_cast<uint32_t>(i + 200);
                for (int i = 0; i < 17; ++i)
                    m_value = 2 * m_value + bit();
            }

            bool overrun() const { return m_pos > m_bits + 256u; } // far past the data: it is damaged

            int decodeChar()
            {
                const uint64_t range = m_high - m_low;
                const int sym = searchSymbol(scaled(m_symCum[0], range));
                m_high = m_low + (range * m_symCum[sym - 1]) / m_symCum[0];
                m_low += (range * m_symCum[sym]) / m_symCum[0];
                renormalise();
                const int ch = m_symToChar[sym];
                update(sym);
                return ch;
            }

            int decodePosition()
            {
                const uint64_t range = m_high - m_low;
                const int position = searchPosition(scaled(m_positionCum[0], range));
                m_high = m_low + (range * m_positionCum[position]) / m_positionCum[0];
                m_low += (range * m_positionCum[position + 1]) / m_positionCum[0];
                renormalise();
                return position;
            }

        private:
            int bit()
            {
                const uint64_t p = m_pos++;
                if (p >= m_bits)
                    return 0;
                return (m_src[p >> 3] >> (7 - (p & 7))) & 1;
            }

            uint32_t scaled(uint32_t total, uint64_t range) const
            {
                if (m_value < m_low || range == 0u)
                    return 0u; // only on damaged input
                return static_cast<uint32_t>(((m_value - m_low + 1) * total - 1) / range);
            }

            void renormalise()
            {
                for (;;)
                {
                    if (m_low >= kQ2)
                    {
                        m_value -= kQ2;
                        m_low -= kQ2;
                        m_high -= kQ2;
                    }
                    else if (m_low >= kQ1 && m_high <= kQ3)
                    {
                        m_value -= kQ1;
                        m_low -= kQ1;
                        m_high -= kQ1;
                    }
                    else if (m_high > kQ2)
                        break;
                    m_low += m_low;
                    m_high += m_high;
                    m_value = 2 * m_value + bit();
                    if (overrun())
                        break;
                }
            }

            void update(int sym)
            {
                if (m_symCum[0] >= kMaxCum)
                {
                    uint32_t c = 0;
                    for (int i = kChars; i > 0; --i)
                    {
                        m_symCum[i] = c;
                        c += (m_symFreq[i] = (m_symFreq[i] + 1) >> 1);
                    }
                    m_symCum[0] = c;
                }
                int i = sym;
                while (m_symFreq[i] == m_symFreq[i - 1])
                    --i;
                if (i < sym)
                {
                    const int chI = m_symToChar[i];
                    const int chSym = m_symToChar[sym];
                    m_symToChar[i] = chSym;
                    m_symToChar[sym] = chI;
                    m_charToSym[chI] = sym;
                    m_charToSym[chSym] = i;
                }
                ++m_symFreq[i];
                while (--i >= 0)
                    ++m_symCum[i];
            }

            // i such that symCum[i - 1] > x >= symCum[i] (1 .. kChars).
            int searchSymbol(uint32_t x) const
            {
                int i = 1, j = kChars;
                while (i < j)
                {
                    const int k = (i + j) / 2;
                    if (m_symCum[k] > x)
                        i = k + 1;
                    else
                        j = k;
                }
                return i;
            }

            int searchPosition(uint32_t x) const
            {
                int i = 1, j = kN;
                while (i < j)
                {
                    const int k = (i + j) / 2;
                    if (m_positionCum[k] > x)
                        i = k + 1;
                    else
                        j = k;
                }
                return i - 1;
            }

            const uint8_t *m_src;
            uint64_t m_bits;
            uint64_t m_pos = 0;
            uint64_t m_low = 0, m_high = kQ4, m_value = 0;
            int m_charToSym[kChars] = {};
            int m_symToChar[kChars + 1] = {};
            uint32_t m_symFreq[kChars + 1] = {};
            uint32_t m_symCum[kChars + 1] = {};
            uint32_t m_positionCum[kN + 1] = {};
        };

        // ---- CodeBreaker's RC4 --------------------------------------------------------------

        // CodeBreaker encrypts its saves with RC4 from this fixed initial state (mymc's table).
        constexpr uint8_t kCbsRc4State[256] = {
            0x5f, 0x1f, 0x85, 0x6f, 0x31, 0xaa, 0x3b, 0x18, 0x21, 0xb9, 0xce, 0x1c, 0x07, 0x4c, 0x9c, 0xb4,
            0x81, 0xb8, 0xef, 0x98, 0x59, 0xae, 0xf9, 0x26, 0xe3, 0x80, 0xa3, 0x29, 0x2d, 0x73, 0x51, 0x62,
            0x7c, 0x64, 0x46, 0xf4, 0x34, 0x1a, 0xf6, 0xe1, 0xba, 0x3a, 0x0d, 0x82, 0x79, 0x0a, 0x5c, 0x16,
            0x71, 0x49, 0x8e, 0xac, 0x8c, 0x9f, 0x35, 0x19, 0x45, 0x94, 0x3f, 0x56, 0x0c, 0x91, 0x00, 0x0b,
            0xd7, 0xb0, 0xdd, 0x39, 0x66, 0xa1, 0x76, 0x52, 0x13, 0x57, 0xf3, 0xbb, 0x4e, 0xe5, 0xdc, 0xf0,
            0x65, 0x84, 0xb2, 0xd6, 0xdf, 0x15, 0x3c, 0x63, 0x1d, 0x89, 0x14, 0xbd, 0xd2, 0x36, 0xfe, 0xb1,
            0xca, 0x8b, 0xa4, 0xc6, 0x9e, 0x67, 0x47, 0x37, 0x42, 0x6d, 0x6a, 0x03, 0x92, 0x70, 0x05, 0x7d,
            0x96, 0x2f, 0x40, 0x90, 0xc4, 0xf1, 0x3e, 0x3d, 0x01, 0xf7, 0x68, 0x1e, 0xc3, 0xfc, 0x72, 0xb5,
            0x54, 0xcf, 0xe7, 0x41, 0xe4, 0x4d, 0x83, 0x55, 0x12, 0x22, 0x09, 0x78, 0xfa, 0xde, 0xa7, 0x06,
            0x08, 0x23, 0xbf, 0x0f, 0xcc, 0xc1, 0x97, 0x61, 0xc5, 0x4a, 0xe6, 0xa0, 0x11, 0xc2, 0xea, 0x74,
            0x02, 0x87, 0xd5, 0xd1, 0x9d, 0xb7, 0x7e, 0x38, 0x60, 0x53, 0x95, 0x8d, 0x25, 0x77, 0x10, 0x5e,
            0x9b, 0x7f, 0xd8, 0x6e, 0xda, 0xa2, 0x2e, 0x20, 0x4f, 0xcd, 0x8f, 0xcb, 0xbe, 0x5a, 0xe0, 0xed,
            0x2c, 0x9a, 0xd4, 0xe2, 0xaf, 0xd0, 0xa9, 0xe8, 0xad, 0x7a, 0xbc, 0xa8, 0xf2, 0xee, 0xeb, 0xf5,
            0xa6, 0x99, 0x28, 0x24, 0x6c, 0x2b, 0x75, 0x5d, 0xf8, 0xd3, 0x86, 0x17, 0xfb, 0xc0, 0x7b, 0xb3,
            0x58, 0xdb, 0xc7, 0x4b, 0xff, 0x04, 0x50, 0xe9, 0x88, 0x69, 0xc9, 0x2a, 0xab, 0xfd, 0x5b, 0x1b,
            0x8a, 0xd9, 0xec, 0x27, 0x44, 0x0e, 0x33, 0xc8, 0x6b, 0x93, 0x32, 0x48, 0xb6, 0x30, 0x43, 0xa5};

        void cbsDecrypt(std::vector<uint8_t> &data)
        {
            uint8_t s[256];
            std::memcpy(s, kCbsRc4State, sizeof(s));
            uint8_t i = 0, j = 0;
            for (uint8_t &byte : data)
            {
                i = static_cast<uint8_t>(i + 1);
                j = static_cast<uint8_t>(j + s[i]);
                std::swap(s[i], s[j]);
                byte ^= s[static_cast<uint8_t>(s[i] + s[j])];
            }
        }

        // A zlib stream (2-byte header, DEFLATE, Adler-32) through raylib's raw inflater.
        bool zlibInflate(const std::vector<uint8_t> &in, size_t outSize, std::vector<uint8_t> &out)
        {
            if (in.size() < 2u || (in[0] & 0x0F) != 8 || ((in[0] << 8) | in[1]) % 31 != 0 || (in[1] & 0x20) != 0)
                return false;
            std::vector<uint8_t> raw(in.begin() + 2, in.end());
            raw.resize(raw.size() + 16u, 0); // the inflater may look a few bytes ahead
            int size = 0;
            unsigned char *data = DecompressData(raw.data(), static_cast<int>(raw.size()), &size);
            if (data == nullptr)
                return false;
            if (size < 0 || static_cast<size_t>(size) < outSize)
            {
                MemFree(data);
                return false;
            }
            out.assign(data, data + outSize);
            MemFree(data);
            return true;
        }

        // ---- helpers for the readers ------------------------------------------------------------

        bool readWholeFile(const std::filesystem::path &path, std::vector<uint8_t> &out, uint64_t limit)
        {
            std::error_code ec;
            const uint64_t size = std::filesystem::file_size(path, ec);
            if (ec || size > limit)
                return false;
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return false;
            out.resize(static_cast<size_t>(size));
            in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(size));
            return static_cast<uint64_t>(in.gcount()) == size;
        }

        bool readHead(const std::filesystem::path &path, std::vector<uint8_t> &out, size_t bytes)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return false;
            out.resize(bytes);
            in.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(bytes));
            out.resize(static_cast<size_t>(in.gcount()));
            return true;
        }

        bool looksLikePsu(const std::vector<uint8_t> &b)
        {
            if (b.size() < kDirent * 3)
                return false;
            const Dirent dir = parseDirent(b.data());
            const Dirent dot = parseDirent(b.data() + kDirent);
            const Dirent dotdot = parseDirent(b.data() + kDirent * 2);
            return modeIsDir(dir.mode) && modeIsDir(dot.mode) && modeIsDir(dotdot.mode) && dir.length >= 2u &&
                   dot.name == "." && dotdot.name == "..";
        }

        std::string cardKind(const std::filesystem::path &path)
        {
            const std::string ext = lower(utf8(path.extension()));
            if (ext == ".ps2")
                return "PCSX2 memory card";
            if (ext == ".mc2")
                return "MemCard PRO memory card";
            if (ext == ".vmc")
                return "Open PS2 Loader memory card";
            return "Memory card image";
        }

        constexpr uint64_t kMaxCardBytes = 256ull << 20; // PCSX2 makes cards up to 64 MB (+ ECC)
        constexpr uint64_t kMaxSaveBytes = 64ull << 20;

        // A folder that holds one save's files (copied off a console, or inside a PCSX2 folder card).
        bool readSaveFolder(const std::filesystem::path &dir, Save &save)
        {
            save.folder = utf8(dir.filename());
            std::error_code ec;
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (!entry.is_regular_file(ec))
                    continue;
                const std::string name = utf8(entry.path().filename());
                if (name.rfind("_pcsx2_", 0) == 0) // PCSX2's own bookkeeping in folder cards
                    continue;
                File file;
                file.name = name;
                if (!readWholeFile(entry.path(), file.data, kMaxSaveBytes))
                    return false;
                save.files.push_back(std::move(file));
            }
            std::sort(save.files.begin(), save.files.end(),
                      [](const File &a, const File &b) { return a.name < b.name; });
            return !save.files.empty();
        }

        bool isSaveFileExtension(const std::string &ext)
        {
            static const char *kExts[] = {".ps2", ".mcd", ".mc2", ".bin", ".vmc", ".mcr", ".psu",
                                          ".max", ".cbs", ".sps", ".xps", ".psv"};
            for (const char *e : kExts)
            {
                if (ext == e)
                    return true;
            }
            return false;
        }
    }

    // ---- Save ---------------------------------------------------------------------------------------

    const File *Save::find(const std::string &name) const
    {
        for (const File &f : files)
        {
            if (lower(f.name) == lower(name))
                return &f;
        }
        return nullptr;
    }

    std::string Save::title() const
    {
        if (const File *icon = find("icon.sys"))
        {
            const std::string t = iconSysTitle(icon->data);
            if (!t.empty())
                return t;
        }
        return folder;
    }

    uint64_t Save::bytes() const
    {
        uint64_t total = 0;
        for (const File &f : files)
            total += f.data.size();
        return total;
    }

    // ---- the formats ----------------------------------------------------------------------------

    bool readCardImage(const std::vector<uint8_t> &image, std::vector<Save> &out, std::string &error)
    {
        static const char kMagic[] = "Sony PS2 Memory Card Format ";
        if (image.size() < 0x200u || !startsWith(image, kMagic, sizeof(kMagic) - 1))
            return fail(error, "Not a PS2 memory card image.");
        Card card(image);
        std::vector<Dirent> root;
        if (!card.open(error) || !card.root(root, error))
            return false;
        for (const Dirent &dir : root)
        {
            if (!modeIsDir(dir.mode) || dir.name == "." || dir.name == ".." || dir.name.empty())
                continue;
            std::vector<Dirent> entries;
            std::string dirError;
            if (!card.listDir(dir.cluster, dir.length, entries, dirError))
                continue; // one damaged save does not hide the others
            Save save;
            save.folder = dir.name;
            bool ok = true;
            for (const Dirent &e : entries)
            {
                if (!modeIsFile(e.mode))
                    continue; // ".", ".." (and sub-folders, which saves do not use)
                File file;
                file.name = e.name;
                if (!card.readChain(e.cluster, e.length, file.data))
                {
                    ok = false;
                    break;
                }
                save.files.push_back(std::move(file));
            }
            if (ok && !save.files.empty())
                out.push_back(std::move(save));
        }
        return true;
    }

    bool readPsu(const std::vector<uint8_t> &b, std::vector<Save> &out, std::string &error)
    {
        if (!looksLikePsu(b))
            return fail(error, "Not a .psu save.");
        const Dirent dir = parseDirent(b.data());
        Save save;
        save.folder = dir.name;
        size_t pos = kDirent * 3;
        for (uint32_t i = 0; i + 2u < dir.length; ++i)
        {
            if (pos + kDirent > b.size())
                return fail(error, "The .psu save is cut short.");
            const Dirent e = parseDirent(b.data() + pos);
            pos += kDirent;
            if (!modeIsFile(e.mode))
                return fail(error, "The .psu save holds a folder inside the save, which is not supported.");
            if (e.length > b.size() - pos)
                return fail(error, "The .psu save is cut short.");
            File file;
            file.name = e.name;
            file.data.assign(b.begin() + static_cast<std::ptrdiff_t>(pos),
                             b.begin() + static_cast<std::ptrdiff_t>(pos + e.length));
            save.files.push_back(std::move(file));
            pos += (static_cast<size_t>(e.length) + 1023u) & ~static_cast<size_t>(1023u); // 1 KB clusters
        }
        out.push_back(std::move(save));
        return true;
    }

    bool readMax(const std::vector<uint8_t> &b, std::vector<Save> &out, std::string &error)
    {
        if (b.size() < 0x5Cu || !startsWith(b, "Ps2PowerSave", 12))
            return fail(error, "Not an Action Replay MAX save.");
        const std::string dirName = fixedName(b.data() + 0x10, 32);
        const uint32_t compressed = u32(b.data() + 0x50);
        const uint32_t fileCount = u32(b.data() + 0x54);
        const uint32_t length = u32(b.data() + 0x58);
        if (length > kMaxSaveBytes || fileCount > 1000u)
            return fail(error, "The MAX save is damaged.");
        // Some writers store the uncompressed size where the compressed one belongs (mymc).
        size_t dataSize = b.size() - 0x5Cu;
        if (compressed != length)
        {
            if (compressed < 4u || compressed - 4u > dataSize)
                return fail(error, "The MAX save is cut short.");
            dataSize = compressed - 4u;
        }
        std::vector<uint8_t> s;
        if (!lzariDecode(b.data() + 0x5C, dataSize, length, s))
            return fail(error, "The MAX save's data is damaged.");
        Save save;
        save.folder = dirName;
        size_t off = 0;
        for (uint32_t i = 0; i < fileCount; ++i)
        {
            if (s.size() - off < 36u)
                return fail(error, "The MAX save's data is damaged.");
            const uint32_t size = u32(s.data() + off);
            File file;
            file.name = fixedName(s.data() + off + 4, 32);
            off += 36;
            if (size > s.size() - off)
                return fail(error, "The MAX save's data is damaged.");
            file.data.assign(s.begin() + static_cast<std::ptrdiff_t>(off),
                             s.begin() + static_cast<std::ptrdiff_t>(off + size));
            save.files.push_back(std::move(file));
            off += size;
            off = ((off + 8u + 15u) & ~static_cast<size_t>(15u)) - 8u; // next header 8 bytes before a 16-byte boundary
            if (off > s.size())
                off = s.size();
        }
        out.push_back(std::move(save));
        return true;
    }

    bool readCbs(const std::vector<uint8_t> &b, std::vector<Save> &out, std::string &error)
    {
        if (b.size() < 12u || !startsWith(b, "CFU\0", 4))
            return fail(error, "Not a CodeBreaker save.");
        const uint32_t headerLen = u32(b.data() + 8);
        if (headerLen < 92u + 32u || headerLen > b.size())
            return fail(error, "The CodeBreaker save is damaged.");
        const uint32_t dataLen = u32(b.data() + 12);  // uncompressed
        const uint32_t fileLen = u32(b.data() + 16);  // the body, or the whole file (both occur)
        const std::string dirName = fixedName(b.data() + 20, 32);
        if (dataLen > kMaxSaveBytes)
            return fail(error, "The CodeBreaker save is damaged.");
        const size_t available = b.size() - headerLen;
        const size_t bodyLen = std::min<size_t>(available, fileLen);
        if (bodyLen != fileLen && bodyLen != static_cast<size_t>(fileLen) - headerLen)
            return fail(error, "The CodeBreaker save is cut short.");
        std::vector<uint8_t> body(b.begin() + headerLen, b.begin() + static_cast<std::ptrdiff_t>(headerLen + bodyLen));
        cbsDecrypt(body);
        std::vector<uint8_t> data;
        if (!zlibInflate(body, dataLen, data))
            return fail(error, "The CodeBreaker save's data is damaged.");
        Save save;
        save.folder = dirName;
        size_t off = 0;
        while (off < data.size())
        {
            if (data.size() - off < 64u)
                return fail(error, "The CodeBreaker save's data is damaged.");
            const uint32_t size = u32(data.data() + off + 16);
            const uint16_t mode = u16(data.data() + off + 20);
            File file;
            file.name = fixedName(data.data() + off + 32, 32);
            off += 64;
            if (size > data.size() - off)
                return fail(error, "The CodeBreaker save's data is damaged.");
            if (!modeIsFile(mode))
                return fail(error, "The CodeBreaker save holds a folder inside the save, which is not supported.");
            file.data.assign(data.begin() + static_cast<std::ptrdiff_t>(off),
                             data.begin() + static_cast<std::ptrdiff_t>(off + size));
            save.files.push_back(std::move(file));
            off += size;
        }
        out.push_back(std::move(save));
        return true;
    }

    bool readSharkPort(const std::vector<uint8_t> &b, std::vector<Save> &out, std::string &error)
    {
        static const char kMagic[] = "\x0d\0\0\0SharkPortSave";
        if (!startsWith(b, kMagic, 17))
            return fail(error, "Not a SharkPort / X-Port save.");
        size_t pos = 17 + 4; // magic, save type
        for (int i = 0; i < 3; ++i) // folder name, date, comment: 32-bit length + text
        {
            if (b.size() - pos < 4u)
                return fail(error, "The SharkPort save is cut short.");
            const uint32_t len = u32(b.data() + pos);
            pos += 4;
            if (len > b.size() - pos)
                return fail(error, "The SharkPort save is cut short.");
            pos += len;
        }
        pos += 4; // total length
        // Each header: u16 length, name[64], u32 length, 8 unused, u16 mode (byte-swapped), 2 unused,
        // created[8], modified[8] = 98 bytes, then (length - 98) more.
        auto header = [&](Dirent &d) -> bool
        {
            if (b.size() < pos || b.size() - pos < 98u)
                return false;
            const uint16_t headerLen = u16(b.data() + pos);
            if (headerLen < 98u || headerLen > b.size() - pos)
                return false;
            d.name = fixedName(b.data() + pos + 2, 64);
            d.length = u32(b.data() + pos + 66);
            const uint16_t mode = u16(b.data() + pos + 78);
            d.mode = static_cast<uint16_t>((mode >> 8) | (mode << 8));
            pos += headerLen;
            return true;
        };
        Dirent dir;
        if (!header(dir) || !modeIsDir(dir.mode) || dir.length < 2u)
            return fail(error, "The SharkPort save is damaged.");
        Save save;
        save.folder = dir.name;
        for (uint32_t i = 0; i + 2u < dir.length; ++i)
        {
            Dirent e;
            if (!header(e))
                return fail(error, "The SharkPort save is cut short.");
            if (!modeIsFile(e.mode))
                return fail(error, "The SharkPort save holds a folder inside the save, which is not supported.");
            if (e.length > b.size() - pos)
                return fail(error, "The SharkPort save is cut short.");
            File file;
            file.name = e.name;
            file.data.assign(b.begin() + static_cast<std::ptrdiff_t>(pos),
                             b.begin() + static_cast<std::ptrdiff_t>(pos + e.length));
            pos += e.length;
            save.files.push_back(std::move(file));
        }
        out.push_back(std::move(save));
        return true;
    }

    bool readPsv(const std::vector<uint8_t> &b, std::vector<Save> &out, std::string &error)
    {
        if (b.size() < 0x40u || !startsWith(b, "\0VSP", 4))
            return fail(error, "Not a PS3 .psv save.");
        if (u32(b.data() + 4) != 0u)
            return fail(error, "This .psv version is not supported.");
        const uint32_t type = u32(b.data() + 0x3C);
        if (type != 2u)
            return fail(error, type == 1u ? "This .psv holds a PlayStation 1 save." : "The .psv save is damaged.");
        // 0x40: ten u32 (system file / icons / file count), then the save folder's entry and one
        // entry + data offset per file. Entries: created[8], modified[8], u32 size, u32 mode, name[32].
        constexpr size_t kInfo = 56;
        size_t pos = 0x40;
        if (b.size() < pos + 40u + kInfo)
            return fail(error, "The .psv save is cut short.");
        const uint32_t count = u32(b.data() + pos + 36);
        pos += 40;
        Save save;
        save.folder = fixedName(b.data() + pos + 24, 32);
        if (!modeIsDir(static_cast<uint16_t>(u32(b.data() + pos + 20))))
            return fail(error, "The .psv save is damaged.");
        pos += kInfo;
        if (count > 1000u || b.size() < pos + static_cast<size_t>(count) * (kInfo + 4u))
            return fail(error, "The .psv save is cut short.");
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint8_t *info = b.data() + pos + static_cast<size_t>(i) * (kInfo + 4u);
            const uint32_t size = u32(info + 16);
            const uint32_t offset = u32(info + kInfo);
            if (modeIsDir(static_cast<uint16_t>(u32(info + 20))))
                return fail(error, "The .psv save holds a folder inside the save, which is not supported.");
            if (offset > b.size() || size > b.size() - offset)
                return fail(error, "The .psv save is cut short.");
            File file;
            file.name = fixedName(info + 24, 32);
            file.data.assign(b.begin() + offset, b.begin() + offset + size);
            save.files.push_back(std::move(file));
        }
        out.push_back(std::move(save));
        return true;
    }

    bool lzariDecode(const uint8_t *src, size_t size, size_t outSize, std::vector<uint8_t> &out)
    {
        out.assign(outSize, 0);
        if (outSize == 0u)
            return true;
        Lzari z(src, size);
        std::vector<uint8_t> text(Lzari::kN, 0);
        std::fill(text.begin(), text.begin() + (Lzari::kN - Lzari::kF), static_cast<uint8_t>(' '));
        int r = Lzari::kN - Lzari::kF;
        size_t count = 0;
        while (count < outSize)
        {
            const int c = z.decodeChar();
            if (z.overrun())
                return false;
            if (c < 256)
            {
                out[count++] = static_cast<uint8_t>(c);
                text[r++] = static_cast<uint8_t>(c);
                r &= Lzari::kN - 1;
                continue;
            }
            const int start = (r - z.decodePosition() - 1) & (Lzari::kN - 1);
            const int length = c - 255 + Lzari::kThreshold;
            for (int k = 0; k < length && count < outSize; ++k)
            {
                const uint8_t ch = text[(start + k) & (Lzari::kN - 1)];
                out[count++] = ch;
                text[r++] = ch;
                r &= Lzari::kN - 1;
            }
        }
        return true;
    }

    std::string iconSysTitle(const std::vector<uint8_t> &iconSys)
    {
        if (iconSys.size() < 0xC0u + 68u || std::memcmp(iconSys.data(), "PS2D", 4) != 0)
            return {};
        const size_t lineBreak = u16(iconSys.data() + 6);
        // Shift-JIS to ASCII: full-width letters, digits and the usual punctuation; the rest as '?'.
        static const std::unordered_map<uint16_t, char> kPunct = {
            {0x8140, ' '}, {0x8141, ','}, {0x8142, '.'}, {0x8143, ','}, {0x8144, '.'}, {0x8145, '.'},
            {0x8146, ':'}, {0x8147, ';'}, {0x8148, '?'}, {0x8149, '!'}, {0x814F, '^'}, {0x8151, '_'},
            {0x815B, '-'}, {0x815C, '-'}, {0x815D, '-'}, {0x815E, '/'}, {0x815F, '\\'}, {0x8160, '~'},
            {0x8162, '|'}, {0x8165, '\''}, {0x8166, '\''}, {0x8167, '"'}, {0x8168, '"'}, {0x8169, '('},
            {0x816A, ')'}, {0x816D, '['}, {0x816E, ']'}, {0x816F, '{'}, {0x8170, '}'}, {0x817B, '+'},
            {0x817C, '-'}, {0x8181, '='}, {0x8183, '<'}, {0x8184, '>'}, {0x8190, '$'}, {0x8193, '%'},
            {0x8194, '#'}, {0x8195, '&'}, {0x8196, '*'}, {0x8197, '@'}};
        std::string lines[2];
        size_t i = 0;
        while (i < 68u)
        {
            const uint8_t c = iconSys[0xC0 + i];
            if (c == 0)
                break;
            std::string &line = lines[i >= lineBreak ? 1 : 0];
            if (c < 0x80)
            {
                line.push_back(c >= 0x20 ? static_cast<char>(c) : ' ');
                ++i;
                continue;
            }
            if (((c >= 0x81 && c <= 0x9F) || (c >= 0xE0 && c <= 0xFC)) && i + 1 < 68u)
            {
                const uint16_t code = static_cast<uint16_t>((c << 8) | iconSys[0xC0 + i + 1]);
                char ascii = '?';
                if (code >= 0x824F && code <= 0x8258)
                    ascii = static_cast<char>('0' + (code - 0x824F));
                else if (code >= 0x8260 && code <= 0x8279)
                    ascii = static_cast<char>('A' + (code - 0x8260));
                else if (code >= 0x8281 && code <= 0x829A)
                    ascii = static_cast<char>('a' + (code - 0x8281));
                else if (auto it = kPunct.find(code); it != kPunct.end())
                    ascii = it->second;
                line.push_back(ascii);
                i += 2;
                continue;
            }
            line.push_back('?'); // half-width katakana and the like
            ++i;
        }
        auto trim = [](std::string s)
        {
            while (!s.empty() && s.back() == ' ')
                s.pop_back();
            size_t start = 0;
            while (start < s.size() && s[start] == ' ')
                ++start;
            return s.substr(start);
        };
        const std::string a = trim(lines[0]);
        const std::string b = trim(lines[1]);
        if (a.empty() || b.empty())
            return a + b;
        return a + " " + b;
    }

    std::vector<Save> forGame(const std::vector<Save> &saves, const std::string &prefix)
    {
        std::vector<Save> out;
        for (const Save &s : saves)
        {
            if (s.folder.rfind(prefix, 0) == 0)
                out.push_back(s);
        }
        return out;
    }

    Source read(const std::filesystem::path &path)
    {
        Source source;
        source.path = path;
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec))
        {
            // A PCSX2 folder memory card; a single save folder; or a folder of saves and save files
            // (a USB stick after uLaunchELF copies). One level deep.
            const bool pcsx2 = std::filesystem::exists(path / "_pcsx2_superblock", ec);
            Save self;
            if (!pcsx2 && std::filesystem::exists(path / "icon.sys", ec) && readSaveFolder(path, self))
            {
                source.kind = "Save folder";
                source.saves.push_back(std::move(self));
                return source;
            }
            source.kind = pcsx2 ? "PCSX2 folder memory card" : "Folder";
            size_t looked = 0;
            for (const auto &entry : std::filesystem::directory_iterator(path, ec))
            {
                if (++looked > 400u)
                    break;
                if (entry.is_directory(ec))
                {
                    Save save;
                    if ((pcsx2 || std::filesystem::exists(entry.path() / "icon.sys", ec)) &&
                        readSaveFolder(entry.path(), save))
                        source.saves.push_back(std::move(save));
                }
                else if (!pcsx2 && entry.is_regular_file(ec) &&
                         isSaveFileExtension(lower(utf8(entry.path().extension()))))
                {
                    Source inner = read(entry.path());
                    for (Save &s : inner.saves)
                        source.saves.push_back(std::move(s));
                }
            }
            if (source.saves.empty())
                source.error = "No PS2 saves were found in this folder.";
            return source;
        }

        std::vector<uint8_t> head;
        if (!readHead(path, head, kDirent * 3))
        {
            source.error = "The file cannot be opened.";
            return source;
        }
        struct Format
        {
            const char *kind;
            bool (*reader)(const std::vector<uint8_t> &, std::vector<Save> &, std::string &);
            uint64_t limit;
        };
        Format format{nullptr, nullptr, 0};
        if (startsWith(head, "Sony PS2 Memory Card Format ", 28))
            format = {nullptr, readCardImage, kMaxCardBytes};
        else if (startsWith(head, "Ps2PowerSave", 12))
            format = {"Action Replay MAX save", readMax, kMaxSaveBytes};
        else if (startsWith(head, "CFU\0", 4))
            format = {"CodeBreaker save", readCbs, kMaxSaveBytes};
        else if (startsWith(head, "\x0d\0\0\0SharkPortSave", 17))
            format = {"SharkPort / X-Port save", readSharkPort, kMaxSaveBytes};
        else if (startsWith(head, "\0VSP", 4))
            format = {"PS3 save export", readPsv, kMaxSaveBytes};
        else if (looksLikePsu(head))
            format = {"uLaunchELF / EMS save", readPsu, kMaxSaveBytes};
        if (format.reader == nullptr)
        {
            source.error = startsWith(head, "MC", 2) ? "This is a PlayStation 1 memory card."
                                                      : "Not a PS2 memory card or a save file this can read.";
            return source;
        }
        source.kind = format.kind ? format.kind : cardKind(path);
        std::vector<uint8_t> bytes;
        if (!readWholeFile(path, bytes, format.limit))
        {
            source.error = "The file cannot be read.";
            return source;
        }
        std::string error;
        if (!format.reader(bytes, source.saves, error))
            source.error = error;
        else if (source.saves.empty())
            source.error = "The memory card is empty.";
        return source;
    }

    std::vector<std::filesystem::path> knownLocations(const std::string &serial)
    {
        std::vector<std::filesystem::path> found;
        std::unordered_set<std::string> seen;
        std::error_code ec;
        auto add = [&](const std::filesystem::path &p)
        {
            const std::string key = lower(utf8(p.lexically_normal()));
            if (seen.insert(key).second)
                found.push_back(p);
        };
        auto scan = [&](const std::filesystem::path &dir, std::initializer_list<const char *> exts, bool folderCards)
        {
            if (!std::filesystem::is_directory(dir, ec))
                return;
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
            {
                const std::string ext = lower(utf8(entry.path().extension()));
                if (entry.is_regular_file(ec))
                {
                    for (const char *e : exts)
                    {
                        if (ext == e)
                            add(entry.path());
                    }
                }
                else if (entry.is_directory(ec) &&
                         ((folderCards && std::filesystem::exists(entry.path() / "_pcsx2_superblock", ec)) ||
                          utf8(entry.path().filename()).find(serial) != std::string::npos))
                    add(entry.path());
            }
        };

        // PCSX2: <Documents>\PCSX2\memcards, or the MemoryCards folder its settings name.
        const std::filesystem::path documents = ps2disc::documentsFolder();
        if (!documents.empty())
        {
            const std::filesystem::path pcsx2 = documents / "PCSX2";
            std::vector<std::filesystem::path> cardDirs = {pcsx2 / "memcards"};
            std::ifstream ini(pcsx2 / "inis" / "PCSX2.ini");
            std::string line;
            bool folders = false;
            while (std::getline(ini, line))
            {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                if (!line.empty() && line.front() == '[')
                    folders = line == "[Folders]";
                else if (folders && line.rfind("MemoryCards", 0) == 0)
                {
                    const size_t eq = line.find('=');
                    if (eq == std::string::npos)
                        continue;
                    std::string value = line.substr(eq + 1);
                    while (!value.empty() && value.front() == ' ')
                        value.erase(value.begin());
                    const std::filesystem::path p = fromUtf8(value);
                    cardDirs.push_back(p.is_absolute() ? p : pcsx2 / p);
                }
            }
            for (const std::filesystem::path &dir : cardDirs)
                scan(dir, {".ps2", ".mcd"}, true);
        }

        // Memory card adapters' SD cards and USB sticks.
        for (const std::filesystem::path &root : ps2disc::removableDriveRoots())
        {
            scan(root / "MemoryCards" / "PS2" / serial, {".mc2", ".mcd", ".bin"}, false);
            scan(root / "VMC", {".bin", ".vmc"}, false);
            scan(root, {".psu", ".max", ".cbs", ".sps", ".xps", ".psv"}, false);
        }
        return found;
    }

    bool isSafeName(const std::string &name)
    {
        if (name.empty() || name.size() > 64u || name == "." || name == ".." || name.back() == '.' ||
            name.back() == ' ')
            return false;
        for (unsigned char c : name)
        {
            if (c < 0x20 || std::strchr("<>:\"/\\|?*", c) != nullptr)
                return false;
        }
        std::string stem = lower(name.substr(0, name.find('.')));
        static const char *kReserved[] = {"con", "prn", "aux", "nul", "com1", "com2", "com3", "com4", "com5",
                                          "com6", "com7", "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4",
                                          "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"};
        for (const char *r : kReserved)
        {
            if (stem == r)
                return false;
        }
        return true;
    }

    bool install(const Save &save, const std::filesystem::path &mcRoot, const std::filesystem::path &backupDir,
                 bool &replaced, std::string &error)
    {
        replaced = false;
        if (!isSafeName(save.folder))
            return fail(error, "The save's folder name cannot be used on this PC: " + save.folder);
        for (const File &f : save.files)
        {
            if (!isSafeName(f.name))
                return fail(error, save.folder + " has a file name that cannot be used on this PC: " + f.name);
        }
        std::error_code ec;
        std::filesystem::create_directories(mcRoot, ec);
        const std::filesystem::path dest = mcRoot / fromUtf8(save.folder);
        const std::filesystem::path staging = mcRoot / fromUtf8(".import-" + save.folder);
        std::filesystem::remove_all(staging, ec);
        std::filesystem::create_directories(staging, ec);
        if (ec)
            return fail(error, "Cannot write to " + utf8(mcRoot));
        for (const File &f : save.files)
        {
            std::ofstream outFile(staging / fromUtf8(f.name), std::ios::binary | std::ios::trunc);
            outFile.write(reinterpret_cast<const char *>(f.data.data()), static_cast<std::streamsize>(f.data.size()));
            if (!outFile)
            {
                std::filesystem::remove_all(staging, ec);
                return fail(error, "Cannot write " + f.name + " to " + utf8(mcRoot));
            }
        }
        // What is there already goes to the backup folder, never away.
        std::filesystem::path backedUp;
        if (std::filesystem::exists(dest, ec))
        {
            std::filesystem::create_directories(backupDir, ec);
            backedUp = backupDir / fromUtf8(save.folder);
            std::filesystem::rename(dest, backedUp, ec);
            if (ec)
            {
                std::filesystem::remove_all(staging, ec);
                return fail(error, "Cannot move the existing " + save.folder + " aside (is the folder open elsewhere?)");
            }
            replaced = true;
        }
        std::filesystem::rename(staging, dest, ec);
        if (ec)
        {
            if (replaced)
                std::filesystem::rename(backedUp, dest, ec);
            std::filesystem::remove_all(staging, ec);
            replaced = false;
            return fail(error, "Cannot write " + save.folder + " to " + utf8(mcRoot));
        }
        return true;
    }
}
