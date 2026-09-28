#!/usr/bin/env python3
"""Gameplay frame rate over a fixed range of the attract song (session 16, with game_run.ps1).

The attract stage is deterministic per vsync tick, but frame cost varies with the scene, and a
faster build reaches later (heavier or lighter) parts of the song in the same wall time. So every
run is scored over the SAME song ticks: the census windows after the attract song restarts (the
[clock] trace drops from the front-end song back to a negative pre-roll) whose song position lies in
[lo, hi]. fps = flips / (2 s x windows).

Usage: game_fps.py <log> [<log> ...] [--lo 0] [--hi 100000]
"""
import re
import statistics
import sys


def score(path, lo, hi):
    songs = []
    flips = []
    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if not line.startswith("[clock] song="):
                continue
            m = re.match(r"\[clock\] song=(-?[\d.]+) vsync=(\d+) flips=(\d+)", line)
            if m:
                songs.append(float(m.group(1)))
                flips.append(int(m.group(3)))
    # The attract song starts where the position drops below zero (its pre-roll). Score that loop
    # ONLY: a long or fast run reaches the next restart, and mixing loops makes run lengths matter.
    start = next((i for i in range(1, len(songs)) if songs[i] < 0 <= songs[i - 1]), None)
    if start is None:
        return None
    end = next((i for i in range(start + 1, len(songs)) if songs[i] < 0 <= songs[i - 1]), len(songs))
    picked = [f for s, f in zip(songs[start:end], flips[start:end]) if lo <= s <= hi]
    if not picked:
        return None
    return sum(picked) / (2.0 * len(picked)), len(picked)


def main():
    args = sys.argv[1:]
    lo, hi = 0.0, 100000.0
    logs = []
    i = 0
    while i < len(args):
        if args[i] == "--lo":
            lo = float(args[i + 1])
            i += 2
        elif args[i] == "--hi":
            hi = float(args[i + 1])
            i += 2
        else:
            logs.append(args[i])
            i += 1
    values = []
    for path in logs:
        result = score(path, lo, hi)
        if result is None:
            print("%s: no attract windows in [%g, %g]" % (path, lo, hi))
            continue
        fps, n = result
        values.append(fps)
        print("%s: %.2f fps over %d windows (song %g..%g)" % (path, fps, n, lo, hi))
    if len(values) > 1:
        print("mean %.2f +- %.2f fps over %d runs" % (statistics.mean(values), statistics.stdev(values), len(values)))


if __name__ == "__main__":
    main()
