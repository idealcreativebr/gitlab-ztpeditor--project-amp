#!/usr/bin/env python3
"""Count the wild ribbon nodes in VU1 input snapshots (PS2X_VU_INDUMP).

The ribbon that produces the user-reported green wash arrives at VU1 with one node pair whose two
rails sit symmetrically about the correct centre but ~1000x too far apart - a degenerate normalize
in the rail expansion (AMPLITUDE_RECOMP.md 4 #133). A node is "wild" when its x leaves the band
every other node sits in.

Usage: wildnodes.py <dir> [<dir> ...]     (each dir holds vupre_<tick>.bin / vuin_<tick>.bin)
"""
import glob
import os
import re
import struct
import sys

# The vertex array found at VIF1 TOP for this object: 29 nodes, stride 4 qwords, from qword 356.
FIRST_QW = 356
STRIDE = 4
COUNT = 29


def wild_nodes(path):
    d = open(path, "rb").read()
    out = []
    for i in range(COUNT):
        q = FIRST_QW + i * STRIDE
        if (q + 1) * 16 > len(d):
            break
        x, y, z, w = struct.unpack_from("<4f", d, q * 16)
        if abs(x) > 1.0:
            out.append((i, round(x, 2)))
    return out


for folder in sys.argv[1:]:
    print("== %s ==" % folder)
    for path in sorted(glob.glob(os.path.join(folder, "vupre_*.bin"))):
        tick = re.search(r"(\d+)", os.path.basename(path)).group(1)
        w = wild_nodes(path)
        print("  tick %s  pre-MSCAL wild nodes: %d  %s" % (tick, len(w), w))
