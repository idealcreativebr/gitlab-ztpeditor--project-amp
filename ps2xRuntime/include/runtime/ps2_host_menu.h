#pragma once

// The in-game menu (session 23, the user's ask: "replace F1 with a new menu with tabs similar to
// how Dusklight's menu is setup"): F1 (F2 too, or the controller's Home / Guide / PS button) opens
// it - Video, Audio, Controls, Game, Cheats, About. Session 35: Advanced holds the rarer settings,
// the other tabs are one row per setting, and holding SELECT opens the menu too (a tap still reaches
// the game - ps2HostGamepadTakeMenuRequest). Escape or the window's close button asks before
// quitting. The game keeps running underneath (an online match must not stall) but gets no input
// while either is open; buttons still held when it closes count only after they are released.
// The old runtime debugger moved to F12.
//
// The drawing (ImGui) is built into the runner with the debug panel (ps2_host_menu.cpp); the state
// below lives in the runtime library (ps2_host_menu_state.cpp), for the pad code and the run loop.

// ---- runtime library -------------------------------------------------------------------------
// Any thread: the game must see no input now.
bool ps2HostMenuBlocksGameInput();
void ps2HostMenuSetBlocking(bool blocking);
// The window's close button / Alt+F4 (the run loop): ask instead of closing. The menu takes it.
void ps2HostMenuRequestQuit();
bool ps2HostMenuTakeQuitRequest();
// The player confirmed quitting (the run loop stops).
void ps2HostMenuConfirmQuit();
bool ps2HostMenuQuitConfirmed();
// Set once the menu exists (the debug UI is built in and running): without it, a close request
// just closes.
void ps2HostMenuSetAvailable(bool available);
bool ps2HostMenuAvailable();

// ---- runner (ImGui) ---------------------------------------------------------------------------
// Main thread, once a frame, before drawing: hotkeys, the controller's menu button, a pending
// close request. True when the menu or the quit dialog needs drawing this frame.
bool ps2HostMenuUpdate();
// Main thread, between rlImGuiBegin and rlImGuiEnd.
void ps2HostMenuDraw();
