#!/usr/bin/env python3
"""Summarise several boots of one binary: fps and ns/pair, per boot and across boots.

Session 12 (#102) settled that a single boot is not a measurement here - two boots of an
unchanged binary differ by up to 3.4% on frame rate, which is the same size as most of the
per-step wins being claimed. So the number that means anything is the spread ACROSS boots, not
the spread across census windows within one boot (the latter is up to 20x tighter and makes a
single boot look far more precise than it is).

Usage:  python boot_stat.py <log> [<log> ...] [--warmup N]

fps comes from the `[gfx] flips=` census lines (two-second windows) and ns/pair from the
`[vutime]` lines that `PS2X_VU_TIME=1` emits on the same tick.
"""
import re
import sys


def boot_summary(path, warmup):
    flips = []
    nsper = []
    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if line.startswith("[gfx] flips="):
                m = re.search(r"flips=(\d+)", line)
                if m:
                    flips.append(int(m.group(1)))
            elif line.startswith("[vutime]"):
                m = re.search(r"pairs=(\d+)\s+([0-9.]+)ns/pair", line)
                if m and int(m.group(1)) > 100000:
                    nsper.append(float(m.group(2)))
    fps = [f / 2.0 for f in flips[warmup:]]
    ns = nsper[warmup:]
    return fps, ns


def stats(values):
    if not values:
        return None, None
    mean = sum(values) / len(values)
    if len(values) < 2:
        return mean, 0.0
    var = sum((v - mean) ** 2 for v in values) / (len(values) - 1)
    return mean, var ** 0.5


def main():
    args = [a for a in sys.argv[1:]]
    warmup = 10
    if "--warmup" in args:
        i = args.index("--warmup")
        warmup = int(args[i + 1])
        del args[i:i + 2]

    bootFps = []
    bootNs = []
    for path in args:
        fps, ns = boot_summary(path, warmup)
        fpsMean, fpsSd = stats(fps)
        nsMean, nsSd = stats(ns)
        if fpsMean is None:
            print("%-28s no settled windows" % path)
            continue
        bootFps.append(fpsMean)
        if nsMean is not None:
            bootNs.append(nsMean)
        print("%-28s windows=%3d  fps %.3f (within-boot sd %.3f)  ns/pair %s"
              % (path, len(fps), fpsMean, fpsSd,
                 ("%.2f (sd %.2f)" % (nsMean, nsSd)) if nsMean is not None else "-"))

    if len(bootFps) > 1:
        fm, fs = stats(bootFps)
        print("\nACROSS %d BOOTS: fps %.3f +- %.3f (%.1f%%)" % (len(bootFps), fm, fs, 100.0 * fs / fm))
        if len(bootNs) > 1:
            nm, nsd = stats(bootNs)
            print("                 ns/pair %.2f +- %.2f (%.1f%%)" % (nm, nsd, 100.0 * nsd / nm))


if __name__ == "__main__":
    main()
