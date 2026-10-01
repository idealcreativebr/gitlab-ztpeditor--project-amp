#include "runtime/ps2_pad.h"
#include "runtime/ps2_keyboard.h"
#include "runtime/ps2_host_gamepad.h"
#include "runtime/ps2_host_menu.h"
#include "ps2_host_backend.h"
#include "runtime/ps2_host_settings.h"
#include "ps2x/iop/host_usbkb.h"
#include "ps2x/iop/host_mtap.h"
#include <algorithm>
#include <atomic>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;

    // ---- One PC keyboard, two PS2 devices (session 19, AMPLITUDE_RECOMP.md 4 #169) -------------
    //
    // SESSION 20: by default the keyboard is ONLY the USB keyboard (always typing) and the pad is the
    // controller (ps2_host_gamepad.cpp). What follows is the keyboardAsController setting:
    // without a gamepad the keyboard is the controller. While the game's on-screen keyboard is
    // open (ps2GameTextEntryActive) it is instead a USB keyboard: the held keys go to the USBKB
    // service as 8-byte HID reports and the controller sees nothing - except Esc, which stays the
    // controller's Back (Triangle): the panel ignores a USB Esc. F3 flips the mode by hand (until
    // the panel opens or closes again). A key held across a switch counts in neither mode until it
    // is released, so the Cross that opens the panel types no "x" and the Enter that accepts does
    // not press START on the next screen. Sampled once per host frame on the main thread;
    // readState (EE thread) uses the published controller bits.
    struct KeyUsage
    {
        int key;       // raylib KEY_*
        uint8_t usage; // USB HID usage (keyboard page); 0xE0.. are the modifiers
    };
    constexpr KeyUsage kUsages[] = {
        {KEY_A, 0x04}, {KEY_B, 0x05}, {KEY_C, 0x06}, {KEY_D, 0x07}, {KEY_E, 0x08}, {KEY_F, 0x09},
        {KEY_G, 0x0A}, {KEY_H, 0x0B}, {KEY_I, 0x0C}, {KEY_J, 0x0D}, {KEY_K, 0x0E}, {KEY_L, 0x0F},
        {KEY_M, 0x10}, {KEY_N, 0x11}, {KEY_O, 0x12}, {KEY_P, 0x13}, {KEY_Q, 0x14}, {KEY_R, 0x15},
        {KEY_S, 0x16}, {KEY_T, 0x17}, {KEY_U, 0x18}, {KEY_V, 0x19}, {KEY_W, 0x1A}, {KEY_X, 0x1B},
        {KEY_Y, 0x1C}, {KEY_Z, 0x1D}, {KEY_ONE, 0x1E}, {KEY_TWO, 0x1F}, {KEY_THREE, 0x20},
        {KEY_FOUR, 0x21}, {KEY_FIVE, 0x22}, {KEY_SIX, 0x23}, {KEY_SEVEN, 0x24}, {KEY_EIGHT, 0x25},
        {KEY_NINE, 0x26}, {KEY_ZERO, 0x27}, {KEY_ENTER, 0x28}, {KEY_BACKSPACE, 0x2A},
        {KEY_TAB, 0x2B}, {KEY_SPACE, 0x2C}, {KEY_MINUS, 0x2D}, {KEY_EQUAL, 0x2E},
        {KEY_LEFT_BRACKET, 0x2F}, {KEY_RIGHT_BRACKET, 0x30}, {KEY_BACKSLASH, 0x31},
        {KEY_SEMICOLON, 0x33}, {KEY_APOSTROPHE, 0x34}, {KEY_GRAVE, 0x35}, {KEY_COMMA, 0x36},
        {KEY_PERIOD, 0x37}, {KEY_SLASH, 0x38}, {KEY_CAPS_LOCK, 0x39},
        // F1-F3 are the runtime's (debugger, settings, this switch); the game's F-key macros keep F4-F12,
        // except F11 - the bug snapshot (session 28).
        {KEY_F4, 0x3D}, {KEY_F5, 0x3E}, {KEY_F6, 0x3F}, {KEY_F7, 0x40}, {KEY_F8, 0x41},
        {KEY_F9, 0x42}, {KEY_F10, 0x43}, {KEY_F12, 0x45},
        {KEY_PRINT_SCREEN, 0x46}, {KEY_SCROLL_LOCK, 0x47}, {KEY_PAUSE, 0x48}, {KEY_INSERT, 0x49},
        {KEY_HOME, 0x4A}, {KEY_PAGE_UP, 0x4B}, {KEY_DELETE, 0x4C}, {KEY_END, 0x4D},
        {KEY_PAGE_DOWN, 0x4E}, {KEY_RIGHT, 0x4F}, {KEY_LEFT, 0x50}, {KEY_DOWN, 0x51}, {KEY_UP, 0x52},
        {KEY_NUM_LOCK, 0x53}, {KEY_KP_DIVIDE, 0x54}, {KEY_KP_MULTIPLY, 0x55}, {KEY_KP_SUBTRACT, 0x56},
        {KEY_KP_ADD, 0x57}, {KEY_KP_ENTER, 0x58}, {KEY_KP_1, 0x59}, {KEY_KP_2, 0x5A}, {KEY_KP_3, 0x5B},
        {KEY_KP_4, 0x5C}, {KEY_KP_5, 0x5D}, {KEY_KP_6, 0x5E}, {KEY_KP_7, 0x5F}, {KEY_KP_8, 0x60},
        {KEY_KP_9, 0x61}, {KEY_KP_0, 0x62}, {KEY_KP_DECIMAL, 0x63},
        {KEY_LEFT_CONTROL, 0xE0}, {KEY_LEFT_SHIFT, 0xE1}, {KEY_LEFT_ALT, 0xE2}, {KEY_LEFT_SUPER, 0xE3},
        {KEY_RIGHT_CONTROL, 0xE4}, {KEY_RIGHT_SHIFT, 0xE5}, {KEY_RIGHT_ALT, 0xE6}, {KEY_RIGHT_SUPER, 0xE7},
    };

    // Session 28: the keyboard's controller keys are the player's (settings key_<button>, the
    // Controls tab); these are session 19's, the defaults.
    constexpr int kDefaultKeys[HostSettings::kKeyBindButtons][2] = {
        {KEY_UP, KEY_W},     {KEY_DOWN, KEY_S},   {KEY_LEFT, KEY_A},          {KEY_RIGHT, KEY_D},
        {KEY_X, KEY_SPACE},  {KEY_C, KEY_ESCAPE}, {KEY_Z, KEY_KP_0},          {KEY_V, KEY_KP_1},
        {KEY_Q, 0},          {KEY_E, 0},          {KEY_LEFT_SHIFT, 0},        {KEY_RIGHT_SHIFT, 0},
        {0, 0},              {0, 0},              {KEY_ENTER, 0},             {KEY_TAB, 0},
    };

    constexpr int kKeyCount = 512; // raylib key codes are < 512
    bool g_blocked[kKeyCount] = {}; // held across the last switch: ignored until released (main thread)
    std::atomic<uint16_t> g_keyboardPadButtons{0}; // controller buttons the keyboard holds
    std::atomic<int> g_keyboardPlayer{0};          // the player they are (keyboard_player)
    std::atomic<bool> g_typing{false};
    bool g_manualFlip = false;
    bool g_lastAuto = false;
    uint8_t g_lastReport[8] = {};
    double g_switchTime = -10.0;

    bool held(int key)
    {
        return key > 0 && key < kKeyCount && !g_blocked[key] && IsKeyDown(key);
    }

    // PS2X_USBKB_TYPE=<text> (tests): 1 s after the on-screen keyboard first opens, "hold" each
    // character of <text> for one host frame and release it for the next (letters, digits, space;
    // capitals with Left Shift). It goes through the same report path as the real keyboard.
    void testTypingState(bool textEntryActive, uint8_t &mods, uint8_t &usage)
    {
        static const char *s_text = std::getenv("PS2X_USBKB_TYPE");
        static double s_start = -1.0;
        static size_t s_next = 0;
        static bool s_down = false;
        if (s_text == nullptr || s_text[s_next] == 0)
            return;
        if (s_start < 0.0)
        {
            if (textEntryActive)
                s_start = GetTime() + 1.0;
            return;
        }
        if (GetTime() < s_start)
            return;
        s_down = !s_down;
        if (!s_down)
        {
            ++s_next;
            return;
        }
        const char c = s_text[s_next];
        if (c >= 'a' && c <= 'z')
            usage = static_cast<uint8_t>(0x04 + (c - 'a'));
        else if (c >= 'A' && c <= 'Z')
        {
            mods |= 0x02;
            usage = static_cast<uint8_t>(0x04 + (c - 'A'));
        }
        else if (c >= '1' && c <= '9')
            usage = static_cast<uint8_t>(0x1E + (c - '1'));
        else if (c == '0')
            usage = 0x27;
        else if (c == ' ')
            usage = 0x2C;
    }

    bool hasKey(const uint8_t report[8], uint8_t usage)
    {
        for (int i = 2; i < 8; ++i)
            if (report[i] == usage)
                return true;
        return false;
    }

    // Queue the change from g_lastReport to `target` the way a real keyboard's timeline would:
    // modifier changes and releases first, then one newly pressed key per report. The game reads
    // one report a frame and acts on the first key code of each (sub_28B318), so a Shift+letter
    // or two letters that arrive in the same host frame would otherwise lose a character.
    void pushSerialized(const uint8_t target[8])
    {
        uint8_t step[8] = {};
        step[0] = target[0];
        int n = 2;
        for (int i = 2; i < 8; ++i)
            if (g_lastReport[i] != 0 && hasKey(target, g_lastReport[i]))
                step[n++] = g_lastReport[i];
        if (std::memcmp(step, g_lastReport, 8) != 0)
        {
            ps2x::usbkb::pushReport(step);
            std::memcpy(g_lastReport, step, 8);
        }
        for (int i = 2; i < 8 && n < 8; ++i)
        {
            if (target[i] == 0 || hasKey(step, target[i]))
                continue;
            step[n++] = target[i];
            ps2x::usbkb::pushReport(step);
            std::memcpy(g_lastReport, step, 8);
        }
    }
}

