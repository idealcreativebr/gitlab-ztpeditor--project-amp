#pragma once

// The first-boot screen (session 22): before the game starts, make sure there is a game disc -
// the one remembered in the settings, or one the player picks now: a disc image (.iso) through the
// system's "Open" dialog, or a DVD drive with the disc in it. Each is checked (ps2disc::identify:
// Amplitude NTSC-U, the exact executable this build was recompiled from) before it is accepted and
// remembered. Runs inside the game window, after PS2Runtime::initialize (it draws with ImGui).
//
// It also imports saves from a real PS2 or PCSX2 (ps2_save_import.h) into the memory card folder -
// here, before the game runs, so nothing else is using the card.
//
// Returns true once ps2disc::current() holds the right disc; false if the player closed the window.
// `forceChoice` shows the choices even when the remembered disc is fine; `importSaves` opens the
// save import first (the game then starts from the remembered disc when the player is done).
bool ps2DiscSetupRun(bool forceChoice, bool importSaves = false);
// After ps2DiscSetupRun: the player saw its choices or the save import (not just the "reading" line)
// - the launcher then stays away this time, the game starts as it always has (session 23).
bool ps2DiscSetupShown();
