#ifndef PS2RECOMP_REGISTER_CACHE_PASS_H
#define PS2RECOMP_REGISTER_CACHE_PASS_H

#include <string>
#include <string_view>

namespace ps2recomp
{
    // [general] register_cache = true (session 33): the generated functions keep the guest GPRs in C++
    // locals - a write-through cache, see ps2xRuntime/include/ps2_regcache.h. A last pass over a
    // generated function's text:
    //   * `#include "ps2_regcache.h"` right above the function (when addInclude) - below every other
    //     include, clear of the lines the hand-edit patches (Amplitude/patches/runner) anchor on;
    //   * `PS2RC_ENTER();` as the first statement of every generated function;
    //   * `PS2RC_RELOAD();` after every statement that may write the guest registers behind the
    //     function's back: a dispatchGuestBranch block (a guest call), and any other call that
    //     takes ctx and is not a known read-only runtime call (syscalls, breaks, traps, overflow
    //     exceptions, stubs, [patches] hooks).
    std::string applyRegisterCache(std::string_view code, bool addInclude);
}

#endif // PS2RECOMP_REGISTER_CACHE_PASS_H