void ps2KeyboardHostFrame()
{
    const bool usbConnected = ps2x::usbkb::enabled();
    // Session 20: by default the keyboard is only ever the USB keyboard - plugged into the PS2 and
    // typing wherever the game reads it, as on the console; the controller is the pad. The old
    // mapping (keyboard = pad, typing only in the on-screen keyboard, F3) is a setting.
    const bool legacy = hostSettings().keyboardAsController;
    if (legacy && IsKeyPressed(KEY_F3) && usbConnected)
        g_manualFlip = !g_manualFlip;
    const bool autoTyping = ps2GameTextEntryActive();
    if (autoTyping != g_lastAuto)
    {
        g_manualFlip = false;
        g_lastAuto = autoTyping;
    }
    const bool typing = usbConnected && (!legacy || (autoTyping != g_manualFlip));
    const HostSettings &hs = hostSettings();
    if (typing != g_typing.load(std::memory_order_relaxed))
    {
        for (const KeyUsage &k : kUsages)
            g_blocked[k.key] = IsKeyDown(k.key);
        for (const auto &keys : hs.keyBindings)
            for (const int key : keys)
                if (key > 0 && key < kKeyCount)
                    g_blocked[key] = IsKeyDown(key);
        g_typing.store(typing, std::memory_order_relaxed);
        g_switchTime = GetTime();
        std::fprintf(stderr, "[keyboard] %s\n", typing ? "typing (USB keyboard)" : "controller");
    }
    for (int key = 1; key < kKeyCount; ++key)
        if (g_blocked[key] && !IsKeyDown(key))
            g_blocked[key] = false;
    // Session 23: the menu has the keyboard - every key held now reaches the game only after release.
    if (ps2HostMenuBlocksGameInput())
        for (int key = 1; key < kKeyCount; ++key)
            if (IsKeyDown(key))
                g_blocked[key] = true;

    uint8_t report[8] = {};
    uint16_t pad = 0u;
    if (typing)
    {
        int n = 2;
        for (const KeyUsage &k : kUsages)
        {
            if (!held(k.key))
                continue;
            if (k.usage >= 0xE0u)
                report[0] |= static_cast<uint8_t>(1u << (k.usage - 0xE0u));
            else if (n < 8)
                report[n++] = k.usage;
        }
        if (held(KEY_ESCAPE))
        {
            if (legacy)
                pad |= PAD_TRIANGLE; // the on-screen keyboard's Back, as in session 19
            else if (n < 8)
                report[n++] = 0x29; // a real Esc: the game decides what it means
        }
    }
    else if (legacy)
    {
        for (int b = 0; b < HostSettings::kKeyBindButtons; ++b)
            if (held(hs.keyBindings[b][0]) || held(hs.keyBindings[b][1]))
                pad |= kKeyBindPadBits[b];
    }
    if (usbConnected)
    {
        uint8_t testUsage = 0u;
        testTypingState(autoTyping, report[0], testUsage);
        if (testUsage != 0u && !hasKey(report, testUsage))
            for (int i = 2; i < 8; ++i)
                if (report[i] == 0u)
                {
                    report[i] = testUsage;
                    break;
                }
        ps2x::usbkb::setHostLocks(hostKeyboardLocks());
        pushSerialized(report);
    }
    g_keyboardPadButtons.store(pad, std::memory_order_relaxed);
    g_keyboardPlayer.store(std::clamp(hs.keyboardPlayer, 0, kHostPadPlayers - 1), std::memory_order_relaxed);

    // Session 28: the multitap is "plugged in" when a third or fourth player is there (or always /
    // never, by the setting); the game notices within 1.5 s and deals its slots again.
    bool tap = false;
    if (hs.multitap == 1)
        tap = true;
    else if (hs.multitap == 0)
        tap = ps2PadPlayerPresent(2) || ps2PadPlayerPresent(3);
    if (tap != ps2x::mtap::present(0))
        std::fprintf(stderr, "[mtap] multitap %s port 1\n", tap ? "plugged into" : "taken out of");
    ps2x::mtap::setPresent(0, tap);
}

