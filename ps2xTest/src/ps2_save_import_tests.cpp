#include "MiniTest.h"
#include "runtime/ps2_save_import.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

// Session 22: the save import. Card images and .psu / SharkPort / .psv files are built here; the MAX
// (LZARI) and CodeBreaker (RC4 + zlib) vectors were made by mymcplus from the same synthetic save
// (scratch make_vectors.py) and read back by it before being pasted in. No game data.
namespace
{
    void put16(std::vector<uint8_t> &b, size_t o, uint16_t v)
    {
        b[o] = static_cast<uint8_t>(v);
        b[o + 1] = static_cast<uint8_t>(v >> 8);
    }
    void put32(std::vector<uint8_t> &b, size_t o, uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            b[o + i] = static_cast<uint8_t>(v >> (8 * i));
    }
    void putName(std::vector<uint8_t> &b, size_t o, const std::string &name, size_t field)
    {
        std::memset(&b[o], 0, field);
        std::memcpy(&b[o], name.data(), std::min(name.size(), field));
    }
    std::vector<uint8_t> pattern(size_t n, uint32_t seed)
    {
        std::vector<uint8_t> v(n);
        for (size_t i = 0; i < n; ++i)
            v[i] = static_cast<uint8_t>((i * 131u + seed * 7u + (i >> 5)) & 0xFF);
        return v;
    }

    // icon.sys with Amplitude's title bytes: "Amplitude" / "Data", full-width Shift-JIS.
    std::vector<uint8_t> iconSys()
    {
        std::vector<uint8_t> b(964, 0);
        std::memcpy(b.data(), "PS2D", 4);
        put16(b, 6, 18);
        const uint8_t title[] = {0x82, 0x60, 0x82, 0x8d, 0x82, 0x90, 0x82, 0x8c, 0x82, 0x89, 0x82, 0x94, 0x82, 0x95,
                                 0x82, 0x84, 0x82, 0x85, 0x81, 0x40, 0x82, 0x63, 0x82, 0x81, 0x82, 0x94, 0x82, 0x81};
        std::memcpy(&b[0xC0], title, sizeof(title));
        return b;
    }

