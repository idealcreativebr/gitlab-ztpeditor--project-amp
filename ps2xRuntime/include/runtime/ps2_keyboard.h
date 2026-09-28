#pragma once

// The PC keyboard as the PS2's controller and USB keyboard (session 19, AMPLITUDE_RECOMP.md 4 #169;
// ps2_pad.cpp). Kept out of ps2_pad.h: that one is included by ps2_runtime.h and so by every
// generated batch.

// Main thread, once per host frame: routes the keyboard to the controller or, while the game's
// on-screen keyboard is open (or F3 says so), to the emulated USB keyboard.
void ps2KeyboardHostFrame();
// Draws the "KEYBOARD: TYPING" notice while typing (and briefly after a switch).
void ps2KeyboardDrawOverlay(float screenWidth, float screenHeight);
