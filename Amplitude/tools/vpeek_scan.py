#!/usr/bin/env python3
"""Find step-and-hold fields in a PS2X_VSYNC_PEEK trace.

The user-reported note-track behaviour (AMPLITUDE_RECOMP.md 4 #132) is a scroll that "jumps to the
beginning of the next bar and holds there until the timing catches up". A field that drives it
would show long runs of zero change broken by occasional large jumps, rather than the steady
per-vsync increments of a clock. This prints, per traced column: how often it changes, how big the
jumps are, and how regular the spacing between jumps is.

Usage: vpeek_scan.py <stderr log> [--show <group>:<col> ...]
"""
import re
import sys
import math
import statistics as st

path = sys.argv[1]
show = [a for a in sys.argv[2:] if ":" in a]

rows = []
for line in open(path, "rb").read().decode("utf-8", "ignore").splitlines():
    if not line.startswith("[vpeek] tick="):
        continue
    parts = line.split("|")
    tick = int(parts[0].split("=")[1])
    groups = []
    for g in parts[1:]:
        vals = []
        for tok in g.split():
            try:
                vals.append(float(tok))
            except ValueError:
                vals.append(float("nan"))
        groups.append(vals)
    rows.append((tick, groups))

print("%d samples, ticks %d..%d" % (len(rows), rows[0][0], rows[-1][0]))
ngroups = len(rows[0][1])
for g in range(ngroups):
    ncols = len(rows[0][1][g])
    for c in range(ncols):
        series = [(t, gr[g][c]) for t, gr in rows if g < len(gr) and c < len(gr[g])]
        vals = [v for _, v in series]
        if any(math.isnan(v) for v in vals):
            continue
        # skip pointers/denormal garbage and constants
        if all(abs(v) < 1e-30 for v in vals):
            continue
        deltas = [b - a for a, b in zip(vals, vals[1:])]
        changes = [(series[i + 1][0], d) for i, d in enumerate(deltas) if d != 0.0]
        if not changes:
            continue
        frac_changing = len(changes) / float(len(deltas))
        mags = [abs(d) for _, d in changes]
        # Step-and-hold signature: changes rarely (< 40% of ticks) and not constant-rate.
        tag = ""
        if frac_changing < 0.4 and len(changes) >= 2:
            gaps = [b[0] - a[0] for a, b in zip(changes, changes[1:])]
            tag = "  <-- STEP/HOLD  gaps(mean %.1f, sd %.1f)" % (st.mean(gaps), st.pstdev(gaps)) if gaps else "  <-- STEP/HOLD"
        print("g%d c%-2d  changes on %5.1f%% of ticks  |delta| min %-9.4g med %-9.4g max %-9.4g  range %.5g .. %.5g%s"
              % (g, c, 100 * frac_changing, min(mags), st.median(mags), max(mags), min(vals), max(vals), tag))

for spec in show:
    g, c = (int(x) for x in spec.split(":"))
    print("\n== g%d c%d ==" % (g, c))
    prev = None
    for t, gr in rows:
        v = gr[g][c]
        if prev is None or v != prev:
            print("  tick %d  %.7g%s" % (t, v, "" if prev is None else "   (%+.6g)" % (v - prev)))
        prev = v