const char *const kKeyBindNames[HostSettings::kKeyBindButtons] = {
    "up", "down", "left", "right", "cross", "circle", "square", "triangle",
    "l1", "r1", "l2", "r2", "l3", "r3", "start", "select"};
const uint16_t kKeyBindPadBits[HostSettings::kKeyBindButtons] = {
    PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_CROSS, PAD_CIRCLE, PAD_SQUARE, PAD_TRIANGLE,
    PAD_L1, PAD_R1, PAD_L2, PAD_R2, PAD_L3, PAD_R3, PAD_START, PAD_SELECT};

void hostDefaultKeyBindings(int bindings[HostSettings::kKeyBindButtons][2])
{
    for (int b = 0; b < HostSettings::kKeyBindButtons; ++b)
    {
        bindings[b][0] = kDefaultKeys[b][0];
        bindings[b][1] = kDefaultKeys[b][1];
    }
}

bool ps2KeyboardKeyIsPadButton(int key)
{
    const HostSettings &hs = hostSettings();
    if (!hs.keyboardAsController || key <= 0)
        return false;
    for (const auto &keys : hs.keyBindings)
        if (keys[0] == key || keys[1] == key)
            return true;
    return false;
}

std::string ps2KeyName(int key)
{
    struct Named
    {
        int key;
        const char *name;
    };
    static constexpr Named kNames[] = {
        {KEY_SPACE, "Space"}, {KEY_ESCAPE, "Esc"}, {KEY_ENTER, "Enter"}, {KEY_TAB, "Tab"},
        {KEY_BACKSPACE, "Backspace"}, {KEY_INSERT, "Insert"}, {KEY_DELETE, "Delete"}, {KEY_RIGHT, "Right"},
        {KEY_LEFT, "Left"}, {KEY_DOWN, "Down"}, {KEY_UP, "Up"}, {KEY_PAGE_UP, "Page Up"},
        {KEY_PAGE_DOWN, "Page Down"}, {KEY_HOME, "Home"}, {KEY_END, "End"}, {KEY_CAPS_LOCK, "Caps Lock"},
        {KEY_SCROLL_LOCK, "Scroll Lock"}, {KEY_NUM_LOCK, "Num Lock"}, {KEY_PRINT_SCREEN, "Print Screen"},
        {KEY_PAUSE, "Pause"}, {KEY_LEFT_SHIFT, "Left Shift"}, {KEY_LEFT_CONTROL, "Left Ctrl"},
        {KEY_LEFT_ALT, "Left Alt"}, {KEY_LEFT_SUPER, "Left Win"}, {KEY_RIGHT_SHIFT, "Right Shift"},
        {KEY_RIGHT_CONTROL, "Right Ctrl"}, {KEY_RIGHT_ALT, "Right Alt"}, {KEY_RIGHT_SUPER, "Right Win"},
        {KEY_KB_MENU, "Menu"}, {KEY_APOSTROPHE, "'"}, {KEY_COMMA, ","}, {KEY_MINUS, "-"}, {KEY_PERIOD, "."},
        {KEY_SLASH, "/"}, {KEY_SEMICOLON, ";"}, {KEY_EQUAL, "="}, {KEY_LEFT_BRACKET, "["},
        {KEY_BACKSLASH, "\\"}, {KEY_RIGHT_BRACKET, "]"}, {KEY_GRAVE, "`"}, {KEY_KP_DECIMAL, "Num ."},
        {KEY_KP_DIVIDE, "Num /"}, {KEY_KP_MULTIPLY, "Num *"}, {KEY_KP_SUBTRACT, "Num -"},
        {KEY_KP_ADD, "Num +"}, {KEY_KP_ENTER, "Num Enter"}, {KEY_KP_EQUAL, "Num ="},
    };
    if (key <= 0)
        return std::string();
    if (key >= KEY_A && key <= KEY_Z)
        return std::string(1, static_cast<char>('A' + (key - KEY_A)));
    if (key >= KEY_ZERO && key <= KEY_NINE)
        return std::string(1, static_cast<char>('0' + (key - KEY_ZERO)));
    if (key >= KEY_KP_0 && key <= KEY_KP_9)
        return "Num " + std::to_string(key - KEY_KP_0);
    if (key >= KEY_F1 && key <= KEY_F12)
        return "F" + std::to_string(key - KEY_F1 + 1);
    for (const Named &n : kNames)
        if (n.key == key)
            return n.name;
    return "Key " + std::to_string(key);
}