    // A small card: 512-byte pages (+16 ECC bytes when asked), 2 pages a cluster, 32 clusters; the
    // indirect FAT in cluster 8, the FAT in 9, allocatable clusters from 16. Root: ".", "..", our
    // save (two clusters of entries), another game's save, and a deleted save.
    std::vector<uint8_t> makeCard(bool ecc, const std::vector<uint8_t> &icon, const std::vector<uint8_t> &big)
    {
        constexpr uint32_t kClusters = 32, kAlloc = 16;
        std::vector<uint8_t> c(kClusters * 1024, 0xFF);
        std::memcpy(c.data(), "Sony PS2 Memory Card Format 1.2.0.0", 35);
        put16(c, 0x28, 512);
        put16(c, 0x2A, 2);
        put16(c, 0x2C, 16);
        put32(c, 0x30, kClusters);
        put32(c, 0x34, kAlloc);
        put32(c, 0x38, kClusters);
        put32(c, 0x3C, 0);
        put32(c, 0x50, 8);
        put32(c, 8 * 1024, 9); // indirect FAT -> FAT cluster 9
        for (uint32_t n = 0; n < 256; ++n)
            put32(c, 9 * 1024 + n * 4, 0x7FFFFFFFu); // free
        auto fat = [&](uint32_t n, uint32_t next) { put32(c, 9 * 1024 + n * 4, next == 0xFFFFFFFFu ? next : (0x80000000u | next)); };
        fat(0, 6);  fat(6, 11); fat(11, 0xFFFFFFFFu);          // root: 5 entries, 3 clusters
        fat(1, 7);  fat(7, 0xFFFFFFFFu);                       // our save's entries
        fat(2, 0xFFFFFFFFu);                                   // icon.sys
        fat(3, 5);  fat(5, 4);  fat(4, 0xFFFFFFFFu);           // big.frq, out of order
        fat(8, 12); fat(12, 0xFFFFFFFFu);                      // the other game's entries
        fat(9, 0xFFFFFFFFu);                                   // its file
        auto entry = [&](const std::vector<uint32_t> &chain, uint32_t index, uint16_t mode, uint32_t length,
                         uint32_t cluster, const std::string &name)
        {
            const size_t o = (kAlloc + chain[index / 2]) * 1024u + (index % 2) * 512u;
            std::memset(&c[o], 0, 512);
            put16(c, o, mode);
            put32(c, o + 4, length);
            put32(c, o + 0x10, cluster);
            putName(c, o + 0x40, name, 32);
        };
        const std::vector<uint32_t> root = {0, 6, 11};
        entry(root, 0, 0x8427, 5, 0, ".");
        entry(root, 1, 0x8427, 0, 0, "..");
        entry(root, 2, 0x8427, 4, 1, "BASCUS-97258freqs");
        entry(root, 3, 0x8427, 3, 8, "BESLES-00000other");
        entry(root, 4, 0x0427, 3, 10, "BASCUS-97258gone"); // deleted: no "exists" bit
        const std::vector<uint32_t> save = {1, 7};
        entry(save, 0, 0x8427, 4, 0, ".");
        entry(save, 1, 0x8427, 0, 0, "..");
        entry(save, 2, 0x8497, static_cast<uint32_t>(icon.size()), 2, "icon.sys");
        entry(save, 3, 0x8497, static_cast<uint32_t>(big.size()), 3, "big.frq");
        const std::vector<uint32_t> other = {8, 12};
        entry(other, 0, 0x8427, 3, 0, ".");
        entry(other, 1, 0x8427, 0, 0, "..");
        entry(other, 2, 0x8497, 10, 9, "x");
        std::memcpy(&c[(kAlloc + 2) * 1024], icon.data(), icon.size());
        const uint32_t bigChain[] = {3, 5, 4};
        for (size_t i = 0; i < big.size(); ++i)
            c[(kAlloc + bigChain[i / 1024]) * 1024 + i % 1024] = big[i];

        const size_t raw = ecc ? 528 : 512;
        std::vector<uint8_t> image(kClusters * 2 * raw, 0);
        for (size_t p = 0; p < kClusters * 2; ++p)
            std::memcpy(&image[p * raw], &c[p * 512], 512);
        return image;
    }

    ps2save::Save sampleSave()
    {
        ps2save::Save s;
        s.folder = "BASCUS-97258freqs";
        s.files.push_back({"icon.sys", iconSys()});
        s.files.push_back({"player 1.frq", pattern(2048, 3)});
        s.files.push_back({"empty", {}});
        return s;
    }

    std::vector<uint8_t> makePsu(const ps2save::Save &s)
    {
        std::vector<uint8_t> b;
        auto dirent = [&](uint16_t mode, uint32_t length, const std::string &name)
        {
            const size_t o = b.size();
            b.resize(o + 512, 0);
            put16(b, o, mode);
            put32(b, o + 4, length);
            putName(b, o + 0x40, name, 32);
        };
        dirent(0x8427, static_cast<uint32_t>(s.files.size() + 2), s.folder);
        dirent(0x8427, 0, ".");
        dirent(0x8427, 0, "..");
        for (const ps2save::File &f : s.files)
        {
            dirent(0x8497, static_cast<uint32_t>(f.data.size()), f.name);
            b.insert(b.end(), f.data.begin(), f.data.end());
            b.resize(b.size() + (((f.data.size() + 1023) & ~static_cast<size_t>(1023)) - f.data.size()), 0); // data padded to 1 KB
        }
        return b;
    }

    std::vector<uint8_t> makeSharkPort(const ps2save::Save &s)
    {
        std::vector<uint8_t> b = {0x0d, 0, 0, 0};
        const std::string magic = "SharkPortSave";
        b.insert(b.end(), magic.begin(), magic.end());
        auto u32v = [&](uint32_t v) { const size_t o = b.size(); b.resize(o + 4); put32(b, o, v); };
        auto text = [&](const std::string &t) { u32v(static_cast<uint32_t>(t.size())); b.insert(b.end(), t.begin(), t.end()); };
        u32v(0x20000);
        text(s.folder);
        text("2026-09-26");
        text("Project Amp test");
        u32v(0);
        auto header = [&](const std::string &name, uint32_t length, uint16_t mode)
        {
            const size_t o = b.size();
            b.resize(o + 98, 0);
            put16(b, o, 98);
            putName(b, o + 2, name, 64);
            put32(b, o + 66, length);
            put16(b, o + 78, static_cast<uint16_t>((mode >> 8) | (mode << 8))); // stored byte-swapped
        };
        header(s.folder, static_cast<uint32_t>(s.files.size() + 2), 0x8427);
        for (const ps2save::File &f : s.files)
        {
            header(f.name, static_cast<uint32_t>(f.data.size()), 0x8497);
            b.insert(b.end(), f.data.begin(), f.data.end());
        }
        u32v(0); // checksum, not checked
        return b;
    }

