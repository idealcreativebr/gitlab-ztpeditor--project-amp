#pragma once

#include <cstdint>

// THE GUEST'S VIDEO TIMING, for HBLANK-clocked EE timers (session 20, AMPLITUDE_RECOMP.md 4 #179).
//
// On the console T0-T3 in HBLANK mode count the GS's own scanlines: 262.5 per field, 525 per frame,
// locked to VBlank. Here the EE timers count EE cycles, and VBlank comes from the host display
// clock - two clocks that drift and jitter against each other. Amplitude's intro movie loop resets
// T0 (HBLANK) after each flip, spins until 500 lines, then waits for the next even field: a 25-line
// (1.6 ms) margin on the console. Ours missed it ~70 times a movie (each a 4-field iteration: the
// picture falls 33 ms behind and the audio ring eventually replays a 128 ms pass).
//
// The EE scheduler publishes every VBlankStart it delivers: the field number, when it was
// delivered and when the next is due. A timer counting HBLANKs with no interrupt armed reads its
// count from that timeline - 262.5 lines per field, progress within a field scaled to the time
// left until the next VBlank - so 525 lines are two delivered fields, exactly as on the GS.

// EE thread, at each delivered VBlankStart (steady_clock nanoseconds). next <= delivered (no host
// pacing, e.g. PS2X_UNCAPPED) leaves the timers on EE cycles.
void ps2VideoTimelineField(uint64_t field, int64_t deliveredNs, int64_t nextDeadlineNs);
void ps2VideoTimelineReset();
// Scanlines since the first published field at host time nowNs, or a negative value when there is
// no timeline yet.
double ps2VideoTimelineLines(int64_t nowNs);