std::string ps2KeyboardBindingSummary()
{
    static const char *const kLabels[HostSettings::kKeyBindButtons] = {
        "Up", "Down", "Left", "Right", "Cross", "Circle", "Square", "Triangle",
        "L1", "R1", "L2", "R2", "L3", "R3", "Start", "Select"};
    const HostSettings &hs = hostSettings();
    std::string text;
    for (int b = 0; b < HostSettings::kKeyBindButtons; ++b)
    {
        std::string keys = ps2KeyName(hs.keyBindings[b][0]);
        const std::string second = ps2KeyName(hs.keyBindings[b][1]);
        if (!second.empty())
            keys += keys.empty() ? second : "/" + second;
        if (keys.empty())
            continue;
        text += (text.empty() ? "" : ", ") + keys + " = " + kLabels[b];
    }
    return text;
}

int ps2PadPlayerForPort(int port, int slot)
{
    if (ps2x::mtap::gameSees(0))
        return port == 0 && slot >= 0 && slot < kHostPadPlayers ? slot : -1;
    return (port == 0 || port == 1) && slot == 0 ? port : -1;
}

bool ps2PadPlayerPresent(int player)
{
    if (player == 0)
        return true;
    if (player < 0 || player >= kHostPadPlayers)
        return false;
    if (hostSettings().keyboardAsController && hostSettings().keyboardPlayer == player)
        return true;
    return ps2HostGamepadActive() && ps2HostGamepadPlayerConnected(player);
}

