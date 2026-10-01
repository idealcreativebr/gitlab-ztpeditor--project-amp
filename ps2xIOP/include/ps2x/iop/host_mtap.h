#pragma once

// The multitap (session 28): Sony's MTAPMAN.IRX, as the game's libmtap sees it. Amplitude asks
// every 1.5 s whether a multitap sits in controller port 1 or 2 (sceMtapGetConnection) and, when
// the answer changes, deals its four player slots out again (sub_28C3B0 -> sub_28B048/sub_28BF28):
// with a multitap in port 1, players 1-4 are its slots A-D; without one, player 1 is port 1 and
// player 2 port 2 (a multitap in port 2 alone gives no third player). The runtime decides when one
// is "plugged in" (ps2_pad.cpp); the service answers the game and remembers what it told it, so the
// pad layer reads ports the way the game currently deals them.
namespace ps2x::mtap
{
    // The runtime: a multitap is in port 0 / 1 now.
    void setPresent(int port, bool present);
    bool present(int port);
    // What the game was last told (sceMtapGetConnection) - its slot layout follows this.
    bool gameSees(int port);
}
