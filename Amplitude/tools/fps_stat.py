#!/usr/bin/env python3
"""Average the frame rate out of a boot log's `[gfx]` census lines.

Each census window is two seconds, so fps = flips / 2. The first windows of a run cover loading and
the movie skip, so a warm-up count is dropped before averaging.

Usage:  python fps_stat.py <log> [warmup-windows]
"""
import re
import sys


def main():
    path = sys.argv[1]
    warmup = int(sys.argv[2]) if len(sys.argv) > 2 else 10
    flips = []
    instr = []
    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if not line.startswith("[gfx] flips="):
                continue
            m = re.search(r"flips=(\d+)", line)
            n = re.search(r"vuinstr=(\d+)", line)
            if m:
                flips.append(int(m.group(1)))
            instr.append(int(n.group(1)) if n else 0)
    settled = flips[warmup:]
    if not settled:
        print("%s: no settled windows (%d total)" % (path, len(flips)))
        return
    fps = [f / 2.0 for f in settled]
    print("%s: %d windows after warm-up, fps mean %.3f  min %.2f  max %.2f"
          % (path, len(fps), sum(fps) / len(fps), min(fps), max(fps)))
    pairs = instr[warmup:]
    if any(pairs):
        perframe = [p / max(f, 1) for p, f in zip(pairs, settled) if f]
        if perframe:
            print("   VU pairs per frame: %.0f" % (sum(perframe) / len(perframe)))


if __name__ == "__main__":
    main()
