#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The host controller (session 20): SDL2's game-controller layer, so every mainstream pad reads
// with the same layout (Xbox pads through XInput; DualSense, DualShock 4 and Switch Pro through
// SDL's HIDAPI drivers) and the game's two actuators drive its motors. raylib/GLFW read pads but
// cannot rumble them - and a DualSense on Bluetooth that SDL has switched to its full reports for
// rumble is no longer readable through DirectInput - so SDL does both, or neither.
//
// ps2HostGamepadFrame() (main thread, once per host frame) starts the PadPoll thread, which owns
// SDL: it samples at ~1 kHz, follows hot-plugging, publishes the pad state and applies the motors
// (session 23; PS2X_PAD_THREAD=0 = all of it on the main thread, once a frame). Any thread: the
// latest snapshot and motor requests. Without SDL (other platforms, or its init failed) ps2HostGamepadActive() is
// false and the caller falls back to raylib's gamepad.

struct HostPadSnapshot
{
    bool connected = false;
    uint16_t buttons = 0u; // PS2 pad bits, 1 = held (SELECT 0x0001 ... SQUARE 0x8000)
    uint8_t lx = 0x80u, ly = 0x80u, rx = 0x80u, ry = 0x80u;
    bool guide = false;    // Home / Guide / PS button (opens the menu; the PS2 pad has none)
};

// Every joystick SDL sees (session 23), for the Controls tab: a device SDL has no controller
// mapping for is listed but not used (the user's older laptop: "the controller didn't work").
struct HostJoystickInfo
{
    std::string name;
    std::string guid;
    bool mapped = false; // SDL knows its layout (a "game controller")
    bool inUse = false;  // the one the game reads
};
std::vector<HostJoystickInfo> ps2HostGamepadDevices();

// Controller setup (the Controls tab, session 23). Capture the raw inputs of one joystick (by GUID)
// one at a time; the menu builds an SDL mapping from them and hands it back to be applied (and kept
// in controller_mappings.txt beside the settings). Any thread; SDL work happens on the PadPoll thread.
void ps2HostGamepadCaptureBegin(const std::string &guid);
// The next input that moved away from rest since the last one returned - SDL mapping syntax: "b3"
// (button), "h0.4" (hat direction), "+a2" / "-a2" (half of an axis). Empty until then.
std::string ps2HostGamepadCaptureNext();
// Finish: apply `mapping` (a complete SDL mapping line; empty = cancel).
void ps2HostGamepadCaptureEnd(const std::string &mapping);

void ps2HostGamepadFrame();
void ps2HostGamepadShutdown();
bool ps2HostGamepadActive();
HostPadSnapshot ps2HostGamepadSnapshot();
// The game's read (scePadRead): the newest sample, held for the rest of the guest frame (session 23).
HostPadSnapshot ps2HostGamepadSnapshotForGame();
// The game's motors, as libpad's actuator bytes: the small one is on/off, the large one a speed.
void ps2HostGamepadSetMotors(uint8_t small, uint8_t large);
// The connected controller's name ("" when none) - any thread (a copy).
std::string ps2HostGamepadName();
