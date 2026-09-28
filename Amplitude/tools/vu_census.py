#!/usr/bin/env python3
"""Opcode census over Amplitude's VU1 microprograms.

The whole VU1 microcode is static: 13 `.DVP.overlay` sections in the EE ELF, each named with the
VU address it is uploaded to. This counts which instructions actually occur, which is what decides
how much of the VU ISA a recompiler has to cover.

Usage:  python vu_census.py [elf] [--disasm 0x31f0] [--limit N]
"""
import io
import re
import struct
import sys
import collections

sys.path.insert(0, r"G:\Coding\PS2Recomp\Amplitude\tools")
from rtti_map import load_sections
import vudis

DEFAULT_ELF = r"G:\Coding\PS2Recomp\Amplitude\amp_ee.elf"


def overlays(path):
    """The microcode lives in .vutext as (lower u32, upper u32) pairs.

    The `.DVP.overlay` sections are zero-filled placeholders with addr 0 - they describe where each
    program is uploaded, not what it contains. Word order was settled by decoding both ways: the
    lower-first reading gives 50 sensible upper opcodes and 31 lower ones, upper-first gives
    nonsense (LQ 1332 times).
    """
    d, secs = load_sections(path)
    off, addr, size = secs[".vutext"]
    return [(0, ".vutext", d[off:off + size])]


def mnemonic(text):
    """Strip operands and the dest mask, leaving the opcode name."""
    head = text.split()[0] if text else "?"
    return head.split(".")[0].rstrip("[IEMDT]") or head


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    path = args[0] if args else DEFAULT_ELF
    want = None
    if "--disasm" in sys.argv:
        want = int(sys.argv[sys.argv.index("--disasm") + 1], 16)
    limit = 40
    if "--limit" in sys.argv:
        limit = int(sys.argv[sys.argv.index("--limit") + 1])

    upper_counts = collections.Counter()
    lower_counts = collections.Counter()
    total_pairs = 0
    flags = collections.Counter()

    for va, name, blob in overlays(path):
        pairs = len(blob) // 8
        total_pairs += pairs
        if want is not None and va == want:
            print("=== %s  (VU 0x%04X, %d pairs) ===" % (name, va, pairs))
        for i in range(pairs):
            lo, up = struct.unpack_from("<II", blob, i * 8)
            u = vudis.upper(up, va + i * 8)
            l = vudis.lower(lo, va + i * 8) if hasattr(vudis, "lower") else "?"
            upper_counts[mnemonic(u)] += 1
            lower_counts[mnemonic(l)] += 1
            # I=31, E=30, M=29, D=28, T=27 (the VU manual and ps2_vu1_core.cpp's decoder).
            for bit, ch in ((31, "I"), (30, "E"), (29, "M"), (28, "D"), (27, "T")):
                if up & (1 << bit):
                    flags[ch] += 1
            if want is not None and va == want and i < limit:
                print("  %04X: %-44s | %s" % (va + i * 8, u, l))

    print("\n%d instruction pairs across %d programs" % (total_pairs, len(overlays(path))))
    print("\n--- UPPER opcodes (%d distinct) ---" % len(upper_counts))
    for k, v in upper_counts.most_common():
        print("   %-12s %5d  %5.1f%%" % (k, v, 100.0 * v / total_pairs))
    print("\n--- LOWER opcodes (%d distinct) ---" % len(lower_counts))
    for k, v in lower_counts.most_common():
        print("   %-12s %5d  %5.1f%%" % (k, v, 100.0 * v / total_pairs))
    print("\n--- instruction flag bits ---")
    for k, v in flags.most_common():
        print("   %s %d" % (k, v))


if __name__ == "__main__":
    main()
