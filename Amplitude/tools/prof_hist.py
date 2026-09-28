#!/usr/bin/env python3
"""Histogram a `profile_run.ps1` raw dump by thread role, not just by leaf frame.

`profile_run.ps1` prints one leaf line for the guest thread, which is enough when one thread
dominates. After the rasterizer was threaded and VU1 recompiled, the work is spread across the
guest thread and the raster workers, and the interesting question is how the *total* splits. This
walks every `~*k` block in the raw dump, classifies each thread by what is on its stack, and
counts leaf frames per class.

Usage:  python prof_hist.py <name.prof.raw.txt> [--leaves N]
"""
import collections
import re
import sys


def classify(frames):
    """What is this thread doing, judged by its whole stack rather than its innermost frame."""
    text = "\n".join(frames)
    if "RasterWorkerMain" in text:
        return "raster worker"
    if "PS2Runtime::run" in text and "EndDrawing" in text:
        return "main (presentation)"
    if "VU1Interpreter" in text or "ovl_" in text or "VU1RecompAccess" in text:
        return "guest: VU1"
    if "GSCpuBackend" in text or "GS::" in text:
        return "guest: GS"
    if "processVIF1Data" in text or "VIF1" in text:
        return "guest: VIF1"
    if "PS2Runtime" in text or "sub_" in text or "EeScheduler" in text:
        return "guest: EE"
    return "other"


def leaf(frames):
    for frame in frames:
        m = re.search(r"!([A-Za-z_][\w:`'<>,~ ]*?)(\+0x[0-9a-f]+)?\s*(\[|$)", frame)
        if m and "(Inline Function)" not in frame:
            return m.group(1).strip()
    return "?"


def main():
    path = sys.argv[1]
    want_leaves = 20
    if "--leaves" in sys.argv:
        want_leaves = int(sys.argv[sys.argv.index("--leaves") + 1])
    # --stack <regex>: keep only threads whose *whole stack* matches, and histogram their
    # innermost frames. `--stack "VU1Interpreter::run"` is "what is VU1 actually spending its
    # time on", which is a different question from "which thread is busy".
    stack_filter = None
    if "--stack" in sys.argv:
        stack_filter = re.compile(sys.argv[sys.argv.index("--stack") + 1])

    roles = collections.Counter()
    leaves = collections.Counter()
    role_leaves = collections.defaultdict(collections.Counter)
    frames = []
    header = re.compile(r"^[.\s]*\d+\s+Id: [0-9a-f]+\.[0-9a-f]+ ")

    def flush():
        if not frames:
            return
        if stack_filter is not None and not stack_filter.search(chr(10).join(frames)):
            return
        role = classify(frames)
        roles[role] += 1
        name = leaf(frames)
        leaves[name] += 1
        role_leaves[role][name] += 1

    with open(path, "r", errors="replace") as handle:
        for line in handle:
            if header.match(line):
                flush()
                frames.clear()
                continue
            if "!" in line or "ntdll" in line or "KERNELBASE" in line:
                frames.append(line.rstrip())
    flush()

    total = sum(roles.values())
    if total == 0:
        print("no thread samples matched")
        return
    print("%d thread samples%s" % (total, " matching --stack" if stack_filter else ""))
    if stack_filter is not None:
        print("\n--- innermost frames across every matching thread ---")
        for name, count in leaves.most_common(want_leaves):
            print("  %-56s %5d  %5.1f%%" % (name[:56], count, 100.0 * count / total))
    print("\n--- by role ---")
    for role, count in roles.most_common():
        print("  %-22s %5d  %5.1f%%" % (role, count, 100.0 * count / total))
    for role, _ in roles.most_common():
        print("\n--- %s: innermost frames ---" % role)
        sub = role_leaves[role]
        subtotal = sum(sub.values())
        for name, count in sub.most_common(want_leaves):
            print("  %-56s %5d  %5.1f%%" % (name[:56], count, 100.0 * count / subtotal))


if __name__ == "__main__":
    main()
