// TEMP diagnostics: where the front end's geometry goes (EE -> ring -> VIF1 -> VU1 -> GIF).
// Remove with the rest of session 5's probes.
#pragma once

#include <string>

#include <cstdint>

// Session 33: the VU arithmetic counters (DIV/RSQRT, CLIP - the "VU arithmetic" group below) are
// bumped once per VU instruction, on the VIF1 worker for VU1 and the EE thread for VU0, which share
// that cache line. They are diagnostics (session 15's degenerate-divide census, the [gfx] clip=
// field), so they are compiled out unless the build sets PS2X_VU_CENSUS=1.
#ifndef PS2X_VU_CENSUS
#define PS2X_VU_CENSUS 0
#endif
#if PS2X_VU_CENSUS
#define PS2X_VU_COUNT(statement) \
    do                           \
    {                            \
        statement;               \
    } while (0)
#else
#define PS2X_VU_COUNT(statement) ((void)0)
#endif

namespace ps2xgfx
{
    // Grouped by the thread that bumps them, one cache line (or more) per group: the VIF1 worker
    // bumps the VU group millions of times a second (CLIP, every native overlay), and when
    // `primsDrawn` (main thread, ~1.6M/s) shared its line the two cores traded it on every
    // increment (session 18). Field order is free - the struct is only ever value-initialised
    // and copied.
    struct Census
    {
        // EE thread (DMA kicks, PATH3, flips).
        uint64_t spr0Fills;
        uint64_t spr0Bytes;
        uint64_t vif1ChainStarts;
        uint64_t gifStarts;
        uint64_t gifQwc;
        uint64_t mskpath3On;
        uint64_t mskpath3Off;
        uint64_t path3Held;
        uint64_t path3Flushed;
        uint64_t flips;
        // VIF1 worker: VIF commands, VU runs, XGKICK.
        alignas(64) uint64_t vif1Calls;
        uint64_t vif1Bytes;
        uint64_t vif1Unpacks;
        uint64_t vif1UnpackBytes;
        uint64_t vif1Mscal;
        uint64_t vif1Mscnt;
        uint64_t vif1Mpg;
        uint64_t vif1DirectQw;
        uint64_t vif1Flush;
        uint64_t vif1Unknown;
        uint64_t vuRuns;
        uint64_t vuCycleCapped;
        uint64_t vuStoppedEarly;
        uint64_t xgkickStart;
        uint64_t xgkickRestartDrop;
        uint64_t xgkickDone;
        uint64_t xgkickBytes;
        uint64_t xgkickOverflow;
        // Session 15: the degenerate-divide census behind the user-reported green wash.
        // A beam billboard gets its width from a normalise; when the beam points at the
        // camera the perpendicular collapses, and a zero divisor makes the VU's FDIV return
        // +-FLT_MAX rather than an infinity. The microcode then clips that vertex back to
        // the screen edge, which is why the wash's corners sit exactly on the scissor.
        // The POSITIVE CONTROL for the three counters below it (4 #123): every frame of a
        // 250 s run reported div0=rsqrt0=huge=0, which is also what a counter that is never
        // reached reports. A non-zero total is what makes those zeros mean something.
        // VU arithmetic: VU1 on the worker, VU0 (the same native helpers) on the EE thread.
        alignas(64) uint64_t vuDivTotal; // every DIV and RSQRT executed
        uint64_t vuDivZero;      // DIV with a zero (or flushed-denormal) divisor
        uint64_t vuRsqrtZero;    // RSQRT likewise
        uint64_t vuDivHuge;      // DIV/RSQRT result over 1e30 without hitting the zero path
        uint64_t clipTotal;
        uint64_t clipOutside;
        uint64_t kickTagsZero;
        uint64_t kickTagsNonZero;
        uint64_t vuInstructions;
        uint64_t vuCycles;
        // Main thread (GS backends).
        alignas(64) uint64_t primsDrawn;
        uint64_t pixelsTried;
        uint64_t pixelsWritten;
        uint64_t texelsSampled;
        // GIF submission: PATH1/2 from the worker, PATH3 from the EE thread.
        alignas(64) uint64_t pathPackets[4];
        uint64_t pathBytes[4];
    };

