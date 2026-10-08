#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The host controllers (session 20): SDL2's game-controller layer, so every mainstream pad reads
// with the same layout (Xbox pads through XInput; DualSense, DualShock 4 and Switch Pro through
// SDL's HIDAPI drivers) and the game's two actuators drive its motors. raylib/GLFW read pads but
// cannot rumble them - and a DualSense on Bluetooth that SDL has switched to its full reports for
// rumble is no longer readable through DirectInput - so SDL does both, or neither.
//
// ps2HostGamepadFrame() (main thread, once per host frame) starts the PadPoll thread, which owns
// SDL: it samples at ~1 kHz, follows hot-plugging, publishes the pads' state and applies the motors
// (session 23; PS2X_PAD_THREAD=0 = all of it on the main thread, once a frame). Any thread: the
// latest snapshots and motor requests. Without SDL (other platforms, or its init failed)
// ps2HostGamepadActive() is false and the caller falls back to raylib's gamepad.
//
// Session 28 (v1.01): up to four PLAYERS, each with its own controller - the game's ports and
// multitap slots map onto them (ps2_pad.cpp). A controller SDL knows is given the first free player
// when it connects (or the player it had last time - pad_order in the settings); one that only has
// the generic layout joins when a button on it is pressed, so a stray HID device never takes a seat.

constexpr int kHostPadPlayers = 4;

struct HostPadSnapshot
{
    bool connected = false;
    uint16_t buttons = 0u; // PS2 pad bits, 1 = held (SELECT 0x0001 ... SQUARE 0x8000)
    uint8_t lx = 0x80u, ly = 0x80u, rx = 0x80u, ry = 0x80u;
    bool guide = false;    // Home / Guide / PS button (opens the menu; the PS2 pad has none)
};

// Every joystick SDL sees (session 23), for the Controls tab.
struct HostJoystickInfo
{
    std::string name;
    std::string guid;
    int instanceId = -1;  // SDL's id for this connection (ps2HostGamepadAssign)
    bool mapped = false;  // SDL knows its layout (its database, controller_mappings.txt)
    bool generic = false; // read with the generic layout (no mapping of its own): may need setting up
    bool inUse = false;   // a player has it
    int player = -1;      // 0..3, -1 = none
    bool rumble = false;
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
// Every controller together (menus, the launcher, the disc setup): buttons ORed, the stick pushed
// furthest, the Guide of any.
HostPadSnapshot ps2HostGamepadSnapshot();
// The game's read (scePadRead) for one player: the newest sample, held for the rest of the guest
// frame (session 23).
HostPadSnapshot ps2HostGamepadSnapshotForGame(int player);
// A controller is assigned to this player (0..3).
bool ps2HostGamepadPlayerConnected(int player);
// Session 35: SELECT was held on a controller (setting select_menu): open the menu. True once per
// hold. The game sees that controller's SELECT only as a short press after a tap (Amplitude switches
// the camera view with it). Main thread.
bool ps2HostGamepadTakeMenuRequest();
// The game's motors for one player, as libpad's actuator bytes: the small one is on/off, the large
// one a speed.
void ps2HostGamepadSetMotors(int player, uint8_t small, uint8_t large);
// Player 1's controller's name ("" when none) - any thread (a copy).
std::string ps2HostGamepadName();
std::string ps2HostGamepadPlayerName(int player);
// Seat the controller with this SDL instance id as `player` (0..3; whoever had that seat moves to
// the controller's old one, if any), or take it out (-1). Remembered as pad_order.
void ps2HostGamepadAssign(int instanceId, int player);

// The SDL drivers Windows controllers are read through (settings pad_driver; applied at once).
enum class HostPadDriver : int
{
    Automatic = 0,   // SDL's choice: HIDAPI (PlayStation, Switch, ...), XInput + Raw Input (Xbox), DirectInput
    XInput = 1,      // Xbox-style pads through XInput only (no Raw Input / Windows.Gaming.Input)
    DirectInput = 2, // everything through DirectInput (older adapters; Xbox triggers share an axis)
};
void ps2HostGamepadSetDriver(HostPadDriver driver);
// The order players were given controllers in (GUIDs by player, "" = none), for the settings.
std::string ps2HostGamepadPadOrder();
void ps2HostGamepadSetPadOrder(const std::string &order);

// Session 28: shift every motor change by this much (ms, 0..100) - the controller then buzzes with
// the music as it is heard (the audio output path is longer than a PS2's). Any thread.
void ps2HostGamepadSetRumbleDelayMs(int ms);

// ---- The game's controller ports (session 28, ps2_pad.cpp) --------------------------------------
// The player (0..3) a port (0/1) and multitap slot (0..3) is, as the game currently deals them (with
// a multitap in port 1: its slots A-D are players 1-4; without: port 1 is player 1, port 2 player 2),
// or -1. Any thread.
int ps2PadPlayerForPort(int port, int slot);
// That player has something to play with: a controller, or the keyboard (keyboard_controls). Player
// 1 always counts as plugged in - the keyboard, the launcher and a pad connected later all reach it.
bool ps2PadPlayerPresent(int player);