    std::vector<uint8_t> makePsv(const ps2save::Save &s)
    {
        const size_t count = s.files.size();
        std::vector<uint8_t> b(0x40 + 40 + 56 + count * 60, 0);
        std::memcpy(b.data(), "\0VSP", 4);
        put32(b, 0x3C, 2);
        put32(b, 0x40 + 36, static_cast<uint32_t>(count));
        const size_t rootInfo = 0x40 + 40;
        put32(b, rootInfo + 20, 0x8427);
        putName(b, rootInfo + 24, s.folder, 32);
        for (size_t i = 0; i < count; ++i)
        {
            const size_t info = rootInfo + 56 + i * 60;
            put32(b, info + 16, static_cast<uint32_t>(s.files[i].data.size()));
            put32(b, info + 20, 0x8497);
            putName(b, info + 24, s.files[i].name, 32);
            put32(b, info + 56, static_cast<uint32_t>(b.size()));
            b.insert(b.end(), s.files[i].data.begin(), s.files[i].data.end());
        }
        return b;
    }

    // Same folder and files (in any order: a folder on disk is read back sorted by name).
    bool sameSave(const ps2save::Save &a, const ps2save::Save &b)
    {
        if (a.folder != b.folder || a.files.size() != b.files.size())
            return false;
        for (const ps2save::File &f : a.files)
        {
            const ps2save::File *g = b.find(f.name);
            if (g == nullptr || g->name != f.name || g->data != f.data)
                return false;
        }
        return true;
    }

