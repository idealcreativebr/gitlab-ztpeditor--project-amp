#ifndef PS2_CAPTURE_H
#define PS2_CAPTURE_H

// PERFORMANCE CAPTURE (session 32): `--capture` (the release's "Capture Performance.bat") records what a
// stutter report from someone else's PC needs, into one folder:
//   system.txt     the machine: CPU (model, cores, P/E cores, clocks, features), memory (modules, speed),
//                  every GPU (VRAM, driver), OpenGL, displays, Windows (version, power plan, HAGS, Game
//                  Mode/Bar recording), the disc's drive (SSD/HDD/USB/optical), this process
//   frames.csv     every host frame: its interval, each stage of the present loop, GS work and GPU time
//   samples.csv    once a second: frame rate, hitches, CPU (process, system, busiest core, DPC, clock),
//                  memory and page faults, GPU engine use and VRAM (ours, budget, the adapter's), disc
//                  reads, power, the song or screen being played
//   threads.csv    once a second: CPU time of each of our threads (named ones, the GL driver's by module)
//   processes.csv  once a second: other programs using CPU or GPU
//   log.txt        the runtime's log, every line stamped with the same clock as the .csv files
//   summary.txt    at exit: the system in short, frame times per song/screen, the worst hitches
//   perf-summary.txt (--diagnostics' table), settings-start.ini / settings.ini, crash.dmp if it crashed
// The clock of every file is seconds (or ms) since the capture started. F9 marks a moment ("I saw a
// stutter just now") in frames.csv and the log. Cheap on the game's threads: the main thread hands a
// small record over per frame; everything else runs on a low-priority sampler thread.

#include <cstddef>
#include <cstdint>
#include <string>

namespace capture
{
    bool enabled(); // PS2X_CAPTURE=<folder> (set by --capture)

    // main(), right after the log has its place: makes the folder, moves stderr into its timestamped
    // log.txt, writes system.txt, starts the sampler. False (and capture off) if the folder fails.
    bool start(const std::string &folder);
    // Every exit path (idempotent): last samples, summary.txt, the log drained.
    void finish();

    // Names the calling thread for threads.csv (SetThreadDescription; callable without <windows.h>).
    void nameThisThread(const char *name);
    // The folder this program's .exe is in (UTF-8; "" if unknown) - where the zip's captures go.
    std::string programFolder();
    // UTF-8 from the wide command line / environment (argv and getenv are in the ANSI code page):
    // the rest of the first argument starting with `prefix`, and an environment variable ("" if none).
    std::string argumentAfter(const char *prefix);
    std::string environment(const char *name);
    // Writes one line a batch file reads with `set /p` (in the console's code page). UTF-8 in.
    void writeForBatchFile(const std::string &path, const std::string &line);

    // Facts known after start, added to system.txt.
    void noteGl(const char *vendor, const char *renderer, const char *version, const char *glsl,
                const std::string &extras);
    void noteDisc(bool drive, const std::string &description);
    void noteSettingsFile(const std::string &path); // copied in at start and at the end
    void setGuestRam(const uint8_t *rdram);         // the song name / position for the samples
    void screen(const char *name);                  // the game changed screen (sub_20D718)
    void config(const std::string &key);            // window mode, size, internal scale, VSync (perfreport)

    // The GPU backend's running totals, read once per frame (main thread).
    enum GsCounter
    {
        GsDraws,
        GsPrims,
        GsTexDecodes,
        GsTexels,
        GsWritebacks,     // GPU -> CPU readbacks of a render target (each waits for the GPU)
        GsTargetSeeds,    // whole render targets uploaded from GS memory
        GsSeedsInPlace,   // parts of one re-seeded
        GsTransfers,
        GsUploads,
        GsSyncWaits,
        GsStaleRefreshes,
        GsFlipWaitUs,     // session 33: the guest waited at its flips for the GPU (GSGpuBackendNoteGuestFlip)
        GsTexHashHits,    // session 33: texture re-decodes skipped - the bytes matched a cached decode
        GsCount
    };

    // One host frame (main thread, after its swap). Times are steady_clock ns (0 = not reached).
    struct Frame
    {
        uint64_t serial = 0; // the GPU timer's frame serial (GSGpuBackendGpuTimerSerial)
        uint64_t tick = 0;   // the guest VSync tick shown
        int64_t loopTop = 0, tickSeen = 0, flip = 0, stage0 = 0, uploaded = 0, drawn = 0, fenceDone = 0,
                swapBegin = 0, swapEnd = 0, vblank = 0;
        int64_t pumpNs = 0, pumpMaxNs = 0; // GS execution while waiting for the VBlank / the flip
        int64_t holdNs = 0;                // session 34: a composed window's frame held before its swap
        uint32_t pumps = 0;
        bool prevFenceDone = true; // the previous frame had left the queue when this one was drawn
        bool skipped = false;      // not shown: the catch-up threw it away
        uint64_t gs[GsCount] = {};
        double gsExecMs = 0.0;
    };
    void frame(const Frame &f);
    void gpuTime(uint64_t serial, double ms); // the frame's GPU timer, read back a few frames later
    void vblank(double lateMs);               // EE thread: each VBlank, how late against its deadline
    void discRead(uint64_t bytes, int64_t ns);
    void mark(); // F9

    // The note to draw over the picture now (main thread), nullptr = none.
    const char *overlayText();
}

// The GPU backend's side (gs_gpu_backend.cpp).
void GSGpuBackendCaptureTotals(uint64_t *out, size_t count, double &execMs);
uint64_t GSGpuBackendGpuTimerSerial();

#endif
