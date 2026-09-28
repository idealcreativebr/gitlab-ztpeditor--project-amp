#!/usr/bin/env python3
"""Diff two frame dumps tick for tick (AMPLITUDE_RECOMP.md 4 #137).

The CPU backend is the reference; this scores the GPU backend against it on every tick both runs
dumped. Reports PSNR and the share of pixels differing by more than a threshold, overall and for
the worst frames, and writes a side-by-side (+ amplified difference) image of the worst one.

Usage: frame_diff.py <reference dir> <candidate dir> [--out worst.png] [--from T] [--to T]
"""
import os
import re
import sys
import numpy as np
from PIL import Image

ref_dir, cand_dir = sys.argv[1], sys.argv[2]
out = "frame_diff_worst.png"
lo, hi = 0, 1 << 60
args = sys.argv[3:]
for i, a in enumerate(args):
    if a == "--out":
        out = args[i + 1]
    elif a == "--from":
        lo = int(args[i + 1])
    elif a == "--to":
        hi = int(args[i + 1])


def ticks(d):
    return {int(re.search(r"(\d+)", n).group(1)): n for n in os.listdir(d) if n.endswith(".png")}


r, c = ticks(ref_dir), ticks(cand_dir)
common = sorted(t for t in set(r) & set(c) if lo <= t <= hi)
print("reference %d frames, candidate %d frames, %d common ticks in range" % (len(r), len(c), len(common)))
rows = []
for t in common:
    a = np.asarray(Image.open(os.path.join(ref_dir, r[t])).convert("RGB")).astype(np.int16)
    b = np.asarray(Image.open(os.path.join(cand_dir, c[t])).convert("RGB")).astype(np.int16)
    if a.shape != b.shape:
        rows.append((t, 0.0, 1.0, 255.0))
        continue
    d = np.abs(a - b)
    mse = float((d.astype(np.float64) ** 2).mean())
    psnr = 99.0 if mse == 0 else 10.0 * np.log10(255.0 ** 2 / mse)
    bad = float((d.max(axis=2) > 24).mean())
    rows.append((t, psnr, bad, float(d.mean())))

if not rows:
    sys.exit(0)
ps = np.array([x[1] for x in rows])
bd = np.array([x[2] for x in rows])
print("PSNR   median %.2f dB   p10 %.2f   min %.2f" % (np.median(ps), np.percentile(ps, 10), ps.min()))
print("pixels off by >24   median %.3f%%   p90 %.3f%%   max %.3f%%" % (100 * np.median(bd), 100 * np.percentile(bd, 90), 100 * bd.max()))
worst = sorted(rows, key=lambda x: x[1])[:8]
print("worst ticks (tick: PSNR dB / % pixels off / mean abs):")
for t, p, b_, m in worst:
    print("  %6d: %6.2f dB  %6.3f%%  %.2f" % (t, p, 100 * b_, m))

t = worst[0][0]
a = Image.open(os.path.join(ref_dir, r[t])).convert("RGB")
b = Image.open(os.path.join(cand_dir, c[t])).convert("RGB")
d = np.clip(np.abs(np.asarray(a).astype(np.int16) - np.asarray(b).astype(np.int16)) * 4, 0, 255).astype(np.uint8)
W = Image.new("RGB", (a.width * 3, a.height))
W.paste(a, (0, 0))
W.paste(b, (a.width, 0))
W.paste(Image.fromarray(d), (a.width * 2, 0))
W.save(out)
print("worst tick %d -> %s (reference | candidate | difference x4)" % (t, out))