void ps2KeyboardDrawOverlay(float screenWidth, float screenHeight)
{
    // Only the two-mode (keyboard-as-pad) setting has a mode worth showing; a USB keyboard that is
    // just a keyboard needs no banner.
    if (!hostSettings().keyboardAsController)
        return;
    const bool typing = g_typing.load(std::memory_order_relaxed);
    const bool recent = GetTime() - g_switchTime < 2.5;
    if (!typing && !recent)
        return;
    const char *text = typing ? "KEYBOARD: TYPING   (F3: controller)" : "KEYBOARD: CONTROLLER";
    const float scale = screenHeight / 720.0f;
    const int fontSize = static_cast<int>(20.0f * (scale < 1.0f ? 1.0f : scale));
    const int width = MeasureText(text, fontSize);
    const int pad = fontSize / 2;
    const int x = pad;
    const int y = pad; // top-left: the game keeps its button hints along the bottom
    (void)screenWidth;
    DrawRectangle(x - pad / 2, y - pad / 2, width + pad, fontSize + pad, Color{0, 0, 0, 170});
    DrawText(text, x, y, fontSize, typing ? Color{120, 220, 255, 255} : Color{230, 230, 230, 255});
}

bool PSPadBackend::readState(int port, int slot, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    // Session 23: the menu / quit dialog is open (or a button that closed it is still held) - the
    // game keeps running but sees an idle pad.
    if (ps2HostMenuBlocksGameInput())
        return true;

    // Session 28: each port / multitap slot is one player's - before, every port read the one
    // controller, so player 1's pad also played player 2.
    const int player = ps2PadPlayerForPort(port, slot);
    if (player < 0)
        return true;

    if (ps2HostGamepadActive())
    {
        // SDL's controllers (session 20), sampled every 1 ms on their own thread (session 23).
        const HostPadSnapshot pad = ps2HostGamepadSnapshotForGame(player);
        if (pad.connected)
        {
            clearBit(pad.buttons);
            data[4] = pad.rx;
            data[5] = pad.ry;
            data[6] = pad.lx;
            data[7] = pad.ly;
        }
    }
    else if (player == 0 && IsGamepadAvailable(kGamepad))
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
    }
    // The keyboard's buttons, as ps2KeyboardHostFrame last sampled them: none unless the
    // keyboard-as-controller setting is on (and it is not typing) - for its player only.
    if (player == g_keyboardPlayer.load(std::memory_order_relaxed))
        clearBit(g_keyboardPadButtons.load(std::memory_order_relaxed));

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
