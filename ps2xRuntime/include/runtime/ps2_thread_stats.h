#pragma once

// PS2X_THREAD_STATS=1 (session 20): how busy each named host thread is - CPU time (user + kernel)
// as a percentage of one core, printed as one `[threads]` line every ~2 s. The four hot threads
// (MainThread = GS execution + present, GameThread = the EE, Vif1Worker = VU1, GifWorker = GS
// packet processing) each need a core of their own; the busiest one is what a slower CPU hits
// first. Without the variable both calls return at once.

// Called by ThreadNaming::SetCurrentThreadName for the calling thread.
void ps2ThreadStatsRegisterCurrent(const char *name);
// Main loop, once per host frame: prints the line when the window is over.
void ps2ThreadStatsTick();
