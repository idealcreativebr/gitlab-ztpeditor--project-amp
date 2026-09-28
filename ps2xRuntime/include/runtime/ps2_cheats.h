#pragma once

// The game's own cheats as menu switches (session 23; the menu's Cheats tab). Amplitude's cheats are
// button codes (freq2_config.txt's `long-cheats`: a sequence, then a command) whose handlers each flip
// one flag - found in IDA and switched here directly, on the game thread at a VBlank. The handlers'
// "a cheat was used" message (sub_27FBA8, which stops the console saving) is not sent: saving still
// works with these on. Only for Amplitude (SCUS-97258): the list is empty for anything else.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct Ps2Cheat
{
    std::string name;
    std::string description;
    std::string code;      // the console's button code, for reference
    bool action = false;   // a one-shot (Unlock ...), not an on/off
    bool gameplay = false; // changes play: not available in an online match
    int states = 2;        // 2 = off/on; more = a setting that cycles (the track shape)
};

const std::vector<Ps2Cheat> &ps2CheatList();
// -1 = not available now (why: ps2CheatUnavailableReason), else the current state (0 = off).
int ps2CheatState(size_t index);
const char *ps2CheatUnavailableReason(size_t index);
// Toggle / cycle / do - applied on the game thread at the next VBlank.
void ps2CheatActivate(size_t index);
// EE thread, every VBlank (EeScheduler).
void ps2CheatsOnVBlank(uint8_t *rdram);
