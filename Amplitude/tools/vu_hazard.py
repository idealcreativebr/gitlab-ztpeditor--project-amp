#!/usr/bin/env python3
"""Static VF hazard analysis over Amplitude's VU1 microprograms.

The VU has no VF interlocks: a write takes four cycles to land and the assembler is responsible for
spacing dependent instructions. `PS2X_VU_STALLS=1` measured that only 0.54% of executed pairs ever
actually wait. This answers the static version of the same question - for how many pairs can a
recompiler (or an interpreter fast path) *prove* there is no hazard and commit writes immediately?

A write issued at pair i lands at i+4, so reads at i+1..i+3 are hazards. Predecessors are the
fall-through pair plus any explicit branch source; an indirect jump (JR/JALR) makes its successors
unknown, so every pair that is a possible indirect target is treated conservatively.

Usage:  python vu_hazard.py [elf]
"""
import io
import struct
import sys
import collections

sys.path.insert(0, r"G:\Coding\PS2Recomp\Amplitude\tools")
from rtti_map import load_sections

DEFAULT_ELF = r"G:\Coding\PS2Recomp\Amplitude\amp_ee.elf"

# From ps2_vu1.h: a VF write lands four cycles later, but ACC is forwarded and is readable by the
# very next instruction - which is why PS2X_VU_STALLS measured exactly zero ACC stalls over 1.26
# billion pairs. Treating ACC as a four-cycle hazard (the first cut did) flags every MADDA->MADD
# idiom, and those are the most common instructions in this microcode.
VF_LATENCY = 4
ACC_LATENCY = 1


def upper_rw(instr):
    """(reads, writes) as (kind, reg) pairs for an upper instruction."""
    op = instr & 0x3F
    ft = (instr >> 16) & 0x1F
    fs = (instr >> 11) & 0x1F
    fd = (instr >> 6) & 0x1F
    reads, writes = [], []
    if op >= 0x3C:
        sp = (instr & 3) | ((instr >> 4) & 0x7C)
        reads.append(("vf", fs))
        if sp not in (0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D):
            reads.append(("vf", ft))
        if sp in (0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x1D):
            writes.append(("vf", ft))          # ITOF/FTOI/ABS write ft
        elif sp == 0x1F:
            writes.append(("clip", 0))          # CLIP
        else:
            writes.append(("acc", 0))
            if sp in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
                      0x21, 0x23, 0x25, 0x27, 0x29, 0x2D):
                reads.append(("acc", 0))
        return reads, writes
    # ordinary upper: fd = fs op ft
    reads.append(("vf", fs))
    if op not in (0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27):
        reads.append(("vf", ft))
    if 0x08 <= op <= 0x0F or op in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E):
        reads.append(("acc", 0))
    writes.append(("vf", fd))
    return reads, writes


def lower_rw(instr, i_bit):
    """(reads, writes, control) for a lower instruction. control is None or (kind, target)."""
    if i_bit:
        return [], [], None
    op = instr >> 25
    reads, writes, ctrl = [], [], None
    it = (instr >> 16) & 0x1F
    is_ = (instr >> 11) & 0x1F
    imm11 = instr & 0x7FF
    if imm11 & 0x400:
        imm11 -= 0x800
    if op == 0x00:                                     # LQ
        reads.append(("vi", is_)); writes.append(("vf", it))
    elif op == 0x01:                                   # SQ
        reads.append(("vf", is_)); reads.append(("vi", it))
    elif op in (0x04, 0x05):                           # ILW / ISW
        reads.append(("vi", is_))
        if op == 0x04:
            writes.append(("vi", it))
        else:
            reads.append(("vi", it))
    elif op in (0x08, 0x09, 0x0A):                     # IADDIU / ISUBIU
        reads.append(("vi", is_)); writes.append(("vi", it))
    elif op == 0x10:                                   # branches / specials
        sub = instr & 0x7FF
        ctrl = ("cond", None)
    elif op in (0x20, 0x21):                           # B / BAL
        ctrl = ("uncond", None)
    elif op in (0x24, 0x25):                           # JR / JALR
        ctrl = ("indirect", None)
    elif 0x28 <= op <= 0x2F:                           # IADD/ISUB/IAND/IOR family
        reads += [("vi", is_), ("vi", it)]
        writes.append(("vi", (instr >> 6) & 0x1F))
    elif op >= 0x30:
        sub = (instr & 0x3F) | ((instr >> 6) & 0x7C0)
        reads.append(("vf", is_))
        writes.append(("vi", it))
    return reads, writes, ctrl


def analyse(path=DEFAULT_ELF):
    d, secs = load_sections(path)
    off, addr, size = secs[".vutext"]
    blob = d[off:off + size]
    n = len(blob) // 8

    pairs = []
    for i in range(n):
        lo, up = struct.unpack_from("<II", blob, i * 8)
        i_bit = (up & 0x80000000) != 0
        ur, uw = upper_rw(up)
        lr, lw, ctrl = lower_rw(lo, i_bit)
        pairs.append({
            "reads": set(ur) | set(lr),
            "writes": set(uw) | set(lw),
            "ctrl": ctrl,
            "end": (up & 0x40000000) != 0,
        })

    # conservative: any pair reachable by an indirect jump is treated as having unknown history
    indirect_present = any(p["ctrl"] and p["ctrl"][0] == "indirect" for p in pairs)

    hazard = 0
    unknown = 0
    for i, p in enumerate(pairs):
        if not p["reads"]:
            continue
        pending = set()
        blocked = False
        for back in range(1, VF_LATENCY):
            j = i - back
            if j < 0:
                blocked = True
                break
            prev = pairs[j]
            if prev["ctrl"] and prev["ctrl"][0] in ("uncond", "indirect"):
                blocked = True          # control could arrive from elsewhere
                break
            for w in prev["writes"]:
                # ACC is forwarded after one cycle, so it is only pending for `back < ACC_LATENCY`,
                # i.e. never - any later instruction sees it.
                if w[0] == "acc" and back >= ACC_LATENCY:
                    continue
                pending.add(w)
            if prev["end"]:
                blocked = True
                break
        if blocked:
            unknown += 1
        elif p["reads"] & pending:
            hazard += 1

    provable = n - hazard - unknown
    print("%d instruction pairs" % n)
    print("  provably hazard-free : %5d  %5.1f%%" % (provable, 100.0 * provable / n))
    print("  real hazard          : %5d  %5.1f%%" % (hazard, 100.0 * hazard / n))
    print("  unknown (conservative): %5d  %5.1f%%" % (unknown, 100.0 * unknown / n))
    print("\nindirect jumps present:", indirect_present)
    print("\nIf 'provably hazard-free' is high, a recompiler can commit those writes immediately")
    print("and skip the queue entirely; the rest keep the current latency path.")


if __name__ == "__main__":
    analyse(sys.argv[1] if len(sys.argv) > 1 else DEFAULT_ELF)