    extern Census g_census;
    extern const unsigned char *g_scanRdram;
    extern unsigned int g_lastMscalPc; // TEMP diag: entry point of the running VU1 program
    extern unsigned int g_lastMscalTop; // TEMP diag: the double-buffer base it ran with
    // TEMP diag (session 15): the VU1 program whose XGKICK is being submitted right now, and
    // the VU memory address it was read from. Set around the PATH1 submit in finishXgkick, so
    // anything downstream on the guest thread - PS2X_GS_PRIMDUMP in particular - can attribute
    // a primitive to the microcode that produced it. Zero for PATH2/PATH3.
    extern unsigned int g_path1Program;
    extern unsigned int g_lastVuJalr;   // TEMP diag (session 15): last VU1 JALR target
    extern unsigned int g_path1Routine; // TEMP diag (session 15): that target, latched at submit
    // TEMP diag (session 15): VU1 data memory as it stood at the XGKICK being submitted.
    extern unsigned char g_vuInputSnapshot[16384];
    extern unsigned int g_vuInputValid;
    extern unsigned int g_vuInputTop;   // VIF1 TOP: which double buffer the program read
    extern unsigned char g_vuPreSnapshot[16384]; // VU1 data memory at MSCAL, before the program runs
    extern unsigned int g_vuPreValid;
    extern const unsigned char *g_vif1PacketBase; // TEMP diag (session 15)
    extern unsigned int g_vif1PacketPhys;
    extern const char *g_vif1PacketKind;          // "chain" | "spr" | "rdram"
    // TEMP diag (session 15): a VIF1 chain packet is a COPY assembled segment by segment by the
    // DMA chain walker, so an offset inside it is not a guest address. This maps it back:
    // returns the guest address the byte at `offset` was copied from, or 0xFFFFFFFF.
    unsigned int chainGuestAddress(const unsigned char *buffer, unsigned int offset);
    bool chainSegmentsEnabled();
    unsigned int vuInputCaptureTbp();   // PS2X_VU_INDUMP=<tbp0>, the texture that names the object
    bool vuInputCaptureEnabled();
    extern unsigned int g_path1Source;
    extern const unsigned char *g_scanVram;
    extern const unsigned char *g_scanVu1Code; // the F11 snapshot's VU1 memory (session 29)
    extern const unsigned char *g_scanVu1Data;
    // The GS vsync counter, so the clock trace can report ticks per vsync rather than per flip.
    extern const void *g_scanVsyncTick;
    void censusTick();

    // PS2X_GIF_DUMP=<file>: records every GIF packet (and each flip) in the same
    // record format as a PCSX2 GS dump's packet stream, so both can be parsed by
    // the same script. PS2X_GIF_DUMP_AFTER / PS2X_GIF_DUMP_FRAMES pick the window.
    void gifDumpPacket(uint32_t pathId, const uint8_t *data, uint32_t sizeBytes);
    void gifDumpFlip();
    // Session 28, the player's bug snapshot (F11): from the next flip, the GS memory (4 MB, to
    // <base>.vram) and the GIF packets of `frames` frames (to <base>.gif, PS2X_GIF_DUMP's format).
    // Session 29: also main RAM (<base>.ram), VU1 code + data (<base>.vu1) and the VIF1 packets of
    // the same frames (<base>.vif1: [u32 size][data] records, size 0 = a flip).
    // Any thread; false if one is already running.
    bool gifSnapshotArm(const std::string &base, int frames);

    // Prints a few CLIP inputs per window (PS2X_CLIP_SAMPLES=n).
    void clipSample(float x, float y, float z, float w, unsigned int flags);

    // PS2X_VU1_DUMP=<file> (+ _AFTER_SECONDS): writes VU1 code and data memory once,
    // with the microprogram entry points seen so far, for offline disassembly.
    // PS2X_VIF1_DUMP=<file> (+ _AFTER_SECONDS, _CALLS): raw VIF1 data as [u32 size][data].
    void vif1Dump(const unsigned char *data, unsigned int sizeBytes);

    // PS2X_FIND_HEADER=1: prints where a VU1 batch header sits in guest memory.
    void headerScan(const unsigned char *data, unsigned int sizeBytes,
                    unsigned int guestBase, const char *space, const void *hostBase);

    void vu1Dump(const unsigned char *code, unsigned int codeSize,
                 const unsigned char *data, unsigned int dataSize, unsigned int startPc);
}
