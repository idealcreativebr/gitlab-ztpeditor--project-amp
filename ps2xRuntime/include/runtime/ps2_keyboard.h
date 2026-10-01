#pragma once

#include <string>

// The PC keyboard as the PS2's controller and USB keyboard (session 19, AMPLITUDE_RECOMP.md 4 #169;
// ps2_pad.cpp). Kept out of ps2_pad.h: that one is included by ps2_runtime.h and so by every
// generated batch.

// Main thread, once per host frame: routes the keyboard to the controller or, while the game's
// on-screen keyboard is open (or F3 says so), to the emulated USB keyboard.
void ps2KeyboardHostFrame();
// Draws the "KEYBOARD: TYPING" notice while typing (and briefly after a switch).
void ps2KeyboardDrawOverlay(float screenWidth, float screenHeight);
// Session 28: this raylib key presses a PS2 button (keyboard_controls on, and the key bound).
bool ps2KeyboardKeyIsPadButton(int key);
// A one-line summary of the keyboard's controller keys ("Arrows/WASD = D-pad, X/Space = Cross, ...").
std::string ps2KeyboardBindingSummary();
// raylib key code -> a short name ("Left Shift", "Q", "Num 0"); "" for 0.
std::string ps2KeyName(int key);