    // The synthetic save inside the MAX and CBS vectors.
    ps2save::Save vectorSave()
    {
        ps2save::Save s;
        s.folder = "BASCUS-97258test";
        std::vector<uint8_t> a;
        for (int i = 0; i < 40; ++i)
            a.insert(a.end(), {'F', 'r', 'e', 'Q', ' '});
        for (int i = 0; i < 256; i += 3)
            a.push_back(static_cast<uint8_t>(i));
        for (int i = 0; i < 9; ++i)
        {
            const std::string t = "Project Freq";
            a.insert(a.end(), t.begin(), t.end());
        }
        std::vector<uint8_t> bx(200);
        for (int i = 0; i < 200; ++i)
            bx[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
        s.files.push_back({"a.frq", a});
        s.files.push_back({"b.x", bx});
        s.files.push_back({"empty", {}});
        return s;
    }

    const std::vector<uint8_t> kMaxVector = {
        0x50, 0x73, 0x32, 0x50, 0x6f, 0x77, 0x65, 0x72, 0x53, 0x61, 0x76, 0x65, 0x72, 0x53, 0x13, 0xc1,
        0x42, 0x41, 0x53, 0x43, 0x55, 0x53, 0x2d, 0x39, 0x37, 0x32, 0x35, 0x38, 0x74, 0x65, 0x73, 0x74,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x74, 0x65, 0x73, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x8c, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0xd8, 0x02, 0x00, 0x00, 0x8f, 0x7b, 0xe0, 0xac,
        0x7c, 0xe0, 0x30, 0xe6, 0x03, 0xed, 0x7f, 0xf9, 0x0b, 0x4f, 0xb5, 0xc6, 0x2b, 0xa1, 0x54, 0xf3,
        0xbf, 0x44, 0x28, 0x67, 0x5c, 0x0c, 0x18, 0xee, 0xa4, 0x6f, 0x73, 0x2f, 0xa1, 0x7c, 0x07, 0x30,
        0x07, 0xc9, 0x35, 0x40, 0xd0, 0x9f, 0xeb, 0xdb, 0x99, 0xef, 0xb1, 0x88, 0x9e, 0x58, 0x71, 0x9a,
        0x4c, 0x57, 0x09, 0x70, 0x8d, 0x12, 0x4c, 0x8f, 0xbf, 0x5b, 0xea, 0x4d, 0x25, 0x8c, 0x00, 0x39,
        0x99, 0x0a, 0xf5, 0xd5, 0xe9, 0xe8, 0xfd, 0x62, 0x80, 0x29, 0x08, 0x1f, 0xea, 0xe6, 0x94, 0x42,
        0x32, 0xd4, 0xb8, 0x70, 0x39, 0x49, 0x47, 0x56, 0x36, 0x35, 0x16, 0x69, 0x15, 0x43, 0x89, 0x59,
        0xa7, 0xab, 0x74, 0x18, 0xef, 0x37, 0x38, 0x14, 0x1d, 0xfb, 0x3b, 0xe2, 0x3e, 0x1c, 0x60, 0x89,
        0x1a, 0x16, 0xe1, 0xaa, 0x7e, 0xaa, 0xd5, 0x74, 0x95, 0x53, 0x67, 0x66, 0x22, 0x23, 0xb6, 0x89,
        0xd0, 0x5f, 0xa4, 0x8c, 0xa0, 0x60, 0xe0, 0x9c, 0xe4, 0x52, 0xbc, 0xef, 0x65, 0x57, 0xb7, 0x5c,
        0x68, 0xe5, 0x2d, 0x90, 0xea, 0x1f, 0xca, 0xb8, 0xf3, 0xa9, 0x04, 0x3c, 0xdf, 0xef, 0xe6, 0x8c,
        0xc8, 0xea, 0x0c, 0x45, 0xd9, 0x98, 0xf6, 0xc5, 0x30, 0xfc, 0xdc, 0xd2, 0xe2, 0xba, 0xdf, 0xbd,
        0x3e, 0xc0, 0x61, 0xb4, 0x61, 0xc9, 0x14, 0x9a, 0x3b, 0x34, 0x86, 0x9f, 0x19, 0x0d, 0x55, 0x8a,
        0xb7, 0x18, 0x03, 0x80, 0x1f, 0x8f, 0x26, 0xce, 0xa9, 0x91, 0x61, 0x45, 0x9b, 0x50, 0xe0, 0xc2,
        0x35, 0x6b, 0xaf, 0x0f, 0xb4, 0xf7, 0xdd, 0x50, 0xa1, 0x81, 0xfe, 0xc1, 0x84, 0xc0, 0xf1, 0xf3,
        0x15, 0x8a, 0xba, 0x4b, 0xed, 0xc1, 0xe6, 0x84, 0xf9, 0x5e, 0x39, 0x98, 0x9e, 0x45, 0x29, 0x85,
        0xe9, 0xfb, 0x76, 0xdd, 0x61, 0x9d, 0x8a, 0x79, 0x1a, 0x47, 0x53, 0x3e, 0x73, 0x56, 0x7d, 0xaa,
        0x2b, 0x8a, 0xd2, 0x62, 0xbb, 0x08, 0x58, 0xe1, 0x0f, 0x11, 0x50, 0x89, 0x72, 0xdb, 0x20, 0x3e,
        0x51, 0xfe, 0xeb, 0xd0, 0x92, 0x9f, 0xe4, 0x26, 0xbb, 0x8d, 0xf1, 0xeb, 0x18, 0xda, 0xc4, 0x1c,
        0x4f, 0xe3, 0x84, 0x55, 0xca, 0xb4, 0xa6, 0xe2, 0x49, 0xc1, 0x54, 0xd9, 0x40, 0xda, 0xe1, 0xa4,
        0x24, 0xb1, 0xb9, 0xbe, 0xf8, 0x42, 0x82, 0xb1, 0xfe, 0x4b, 0x60, 0xae, 0xda, 0x8e, 0xf5, 0x0a,
        0xd1, 0xd8, 0x37, 0x31, 0xad, 0xcf, 0x13, 0x52, 0x53, 0x02, 0xce, 0x4a, 0x9a, 0x65, 0xcb, 0xf2,
        0xa4, 0x5f, 0xf1, 0x1e, 0xca, 0x10, 0x40, 0xe4, 0x44, 0x1c, 0x08, 0xec, 0x70, 0x98, 0xa1, 0xc0,
        0x83, 0x11, 0x1d, 0xee, 0x3c, 0xbc, 0x29, 0xe4, 0xfc, 0xb3, 0xab, 0x3d, 0x84, 0xf1, 0xd3, 0x67,
        0x47, 0x7e, 0xe4, 0x33, 0xe6, 0x32, 0xaa, 0x8b, 0x5e, 0xcd, 0x1c, 0xcb, 0x9e, 0x28, 0xaa, 0x4c,
        0xa9, 0xef, 0xb6, 0xc0,
    };
    const std::vector<uint8_t> kCbsVector = {
        0x43, 0x46, 0x55, 0x00, 0x1f, 0x00, 0x00, 0x00, 0x7c, 0x00, 0x00, 0x00, 0x12, 0x03, 0x00, 0x00,
        0x78, 0x01, 0x00, 0x00, 0x42, 0x41, 0x53, 0x43, 0x55, 0x53, 0x2d, 0x39, 0x37, 0x32, 0x35, 0x38,
        0x74, 0x65, 0x73, 0x74, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x84, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x54, 0x65, 0x73, 0x74,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb7, 0xda, 0x7b, 0x01,
        0x1b, 0xf4, 0xf0, 0x5c, 0xcb, 0x15, 0xee, 0xc7, 0x7d, 0xa4, 0x1d, 0x03, 0xbb, 0x63, 0x2a, 0x57,
        0xe8, 0x82, 0x73, 0x1b, 0x3f, 0x2e, 0x9c, 0x67, 0x56, 0xe4, 0x41, 0x0b, 0x1d, 0x7a, 0x13, 0x2f,
        0x11, 0x24, 0x9c, 0xcd, 0x80, 0xd5, 0xd6, 0xaf, 0x37, 0x4d, 0xf3, 0x31, 0x97, 0xb7, 0xdd, 0x41,
        0xb1, 0xce, 0xd5, 0x05, 0x0e, 0x52, 0x90, 0x1e, 0x2a, 0x78, 0x44, 0x89, 0x8c, 0x87, 0x0f, 0x9e,
        0xac, 0xbe, 0x07, 0xe3, 0x11, 0x4f, 0x17, 0x7e, 0x65, 0x3e, 0xde, 0x84, 0x69, 0xd5, 0x6d, 0x6d,
        0xb1, 0xa4, 0xf3, 0x5a, 0x87, 0xd1, 0xe2, 0x1d, 0x2b, 0xd9, 0x5b, 0x91, 0x45, 0xe6, 0xae, 0xc3,
        0x64, 0xe4, 0x46, 0x21, 0xce, 0xcc, 0x7e, 0x8c, 0x41, 0x0a, 0xc4, 0x25, 0x26, 0xf7, 0x6b, 0x38,
        0x34, 0xeb, 0x7c, 0x34, 0x31, 0x30, 0x44, 0x6f, 0xdb, 0x55, 0x06, 0x5d, 0xdb, 0xb3, 0x21, 0xd4,
        0xeb, 0x92, 0xff, 0x52, 0xec, 0x45, 0x5e, 0x4f, 0x13, 0x9d, 0x27, 0x81, 0xc9, 0x36, 0x7d, 0xa1,
        0x0f, 0x83, 0x8e, 0xf0, 0x9a, 0x7f, 0x7a, 0xee, 0x48, 0xb3, 0xef, 0xac, 0xc6, 0xe8, 0xac, 0xeb,
        0x52, 0x89, 0xc8, 0x48, 0xb7, 0x81, 0x57, 0x97, 0xcb, 0x2d, 0x54, 0xa9, 0xd2, 0x4f, 0x7c, 0x2f,
        0x6e, 0xd9, 0x7c, 0x16, 0x10, 0x3e, 0xb1, 0x86, 0x74, 0xe8, 0x25, 0x95, 0xb3, 0xe2, 0xf6, 0x6c,
        0xa2, 0x20, 0x3b, 0x6c, 0x58, 0xd1, 0x85, 0x6e, 0x21, 0xe8, 0x4f, 0xe1, 0x94, 0x17, 0x50, 0x12,
        0x0a, 0xa5, 0x2f, 0xa9, 0x2e, 0xb2, 0x93, 0x40, 0x58, 0xb7, 0x05, 0x3c, 0x53, 0x94, 0xfc, 0x0e,
        0x4e, 0x12, 0x0c, 0x24, 0xbf, 0x6d, 0xf9, 0x6a, 0xac, 0x69, 0x3e, 0x02, 0xca, 0x0e, 0x7c, 0xfe,
        0xbe, 0x86, 0x8f, 0x99, 0x5e, 0x88, 0x4e, 0x72, 0x04, 0xb2, 0x94, 0xc2, 0x67, 0x32, 0x68, 0x13,
        0x6c, 0x6c, 0xec, 0x0c, 0x25, 0x0f, 0x11, 0x1a, 0xca, 0xd9, 0xc9, 0xf0, 0x12, 0x5b, 0x06, 0xe2,
        0x9a, 0x10, 0x4f, 0x13, 0x52, 0x07, 0xfe, 0xf9, 0x7e, 0x59, 0x90, 0xe0, 0x33, 0xa2, 0x21, 0x27,
        0x48, 0x22, 0xc1, 0x22, 0xe8, 0xd0, 0x8f, 0x88, 0x76, 0x3b, 0x17, 0xd0, 0xdb, 0x47, 0x55, 0xad,
        0xaa, 0x09, 0x6a, 0xc5, 0xd5, 0xc4, 0xfa, 0x8c, 0xa9, 0x2e, 0x53, 0x36, 0x75, 0x37, 0x1f, 0xc8,
        0xe5, 0x1e, 0x25, 0xc4, 0xa9, 0xed, 0x58, 0xcf, 0xab, 0x00, 0xf6, 0x61, 0xa7, 0xab, 0x4c, 0x94,
        0x34, 0x03, 0x88, 0x37, 0xdf, 0x67, 0x4b, 0x52, 0xee, 0xd1, 0x54, 0x72, 0xa7, 0x35, 0x4c, 0xe6,
        0x67, 0xfa, 0x7d, 0x33, 0x76, 0x47, 0x86, 0x88, 0x15, 0x51, 0x1d, 0x90, 0xb5, 0xc6, 0xfd, 0xd4,
        0x0c, 0x82, 0x1f, 0x93,
    };

    std::filesystem::path scratchDir(const char *tag)
    {
        std::random_device rd;
        const std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                          ("ps2x_" + std::string(tag) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(dir);
        return dir;
    }

    uint32_t crc32(const std::vector<uint8_t> &data)
    {
        uint32_t crc = 0xFFFFFFFFu;
        for (uint8_t b : data)
        {
            crc ^= b;
            for (int k = 0; k < 8; ++k)
                crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
        return ~crc;
    }
}

void register_ps2_save_import_tests()
{
    MiniTest::Case("SaveImport", [](TestCase &tc)
                   {
        tc.Run("a memory card image, with and without ECC: our save found, the deleted one not, FAT chains followed", [](TestCase &t)
        {
            const std::vector<uint8_t> icon = iconSys();
            const std::vector<uint8_t> big = pattern(2500, 9);
            for (bool ecc : {false, true})
            {
                std::vector<ps2save::Save> saves;
                std::string error;
                t.IsTrue(ps2save::readCardImage(makeCard(ecc, icon, big), saves, error), "card read: " + error);
                t.Equals(saves.size(), static_cast<size_t>(2), "two live saves (the deleted one is skipped)");
                const std::vector<ps2save::Save> ours = ps2save::forGame(saves, "BASCUS-97258");
                t.Equals(ours.size(), static_cast<size_t>(1), "one is Amplitude's");
                if (ours.size() != 1u)
                    continue;
                t.Equals(ours[0].folder, std::string("BASCUS-97258freqs"), "folder");
                t.Equals(ours[0].files.size(), static_cast<size_t>(2), "two files");
                const ps2save::File *iconFile = ours[0].find("icon.sys");
                const ps2save::File *bigFile = ours[0].find("big.frq");
                t.IsTrue(iconFile && iconFile->data == icon, "icon.sys intact");
                t.IsTrue(bigFile && bigFile->data == big, "a file over three clusters, chained out of order, intact");
                t.Equals(ours[0].title(), std::string("Amplitude Data"), "the title from icon.sys");
            }
        });

        tc.Run("a damaged card is refused, not read past its end", [](TestCase &t)
        {
            std::vector<uint8_t> card = makeCard(false, iconSys(), pattern(2500, 9));
            std::vector<ps2save::Save> saves;
            std::string error;
            std::vector<uint8_t> cut(card.begin(), card.begin() + 9000); // the save's clusters are gone
            t.IsTrue(ps2save::readCardImage(cut, saves, error) || !error.empty(), "handled");
            t.IsTrue(ps2save::forGame(saves, "BASCUS-97258").empty(), "nothing half-read");
            card[0x28] = 0x07; // page size 0x207
            saves.clear();
            t.IsFalse(ps2save::readCardImage(card, saves, error), "bad format block refused");
        });

        tc.Run(".psu, SharkPort and .psv round-trip", [](TestCase &t)
        {
            const ps2save::Save s = sampleSave();
            std::string error;
            std::vector<ps2save::Save> a, b, c;
            t.IsTrue(ps2save::readPsu(makePsu(s), a, error) && a.size() == 1u && sameSave(a[0], s), "psu: " + error);
            t.IsTrue(ps2save::readSharkPort(makeSharkPort(s), b, error) && b.size() == 1u && sameSave(b[0], s), "sps: " + error);
            t.IsTrue(ps2save::readPsv(makePsv(s), c, error) && c.size() == 1u && sameSave(c[0], s), "psv: " + error);
            std::vector<uint8_t> psu = makePsu(s);
            psu.resize(psu.size() - 3000); // cut inside a file
            std::vector<ps2save::Save> d;
            t.IsFalse(ps2save::readPsu(psu, d, error), "a cut .psu is refused");
        });

        tc.Run("Action Replay MAX (LZARI) and CodeBreaker (RC4 + zlib) files made by mymcplus", [](TestCase &t)
        {
            const ps2save::Save want = vectorSave();
            std::string error;
            std::vector<ps2save::Save> m, c;
            t.IsTrue(ps2save::readMax(kMaxVector, m, error) && m.size() == 1u && sameSave(m[0], want), "max: " + error);
            t.IsTrue(ps2save::readCbs(kCbsVector, c, error) && c.size() == 1u && sameSave(c[0], want), "cbs: " + error);
            t.Equals(crc32(want.files[0].data), 0x6e2858d0u, "the synthetic file is the one the vectors were made from");
            std::vector<uint8_t> broken = kMaxVector;
            broken.resize(200);
            std::vector<ps2save::Save> x;
            t.IsFalse(ps2save::readMax(broken, x, error), "a cut MAX file is refused");
        });

        tc.Run("names Windows cannot store are refused", [](TestCase &t)
        {
            t.IsTrue(ps2save::isSafeName("BASCUS-97258freqs"), "save folder");
            t.IsTrue(ps2save::isSafeName("fat`b0y.frq"), "a profile with a backtick");
            t.IsTrue(ps2save::isSafeName("Quick Burna Vol.1.x"), "spaces and dots");
            t.IsFalse(ps2save::isSafeName(".."), "..");
            t.IsFalse(ps2save::isSafeName("a/b"), "separator");
            t.IsFalse(ps2save::isSafeName("..\\evil"), "backslash");
            t.IsFalse(ps2save::isSafeName("con.frq"), "reserved device name");
            t.IsFalse(ps2save::isSafeName("what?.frq"), "wildcard");
            t.IsFalse(ps2save::isSafeName("trailing."), "trailing dot");
        });

        tc.Run("install writes the save and keeps what it replaces", [](TestCase &t)
        {
            const std::filesystem::path root = scratchDir("save_install");
            const std::filesystem::path mc = root / "mc0";
            const std::filesystem::path backup = root / "save_backups" / "now";
            ps2save::Save s = sampleSave();
            bool replaced = true;
            std::string error;
            t.IsTrue(ps2save::install(s, mc, backup, replaced, error), "first install: " + error);
            t.IsFalse(replaced, "nothing replaced the first time");
            t.Equals(std::filesystem::file_size(mc / s.folder / "player 1.frq"), static_cast<uintmax_t>(2048), "file written");
            s.files[1].data = pattern(2048, 4);
            t.IsTrue(ps2save::install(s, mc, backup, replaced, error), "second install: " + error);
            t.IsTrue(replaced, "the first one was replaced");
            std::ifstream old(backup / s.folder / "player 1.frq", std::ios::binary);
            std::vector<uint8_t> kept((std::istreambuf_iterator<char>(old)), std::istreambuf_iterator<char>());
            t.IsTrue(kept == pattern(2048, 3), "the replaced save is in the backup, unchanged");
            t.IsFalse(std::filesystem::exists(mc / (".import-" + s.folder)), "no staging folder left");
            ps2save::Save bad = s;
            bad.files[0].name = "..\\..\\escape";
            t.IsFalse(ps2save::install(bad, mc, backup, replaced, error), "a path in a file name is refused");
            old.close();
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        });

        tc.Run("read(): a folder of saves and save files, and a PCSX2 folder card", [](TestCase &t)
        {
            const std::filesystem::path root = scratchDir("save_read");
            const ps2save::Save s = sampleSave();
            bool replaced = false;
            std::string error;
            ps2save::install(s, root / "stick", root / "b", replaced, error);
            std::ofstream(root / "stick" / "other.psu", std::ios::binary)
                .write(reinterpret_cast<const char *>(kMaxVector.data()), 0); // an empty file is skipped
            {
                const std::vector<uint8_t> max = kMaxVector;
                std::ofstream f(root / "stick" / "test.max", std::ios::binary);
                f.write(reinterpret_cast<const char *>(max.data()), static_cast<std::streamsize>(max.size()));
            }
            const ps2save::Source folder = ps2save::read(root / "stick");
            t.Equals(folder.saves.size(), static_cast<size_t>(2), "the save folder and the .max: " + folder.error);
            // A PCSX2 folder card: _pcsx2_superblock at the top, _pcsx2_index files are not the save's.
            std::filesystem::create_directories(root / "Mcd001.ps2");
            std::ofstream(root / "Mcd001.ps2" / "_pcsx2_superblock") << "x";
            ps2save::install(s, root / "Mcd001.ps2", root / "b", replaced, error);
            std::ofstream(root / "Mcd001.ps2" / s.folder / "_pcsx2_index") << "y";
            const ps2save::Source card = ps2save::read(root / "Mcd001.ps2");
            t.IsTrue(card.saves.size() == 1u && sameSave(card.saves[0], s), "PCSX2 folder card: " + card.error);
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        });

        // PS2X_SAVE_DUMP=<out file> PS2X_SAVE_DUMP_INPUTS=<path>|<path>...: lists what read() finds in
        // real files, one "<file>\t<folder>\t<name>\t<size>\t<crc32>" line per file, to compare with
        // mymcplus (scratch ref_dump.py). Skipped otherwise.
        tc.Run("sample dump (only with PS2X_SAVE_DUMP)", [](TestCase &t)
        {
            const char *out = std::getenv("PS2X_SAVE_DUMP");
            const char *inputs = std::getenv("PS2X_SAVE_DUMP_INPUTS");
            if (!out || !inputs)
                return;
            std::ofstream dump(out);
            std::stringstream list(inputs);
            std::string path;
            while (std::getline(list, path, '|'))
            {
                const ps2save::Source src = ps2save::read(std::filesystem::u8path(path));
                if (!src.error.empty())
                    dump << std::filesystem::u8path(path).filename().string() << "\tERROR " << src.error << "\n";
                for (const ps2save::Save &s : src.saves)
                {
                    for (const ps2save::File &f : s.files)
                    {
                        char crc[16];
                        std::snprintf(crc, sizeof(crc), "%08x", crc32(f.data));
                        dump << std::filesystem::u8path(path).filename().string() << "\t" << s.folder << "\t" << f.name
                             << "\t" << f.data.size() << "\t" << crc << "\n";
                    }
                }
            }
            t.IsTrue(true, "");
        });
    });
}
