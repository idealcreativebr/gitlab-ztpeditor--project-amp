#!/usr/bin/env python3
"""Frame rate per 2 s window of the first attract song, by song position (session 17).

game_fps.py averages a whole range; this shows WHERE a run is slow. The first attract song has a
heavy stretch around song ticks 100k-170k (VU1 work per frame ~1.7x the rest, 4 #159) and a
one-frame spike near 215k, so the summary reports those separately.

Usage: song_windows.py <log> [<log> ...] [--list]
"""
import re
import statistics
import sys


def windows(path):
    rows = []
    with open(path, errors="replace") as handle:
        for line in handle:
            m = re.match(r"\[clock\] song=(-?[\d.]+) vsync=(\d+) flips=(\d+)", line)
            if m:
                rows.append((float(m.group(1)), int(m.group(3)) / 2.0))
    start = next((i for i in range(1, len(rows)) if rows[i][0] < 0 <= rows[i - 1][0]), None)
    if start is None:
        return []
    end = next((i for i in range(start + 1, len(rows)) if rows[i][0] < 0 <= rows[i - 1][0]), len(rows))
    return [(s, f) for s, f in rows[start:end] if s >= 0]


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    for path in args:
        w = windows(path)
        if not w:
            print("%s: no attract loop" % path)
            continue
        fps = [f for _, f in w]
        heavy = [f for s, f in w if 100000 <= s <= 170000]
        light = [f for s, f in w if s < 95000]
        print("%-22s windows %2d | min %5.1f median %5.1f max %5.1f | light(<95k) %5.1f | heavy(100-170k) %5.1f min %5.1f"
              % (path, len(w), min(fps), statistics.median(fps), max(fps),
                 statistics.mean(light) if light else 0.0,
                 statistics.mean(heavy) if heavy else 0.0, min(heavy) if heavy else 0.0))
        if "--list" in sys.argv:
            print("   " + " ".join("%d:%.0f" % (s / 1000, f) for s, f in w))


if __name__ == "__main__":
    main()
