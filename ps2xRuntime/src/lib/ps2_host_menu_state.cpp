// The in-game menu's shared state - see runtime/ps2_host_menu.h (session 23). The menu itself
// (ImGui) is built into the runner with the debug panel; the runtime library only needs to know
// whether the game may see input and whether the player asked to quit.

#include "runtime/ps2_host_menu.h"

#include <atomic>
#include <cstdlib>

namespace
{
    std::atomic<bool> g_blocking{false};
    std::atomic<bool> g_quitRequested{false};
    std::atomic<bool> g_quitConfirmed{false};
    std::atomic<bool> g_menuAvailable{false};
}

bool ps2HostMenuBlocksGameInput()
{
    return g_blocking.load(std::memory_order_acquire);
}

void ps2HostMenuSetBlocking(bool blocking)
{
    g_blocking.store(blocking, std::memory_order_release);
}

void ps2HostMenuRequestQuit()
{
    g_quitRequested.store(true, std::memory_order_release);
}

bool ps2HostMenuTakeQuitRequest()
{
    return g_quitRequested.exchange(false, std::memory_order_acq_rel);
}

void ps2HostMenuConfirmQuit()
{
    g_quitConfirmed.store(true, std::memory_order_release);
}

bool ps2HostMenuQuitConfirmed()
{
    return g_quitConfirmed.load(std::memory_order_acquire);
}

void ps2HostMenuSetAvailable(bool available)
{
    g_menuAvailable.store(available, std::memory_order_release);
}

bool ps2HostMenuAvailable()
{
    // PS2X_QUIT_CONFIRM=0: close at once (test scripts close the window with WM_CLOSE).
    static const bool s_confirm = []()
    {
        const char *value = std::getenv("PS2X_QUIT_CONFIRM");
        return !(value != nullptr && *value == '0');
    }();
    return s_confirm && g_menuAvailable.load(std::memory_order_acquire);
}
