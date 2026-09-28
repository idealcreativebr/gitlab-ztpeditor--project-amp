#ifndef PS2_DISC_H
#define PS2_DISC_H

// The game disc (session 22): everything the game reads from its disc comes through here - the
// CD/DVD calls (sceCdRead, sceCdSearchFile, the stream API), `cdrom0:` file I/O and the boot ELF
// itself - from either a disc IMAGE the player owns (.iso, or any 2048-byte-sector image) or a
// real DVD DRIVE with the disc in it. Nothing extracted from the game ships with the port.
//
// An image is read directly (the OS caches it; reads are microseconds). A drive is slow the way a
// console's was - ~100 ms seeks - so a drive goes through a block cache filled by one worker
// thread with read-ahead, and the file layer can wait for it the way the PS2's did: the game's
// own no-wait reads poll for completion (sceIoctl) and keep running meanwhile.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace ps2disc
{
    constexpr uint32_t kSectorSize = 2048u;

    // What this build was recompiled from. The recompiled code is only valid for exactly this
    // executable: any other disc (another region or a reprint with a different build) is refused.
    struct ExpectedGame
    {
        const char *title = "Amplitude";
        const char *serial = "SCUS-97258";
        const char *bootElf = "SCUS_972.58";
        uint32_t elfCrc32 = 0xC1DE8570u;
        const char *saveFolderPrefix = "BASCUS-97258"; // the game's memory card folders (B = PS2, A = USA)
    };
    const ExpectedGame &expectedGame();

    struct Entry
    {
        uint32_t lsn = 0;
        uint32_t size = 0;
        bool directory = false;
    };

    // The result of checking a disc against expectedGame().
    struct Identity
    {
        bool readable = false;      // an ISO9660 volume could be read at all
        std::string volumeLabel;
        std::string bootElf;        // from SYSTEM.CNF's BOOT2 line
        uint32_t elfCrc32 = 0;
        bool matches = false;       // the exact game this build needs
        std::string message;        // for the player: what is wrong, or what was found
    };

    class Disc
    {
    public:
        enum class Kind { Image, Drive };

        // `path`: an image file. `letter`: a drive (Windows: 'D' = \\.\D:).
        static std::unique_ptr<Disc> openImage(const std::string &path, std::string &error);
        static std::unique_ptr<Disc> openDrive(char letter, std::string &error);
        ~Disc();

        Kind kind() const;
        const std::string &description() const; // the path, or "D:"
        uint64_t sectorCount() const;
        bool slow() const { return kind() == Kind::Drive; }

        // Blocking reads. Bytes past the end of the disc read as zero (and fail).
        bool read(uint64_t lsn, uint32_t sectors, uint8_t *dst);
        bool readBytes(uint64_t offset, size_t size, uint8_t *dst);

        // For the game's asynchronous reads (drives): ask for a range without waiting, and ask
        // whether all of it has arrived. On an image both are immediate.
        void request(uint64_t offset, size_t size);
        bool ready(uint64_t offset, size_t size);

        // ISO9660. Paths are case-insensitive, ';1' versions and leading '\' or '/' are ignored,
        // either separator works ("\GEN\MAIN.ARK;1", "gen/main.ark").
        bool find(const std::string &path, Entry &out);
        bool readFile(const std::string &path, std::vector<uint8_t> &out);

        Identity identify();

        // Reads that failed since the last call (a drive: the disc was ejected / unreadable).
        uint64_t takeReadErrors();
        // A drive keeps retrying a read it cannot do (the disc was taken out, or is dirty) instead
        // of handing the game garbage - as a console waits for its disc. True while it does.
        bool waitingForMedia() const;

    private:
        Disc();
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

    // The disc the running game reads (null in the developer layout: extracted files + PS2X_CD_IMAGE
    // are the old path). Set once at startup, before the game runs.
    Disc *current();
    void setCurrent(std::unique_ptr<Disc> disc);

    // Optical drives on this machine.
    struct DriveInfo
    {
        char letter = 0;
        std::string label;    // the volume label, when a disc is in
        bool mediaPresent = false;
    };
    std::vector<DriveInfo> listDrives();

    // Windows: the system "Open" dialog for a disc image; "" when cancelled. `owner` = HWND or null.
    std::string chooseImageFile(void *owner);

    // Disc settings as stored in the settings file: "drive:D" or an image path.
    std::string sourceToSetting(const Disc &disc);
    std::unique_ptr<Disc> openFromSetting(const std::string &setting, std::string &error);

    // Where saves and settings live for a player: <exe dir>\userdata when that folder exists and is
    // writable (the portable zip ships it), else %APPDATA%\Project Amp (an installed copy).
    // PS2X_USERDATA overrides.
    std::string userDataDirectory();
    // The memory card folder inside it.
    std::string memoryCardDirectory();

    uint32_t crc32(const uint8_t *data, size_t size);

    // Host helpers for the save import (session 22). Windows; empty / false elsewhere.
    std::filesystem::path documentsFolder();                  // the user's Documents
    std::vector<std::filesystem::path> removableDriveRoots(); // SD cards and USB sticks with media
    // "Open" dialogs; "" when cancelled. `owner` = HWND or null.
    std::string chooseSaveFile(void *owner);
    std::string chooseFolder(void *owner, const char *title);
    void openInExplorer(const std::string &path);
    // Starts this program again with `argument` (and nothing else); the caller then exits.
    bool relaunch(const std::string &argument);
}

#endif
