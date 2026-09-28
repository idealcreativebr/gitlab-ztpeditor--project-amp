#!/usr/bin/env python3
"""Compare two frame dumps tick for tick by pixel content (session 16).

frame_diff.py scores a candidate that is expected to be CLOSE (the GPU backend); this is for a
candidate that must be IDENTICAL (the native VU1 overlays against the call-per-instruction ones):
it hashes the decoded pixels of every common tick and lists the ticks that differ.

Usage: frame_md5.py <reference dir> <candidate dir>
"""
import hashlib
import os
import re
import sys

import numpy as np
from PIL import Image


def ticks(d):
    return {int(re.search(r"(\d+)", n).group(1)): n for n in os.listdir(d) if n.endswith(".png")}


def digest(path):
    return hashlib.md5(np.asarray(Image.open(path).convert("RGB")).tobytes()).hexdigest()


def main():
    ref_dir, cand_dir = sys.argv[1], sys.argv[2]
    r, c = ticks(ref_dir), ticks(cand_dir)
    common = sorted(set(r) & set(c))
    differ = []
    for t in common:
        if digest(os.path.join(ref_dir, r[t])) != digest(os.path.join(cand_dir, c[t])):
            differ.append(t)
    print("reference %d frames, candidate %d frames, %d common ticks (%d..%d)"
          % (len(r), len(c), len(common), common[0] if common else -1, common[-1] if common else -1))
    print("identical %d, different %d" % (len(common) - len(differ), len(differ)))
    if differ:
        print("first differing ticks: %s" % ", ".join(str(t) for t in differ[:20]))


if __name__ == "__main__":
    main()
