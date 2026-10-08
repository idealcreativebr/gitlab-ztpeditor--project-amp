#pragma once

#include <cstdint>

// Session 34: the game's time as its VBlanks add it up - each VBlank adds the frame period in force
// when it started (hostGuestFramePeriodNs: 16.667 ms, or 1001/60000 s at the PS2's 59.94 Hz). The
// IOP-side models (the synth's stream ring) run on it: deterministic per guest frame, and at the
// PS2's rate as much time per frame as the console has. EeScheduler.cpp keeps it.
uint64_t ps2GuestTimeMicroseconds();
