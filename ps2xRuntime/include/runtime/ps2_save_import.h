#ifndef PS2_SAVE_IMPORT_H
#define PS2_SAVE_IMPORT_H

// Saves brought over from a real PS2 or from PCSX2 (session 22). The port keeps its memory card as
// a folder (mc0\<save folder>\<files>, the card's own layout), so importing = finding a game's save
// folders in whatever the player has and writing them there:
//   * memory card images - PCSX2 (.ps2), MemCard PRO (.mc2), SD2PSX (.mcd), Open PS2 Loader
//     (.vmc/.bin), raw dumps - with or without the ECC bytes, any size PCSX2 makes;
//   * PCSX2 folder memory cards, and save folders copied off a console;
//   * single-save exports: uLaunchELF / EMS (.psu), Action Replay MAX (.max), CodeBreaker (.cbs),
//     SharkPort / X-Port (.sps/.xps), PS3 (.psv).
// The formats are the ones mymc / mymcplus read (Ross Ridge; GPL-3.0); MAX's compression is
// Haruhiko Okumura's LZARI.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2save
{
    struct File
    {
        std::string name;
        std::vector<uint8_t> data;
    };

    struct Save
    {
        std::string folder; // the directory on the card, e.g. BASCUS-97258freqs
        std::vector<File> files;

        const File *find(const std::string &name) const;
        std::string title() const; // icon.sys's title in ASCII ("Amplitude Data"); else the folder
        uint64_t bytes() const;
    };

    // What one file or folder holds.
    struct Source
    {
        std::filesystem::path path;
        std::string kind;  // "PCSX2 memory card", "Action Replay MAX save"...
        std::vector<Save> saves;
        std::string error; // why nothing could be read (empty when it was)
    };

    // A memory card image, a save file or a folder (see above).
    Source read(const std::filesystem::path &path);

    // The formats one by one (unit-tested). Each appends to `out`; false + `error` when the data is
    // not that format or is damaged.
    bool readCardImage(const std::vector<uint8_t> &image, std::vector<Save> &out, std::string &error);
    bool readPsu(const std::vector<uint8_t> &bytes, std::vector<Save> &out, std::string &error);
    bool readMax(const std::vector<uint8_t> &bytes, std::vector<Save> &out, std::string &error);
    bool readCbs(const std::vector<uint8_t> &bytes, std::vector<Save> &out, std::string &error);
    bool readSharkPort(const std::vector<uint8_t> &bytes, std::vector<Save> &out, std::string &error);
    bool readPsv(const std::vector<uint8_t> &bytes, std::vector<Save> &out, std::string &error);

    // Okumura's LZARI, as the MAX Drive writes it (4 KB window, matches of 3-60, the window
    // starting as spaces). `outSize` bytes are produced; false when the stream is damaged.
    bool lzariDecode(const uint8_t *src, size_t size, size_t outSize, std::vector<uint8_t> &out);

    // icon.sys's two title lines (Shift-JIS, usually full-width) as one ASCII line.
    std::string iconSysTitle(const std::vector<uint8_t> &iconSys);

    // The saves whose folder starts with `prefix` - a game's: "BASCUS-97258" for Amplitude (USA).
    std::vector<Save> forGame(const std::vector<Save> &saves, const std::string &prefix);

    // Where saves for game `serial` ("SCUS-97258") may be on this PC, not yet read: PCSX2's memory
    // cards, and on removable drives the memory card adapters' folders (MemCard PRO / SD2PSX
    // MemoryCards\PS2\<serial>, OPL's VMC) and exports at the root.
    std::vector<std::filesystem::path> knownLocations(const std::string &serial);

    // A name that is safe as one path component on the host (no separators, no Windows reserved
    // names or characters, no trailing dot or space).
    bool isSafeName(const std::string &name);

    // Writes `save` to mcRoot\<folder>. A folder of that name already there is moved into
    // `backupDir` first (created on demand); `replaced` says whether that happened.
    bool install(const Save &save, const std::filesystem::path &mcRoot, const std::filesystem::path &backupDir,
                 bool &replaced, std::string &error);
}

#endif
