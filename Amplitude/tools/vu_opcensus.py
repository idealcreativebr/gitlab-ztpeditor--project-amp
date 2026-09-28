#!/usr/bin/env python3
"""Opcode census over every `.DVP.overlay`, upper and lower, by mnemonic.

Scopes the native-SIMD emitter (vu_native.py): which instructions it has to implement inline and
which are rare enough to hand to the interpreter.

Usage: python vu_opcensus.py [--elf amp_ee.elf]
"""
import argparse
import collections
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu_emit
import vu_isa
import vudis


def mnemonic(text):
    return text.split()[0] if text.strip() else "?"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--elf", default=os.path.join(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))), "amp_ee.elf"))
    args = parser.parse_args()
    overlays = vu_emit.load_overlays(args.elf)
    upper = collections.Counter()
    lower = collections.Counter()
    for overlay in overlays:
        pairs = vu_isa.decode_image(overlay.blob, overlay.vu_address, 0x3FFF)
        for pc, pair in pairs.items():
            upper[mnemonic(vudis.upper(pair.upper, pc))] += 1
            if pair.i_bit:
                lower["[I]"] += 1
            else:
                lower[mnemonic(vudis.lower(pair.lower, pc))] += 1
    print("upper (%d):" % sum(upper.values()))
    for name, count in upper.most_common():
        print("  %-14s %d" % (name, count))
    print("lower (%d):" % sum(lower.values()))
    for name, count in lower.most_common():
        print("  %-14s %d" % (name, count))


if __name__ == "__main__":
    main()
