#!/usr/bin/env python3
"""Inspect a VU1 data-memory snapshot taken at an XGKICK (PS2X_VU_INDUMP).

The question it exists to answer: when the ribbon head explodes, is VU1's INPUT already wrong, or
does VU1 turn good input into bad output? So it looks for values that cannot be legitimate input -
NaN, Inf, and magnitudes far outside a scene whose coordinates are a few hundred units.

Usage: vumem.py <vuin.bin> [--all]
"""
import struct
import sys
import math

path = sys.argv[1]
show_all = "--all" in sys.argv
data = open(path, "rb").read()
nq = len(data) // 16

wild = []
nan = 0
inf = 0
big = 0
for q in range(nq):
    f = struct.unpack_from("<4f", data, q * 16)
    for lane, v in enumerate(f):
        if math.isnan(v):
            nan += 1
            wild.append((q, lane, v, "nan"))
        elif math.isinf(v):
            inf += 1
            wild.append((q, lane, v, "inf"))
        elif abs(v) > 1.0e6:
            big += 1
            wild.append((q, lane, v, "big"))

print("%s: %d qwords" % (path, nq))
print("wild floats: nan=%d inf=%d |v|>1e6=%d" % (nan, inf, big))
for q, lane, v, kind in wild[:40]:
    print("  qw %4d lane %d  %s  %r" % (q, lane, kind, v))

# Where do plausible vertex-like values live? Print the magnitude profile per 64-qword page so the
# vertex region can be found without knowing the microcode's layout.
print("\nper-64-qword page: max |float| (ignoring nan/inf)")
for page in range(0, nq, 64):
    mx = 0.0
    for q in range(page, min(page + 64, nq)):
        for v in struct.unpack_from("<4f", data, q * 16):
            if not math.isnan(v) and not math.isinf(v) and abs(v) > mx:
                mx = abs(v)
    print("  qw %4d-%4d  max=%.6g" % (page, min(page + 63, nq - 1), mx))

if show_all:
    print("\nfull dump")
    for q in range(nq):
        f = struct.unpack_from("<4f", data, q * 16)
        u = struct.unpack_from("<4I", data, q * 16)
        print("  qw %4d  %12.5g %12.5g %12.5g %12.5g   %08X %08X %08X %08X"
              % (f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]) if False else
              "  qw %4d  %12.5g %12.5g %12.5g %12.5g   %08X %08X %08X %08X"
              % (q, f[0], f[1], f[2], f[3], u[0], u[1], u[2], u[3]))
