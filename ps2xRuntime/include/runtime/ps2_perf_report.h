#ifndef PS2_PERF_REPORT_H
#define PS2_PERF_REPORT_H

// A short performance summary for bug reports (session 22): run the game with --diagnostics and
// userdata\project-amp-perf.txt holds a few lines anyone can paste - the machine (which GPU renders,
// which adapters exist, the display, AC or battery) and, for every configuration played (window
// mode, window size, internal scale, VSync), how the frames went: shown and game frame rates,
// repeats/skips, GPU time per frame, frame-fence waits, late VBlanks, GS readbacks.
//
// The numbers come from the runtime's existing 2-second diagnostics windows (PS2X_PRESENT_STATS,
// PS2X_GPU_STATS, PS2X_VBLANK_STATS - --diagnostics turns them on); each window is added to the
// configuration that was current. Thread-safe; cheap when disabled (one flag test).

#include <cstdint>
#include <string>

namespace perfreport
{
    bool enabled(); // PS2X_DIAGNOSTICS=1 (set by --diagnostics)

    // Where the summary goes (default: project-amp-perf.txt in the working folder).
    void setOutputPath(const std::string &path);

    // The machine, logged to stderr always and kept for the summary's header.
    void logSystem();                                               // adapters, power, Windows version
    void setGpu(const char *vendor, const char *renderer, const char *version); // the GL context's
    void setDisplay(int width, int height, int refreshHz, const char *monitorName);
    // Session 28: the GL context's GPU ("renderer | version | vendor"), and a sentence for the player
    // when a two-GPU machine created it on the power-saving GPU ("" otherwise).
    std::string gpuInUse();
    std::string gpuWarning();

    // The current configuration (main thread, every host frame; logged when it changes).
    void setConfig(const char *windowMode, int width, int height, uint32_t scale, bool vsync);

    // The diagnostics windows.
    void addPresent(double windowMs, uint32_t presents, uint32_t fresh, uint32_t repeat, uint32_t skip, bool locked,
                    double periodMs);
    void addGpuTime(uint32_t frames, double sumMs, double maxMs, uint32_t over16);
    void addFence(uint32_t waits, double sumMs, double maxMs);
    void addFlips(double windowMs, uint64_t flips);
    void addVblank(uint32_t count, uint32_t late8, uint32_t late17, double maxLateMs);
    void addReadbacks(uint64_t writebacks, uint64_t pixels, uint64_t syncWaits);
    // The guest clock (EE cycles = COP0 Count, the game's time base) minus real time since boot, ms.
    void addClockDrift(double driftMs);
    // The last online clock-sync state (the game hooks' `[online]` line), for the summary.
    void setOnline(const std::string &line);

    // Writes the summary now (also done every 10 s and at exit).
    void flush();
}

#endif
