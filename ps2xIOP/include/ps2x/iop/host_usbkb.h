#pragma once

#include <cstdint>

// The host side of the emulated USB keyboard (session 19, AMPLITUDE_RECOMP.md 4 #169).
//
// Sony's USBKB.IRX only queues raw 8-byte boot-protocol HID reports - one per change of the key
// state - and the game's libusbkb on the EE turns them into characters (key repeat, ASCII, US/JP
// layout). So the host just produces reports: the runtime samples the PC keyboard while the game
// is taking text and pushes a report whenever the set of held keys changes. The USBKB service
// (modules/usbkb.cpp) hands them to the game exactly as the IRX's Read would.
namespace ps2x::usbkb
{
    // report: [0] modifiers (LCtrl LShift LAlt LGui RCtrl RShift RAlt RGui), [1] 0, [2..7] usages.
    void pushReport(const uint8_t report[8]);
    // The PC's lock keys (bit 0 Num Lock, 1 Caps Lock, 2 Scroll Lock) - the keyboard's LEDs when
    // the game leaves them in automatic mode, so letter case follows the physical Caps Lock.
    void setHostLocks(uint8_t locks);
    // PS2X_USBKB=0 unplugs the keyboard (the game then sees none, as before session 19).
    bool enabled();
}
