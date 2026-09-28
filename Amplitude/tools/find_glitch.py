#!/usr/bin/env python3
"""Find the user-reported "vertex explosion" frames in a frame dump.

The glitch is a bright green wash that covers the upper part of the screen and hides the tunnel
behind it. The tunnel is itself full of green, so "has green pixels" does not separate the two;
what does is that the wash is *flat* - a large connected area of the top of the frame where the
green channel dominates and the local variance collapses, because a stretched additive quad
saturates everything under it.

Prints one line per frame: tick, green-dominant fraction of the top half, and the mean absolute
row-to-row difference inside that region (the flatness measure). Sorted worst-first.
"""
import sys
import os
import re
import numpy as np
from PIL import Image


def score(path):
    img = Image.open(path).convert("RGB")
    a = np.asarray(img).astype(np.int16)
    h, w, _ = a.shape
    top = a[: h // 2]
    r, g, b = top[..., 0], top[..., 1], top[..., 2]
    # Green-dominant AND bright: the wash saturates, the tunnel's green details do not.
    mask = (g > 110) & (g > r + 40) & (g > b + 40)
    frac = float(mask.mean())
    if mask.sum() < 64:
        return frac, 0.0
    # Flatness: inside the mask, how much does the image change row to row? A wash is smooth.
    gf = g.astype(np.float32)
    d = np.abs(np.diff(gf, axis=0))
    m = mask[1:] & mask[:-1]
    flat = float(d[m].mean()) if m.sum() > 0 else 0.0
    return frac, flat


def main():
    folder = sys.argv[1]
    rows = []
    names = [n for n in os.listdir(folder) if n.endswith(".png")]
    for i, name in enumerate(sorted(names)):
        m = re.search(r"(\d+)", name)
        tick = int(m.group(1)) if m else i
        frac, flat = score(os.path.join(folder, name))
        rows.append((frac, flat, tick, name))
        if (i + 1) % 250 == 0:
            print("... %d/%d" % (i + 1, len(names)), file=sys.stderr)
    rows.sort(reverse=True)
    print("greenFrac  flatness  tick  file")
    for frac, flat, tick, name in rows[:40]:
        print("%.4f     %6.2f   %6d  %s" % (frac, flat, tick, name))
    fr = np.array([r[0] for r in rows])
    print("\nfraction: mean=%.4f median=%.4f p99=%.4f max=%.4f over %d frames"
          % (fr.mean(), np.median(fr), np.percentile(fr, 99), fr.max(), len(fr)))


if __name__ == "__main__":
    main()
