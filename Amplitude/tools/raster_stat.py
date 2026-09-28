#!/usr/bin/env python3
"""Summarise the per-window `[raster]` lines of one or more boots.

Session 13 added these counters so that "the guest is blocked" could be split into the four
things it might be, which a sampling profile structurally cannot do - a raster-pool wait, a
GS-mutex wait and a scheduler idle are all ZwWaitForAlertByThreadId at the innermost frame
(AMPLITUDE_RECOMP.md 4 #91).

Usage:  python raster_stat.py <log> [<log> ...] [--tail N]

Only the last N windows are used (default 12), because the early windows of a boot cover the
logo, the movie and the menus, which are different scenes with different pools of work.
"""
import re
import sys

FIELDS = ("window", "poolWaitMs", "bandMaxMs", "bandMeanMs", "bandMinMs", "handshakeMs",
          "bandImbalance", "pixelImbalance", "submitBlockMs", "externalHoldMs")
COUNTS = ("submits", "submitBlocked", "externalHolds")


def parse(path, tail):
    windows = []
    flips = []
    for line in open(path, "r", errors="replace"):
        if line.startswith("[gfx] flips="):
            m = re.search(r"flips=(\d+)", line)
            if m:
                flips.append(int(m.group(1)))
        elif line.startswith("[raster]"):
            row = {}
            for key in FIELDS + COUNTS:
                m = re.search(re.escape(key) + r"=([0-9.]+)", line)
                row[key] = float(m.group(1)) if m else 0.0
            m = re.search(r"parallel=(\d+)/(\d+)prims", line)
            row["parallelFlushes"] = float(m.group(1)) if m else 0.0
            row["parallelPrims"] = float(m.group(2)) if m else 0.0
            windows.append(row)
    return windows[-tail:], flips[-tail:]


def main():
    args = list(sys.argv[1:])
    tail = 12
    if "--tail" in args:
        i = args.index("--tail")
        tail = int(args[i + 1])
        del args[i:i + 2]

    print("%-16s %6s %8s %9s %9s %9s %8s %7s %8s %9s" %
          ("log", "fps", "frame_ms", "poolWait%", "bandMax%", "handshk%", "mutex%",
           "pixImb", "flush/fr", "prims/fr"))
    for path in args:
        windows, flips = parse(path, tail)
        if not windows:
            print("%-16s no [raster] windows" % path)
            continue
        n = len(windows)
        total = sum(w["window"] for w in windows)
        frames = sum(flips) if flips else 0
        fps = (frames / (total / 1000.0)) if total else 0.0
        frameMs = (total / frames) if frames else 0.0
        share = lambda key: 100.0 * sum(w[key] for w in windows) / total
        print("%-16s %6.2f %8.1f %9.1f %9.1f %9.2f %8.2f %7.2f %8.1f %9.0f" %
              (path.replace(".log", ""), fps, frameMs,
               share("poolWaitMs"), share("bandMaxMs"), share("handshakeMs"),
               share("submitBlockMs"),
               sum(w["pixelImbalance"] for w in windows) / n,
               (sum(w["parallelFlushes"] for w in windows) / frames) if frames else 0.0,
               (sum(w["parallelPrims"] for w in windows) / frames) if frames else 0.0))


if __name__ == "__main__":
    main()
