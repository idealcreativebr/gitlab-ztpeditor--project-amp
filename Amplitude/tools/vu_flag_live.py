#!/usr/bin/env python3
r"""How many of VU1's MAC/status/CLIP flag writes are ever read?

The recompiler computes the FMAC flags for every pair that writes them, and the title-screen
profile put that machinery (normalizeFmacResult, calculateFmacProductSticky,
calculateFmacExactResult) at ~15% of the guest thread's working time. A static recompiler can see
the whole microcode at once, so it can tell whether anyone ever *reads* a given flag write - and
not computing a flag nobody reads is dead-code elimination, not an approximation.

This measures the opportunity before any of it is built. A flag write at pair P is LIVE if some
path from P reaches a flag reader before another pair overwrites the flags. Conservative in three
ways, all of them towards "assume live":

  * an indirect jump (`UNKNOWN` successor) makes the write live - control could go anywhere;
  * running off the end of the resident microcode makes it live;
  * CLIP shares the set with MAC/status, although the hardware writes and reads them separately,
    so a CLIP write counts as overwriting MAC. That is the wrong direction for *eliding*, so the
    real generator must split them; here it only makes the estimate pessimistic.

Static counts are a lower bound on the win: the pairs inside loops run far more often than the
straight-line ones, so weight by the disassembly before believing a number.

Usage:  python vu_flag_live.py [--per-program] [--list]
"""
import collections
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu_recomp as R  # noqa: E402
import vu_isa  # noqa: E402


def flag_live(pairs, covered, succ, start):
    """Can a flag reader be reached from `start` before the flags are overwritten?"""
    seen = set()
    stack = list(succ.get(start, ()))
    if not stack:
        # The program ends here. VU state survives a program end, so the NEXT MSCAL could read
        # these flags - there is no "end of life" for them inside one program.
        return True, "program end"
    while stack:
        pc = stack.pop()
        if pc == R.UNKNOWN:
            return True, "indirect jump"
        if pc in seen:
            continue
        seen.add(pc)
        if pc not in covered:
            return True, "leaves the resident code"
        if not succ.get(pc):
            return True, "program end"
        pair = pairs.get(pc)
        if pair is None:
            return True, "undecoded"
        if R.reads_flags(pair):
            return True, "read at 0x%04X" % pc
        if R.writes_flags(pair):
            continue  # overwritten before any read, on this path
        stack.extend(succ.get(pc, ()))
    return False, "no reader on any path"


def main():
    per_program = "--per-program" in sys.argv
    show_list = "--list" in sys.argv

    image, source = R.load_image(R.DEFAULT_ELF, R.DEFAULT_IMAGE)
    pairs = vu_isa.decode_image(image, 0, R.PC_MASK)
    programs = R.discover(pairs, R.SEED_ENTRIES)
    print("source: %s" % source)

    total_writes = total_dead = 0
    reasons = collections.Counter()
    for program in programs:
        covered = set(program.pcs)
        succ = R.build_successors(pairs, covered)
        writes = dead = 0
        for pc in sorted(program.pcs):
            pair = pairs[pc]
            if not R.writes_flags(pair):
                continue
            writes += 1
            live, why = flag_live(pairs, covered, succ, pc)
            if not live:
                dead += 1
            reasons[why.split(" at ")[0].split(" 0x")[0]] += 1
            if show_list and not live:
                print("    dead 0x%04X" % pc)
        total_writes += writes
        total_dead += dead
        if per_program and writes:
            print("  %-12s %3d flag writes, %3d dead (%.0f%%)"
                  % (program.name, writes, dead, 100.0 * dead / writes))

    if total_writes == 0:
        print("no pairs write flags at all")
        return 0
    print("\n%d pairs write MAC/status/CLIP; %d of them are never read (%.1f%%)"
          % (total_writes, total_dead, 100.0 * total_dead / total_writes))
    print("why the live ones are live:")
    for why, n in reasons.most_common():
        print("  %-28s %4d" % (why, n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
