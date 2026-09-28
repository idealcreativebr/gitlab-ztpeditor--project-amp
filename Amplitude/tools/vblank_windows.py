#!/usr/bin/env python3
"""Late VBlanks per 2 s window, by song position - what a player feels in capped play (session 17).

Needs a run with PS2X_VBLANK_STATS=1 and PS2X_CLOCK_TRACE (game_run.ps1 sets the latter). Each
[vblank] line is paired with the [clock] line before it. Prints a summary of the first attract song
and, with --list, song_kticks:flips/late>2ms,late>8ms,late>17ms/gaps>25ms per window.

Usage: vblank_windows.py <log> [--list]
"""
import re
import sys


def main():
    path = sys.argv[1]
    song = None
    rows = []
    with open(path, errors="replace") as handle:
        for line in handle:
            m = re.match(r"\[clock\] song=(-?[\d.]+) vsync=(\d+) flips=(\d+)", line)
            if m:
                song = (float(m.group(1)), int(m.group(3)))
                continue
            m = re.search(r"\[vblank\] (\d+) in (\d+)ms \| late >2ms=(\d+) >8ms=(\d+) >17ms=(\d+) max=([\d.]+)ms"
                          r" \| gaps <8ms=(\d+) >25ms=(\d+) max=([\d.]+)ms", line)
            if m and song:
                rows.append((song[0], song[1], int(m.group(3)), int(m.group(4)), int(m.group(5)),
                             float(m.group(6)), int(m.group(8)), float(m.group(9))))
    start = next((i for i in range(1, len(rows)) if rows[i][0] < 0 <= rows[i - 1][0]), 0)
    end = next((i for i in range(start + 1, len(rows)) if rows[i][0] < 0 <= rows[i - 1][0]), len(rows))
    song_rows = [r for r in rows[start:end] if r[0] >= 0]
    if not song_rows:
        print("no windows")
        return
    print("%s: %d windows | flips<119: %d | late>2ms %d  >8ms %d  >17ms %d | gaps>25ms %d | worst late %.1f ms, worst gap %.1f ms"
          % (path, len(song_rows), sum(1 for r in song_rows if r[1] < 119), sum(r[2] for r in song_rows),
             sum(r[3] for r in song_rows), sum(r[4] for r in song_rows), sum(r[6] for r in song_rows),
             max(r[5] for r in song_rows), max(r[7] for r in song_rows)))
    if "--list" in sys.argv:
        print("   " + " ".join("%d:%d/%d,%d,%d/%d" % (r[0] / 1000, r[1], r[2], r[3], r[4], r[6]) for r in song_rows))


if __name__ == "__main__":
    main()
