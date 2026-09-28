#!/usr/bin/env python3
"""Summarise an `xperf -a stack -butterfly` HTML report into a readable histogram.

`Amplitude/etw_profile.ps1` produces `<name>.stacks.html`. xperf only emits HTML, and the useful
content is two flat tables buried in ~10 MB of markup:

  TblSE  Functions by Exclusive Hits   - where the CPU actually was
  TblSI  Functions by UniInclusive Hits - what that time is under

Usage:
  python etw_stacks.py <name.stacks.html> [--top N] [--inclusive] [--group] [--match REGEX]

`--group` rolls the exclusive table up by the coarse buckets in GROUPS below, which is the
"VU1 / EE / GS / blocked" split; without it you get one line per function.
`--match` filters to functions whose name matches a regex (e.g. "advanceEeTimers|accountCycles").
"""
import argparse
import html
import re
import sys

ROW = re.compile(
    r"<tr[^>]*>\s*<td>(?P<name>.*?)</td>\s*<td>(?P<excl>\d+)</td>\s*<td>(?P<pct>[\d.]+)%</td>"
    r"\s*<td>(?P<incl>\d+)</td>",
    re.S,
)
TAGS = re.compile(r"<[^>]+>")

# Coarse buckets, first match wins. These are the same roles `tools/prof_hist.py` classifies by,
# expressed against a single frame instead of a whole stack - an exclusive sample IS one frame.
GROUPS = [
    ("VU1 recompiled", r"ovl_[0-9A-Fa-f]|nat_[0-9A-Fa-f]|vun::|VU1RecompAccess|ps2_vu1_programs|"
                       r"ps2_vu1_native"),
    ("VU1 interpreter", r"VU1Interpreter|execUpper|execLower|normalizeOperand|FmacFlags|"
                       r"FmacProduct|FmacExact|commitReadyPipelines|calculatePairReadyCycle|"
                       r"markPairWrites|pipelinesPending|flushPipelines|broadcast"),
    ("EE: memory", r"PS2Memory::|Ps2Fast(Read|Write)|translateAddress|advanceEeTimers|loadScalar|storeScalar"),
    ("EE: scheduler", r"EeScheduler::|checkpointDue|accountCycles"),
    ("EE: dispatch", r"dispatchGuestBranch|hasFunction|lookupFunction|pushDispatchPc|"
                     r"generatedFunctionTableSlot|PS2Runtime::"),
    ("EE: guest code", r"^sub_[0-9A-Fa-f]|^func_[0-9A-Fa-f]|_0x[0-9a-f]+$"),
    ("GIF/VIF", r"GifArbiter|processGIFPacket|submitGifPacket|processVIF|VIF1|Vif1|unpackFast|"
                r"writeRegister"),
    ("GS raster", r"GSCpuBackend|GS::|PixelWrite|SampleTexture|Rasteri|DrawTri|DrawSprite|Blit"),
    ("blocked/OS", r"^ntdll|^KERNELBASE|^kernel32|^ntoskrnl|Zw[A-Z]|Nt[A-Z]|Wait|RtlUser"),
    ("CRT/C++", r"^ucrtbase|^msvcp|^VCRUNTIME|memcpy|memset|std::|operator new"),
]


def bucket(name):
    for label, pattern in GROUPS:
        if re.search(pattern, name):
            return label
    return "other"


def parse(path):
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    tables = {}
    for key in ("TblSE", "TblSI"):
        start = text.find("id='%s'" % key)
        if start < 0:
            continue
        end = text.find("</table>", start)
        rows = []
        for m in ROW.finditer(text[start:end]):
            name = html.unescape(TAGS.sub("", m.group("name"))).strip()
            rows.append((name, int(m.group("excl")), float(m.group("pct")), int(m.group("incl"))))
        tables[key] = rows
    return tables


def butterfly(path, pattern):
    """Callers and callees of every function matching `pattern`, from the TblSN table.

    TblSN lists, per function: the function itself, `***itself***`, its callees (`-->` rows),
    then its callers (`<--` rows). Each row's first number is multi-inclusive hits."""
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    start = text.find("id='TblSN'")
    if start < 0:
        return []
    end = text.find("</table>", start)
    groups, cur = [], None
    for tr in re.finditer(r"<tr[^>]*>(.*?)</tr>", text[start:end], re.S):
        cells = [html.unescape(TAGS.sub("", c)).strip()
                 for c in re.findall(r"<td[^>]*>(.*?)</td>", tr.group(1), re.S)]
        if len(cells) < 2 or not cells[1].isdigit():
            continue
        name, hits = cells[0].replace("\xa0", " ").strip(), int(cells[1])
        if name.startswith("<--"):
            if cur is not None:
                cur["callers"].append((hits, name[3:].strip()))
        elif name.startswith("-->") or name == "***itself***":
            if cur is not None:
                cur["callees"].append((hits, name[3:].strip() if name.startswith("-->") else name))
        else:
            cur = {"name": name, "incl": hits, "callers": [], "callees": []}
            groups.append(cur)
    want = re.compile(pattern)
    return [g for g in groups if want.search(g["name"])]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--inclusive", action="store_true", help="show the uni-inclusive table too")
    ap.add_argument("--group", action="store_true", help="roll exclusive hits up into role buckets")
    ap.add_argument("--match", default=None, help="only functions matching this regex")
    ap.add_argument("--butterfly", default=None, help="callers/callees of functions matching this regex")
    args = ap.parse_args()

    if args.butterfly:
        for g in butterfly(args.path, args.butterfly):
            print("\n%s  (incl %d)" % (g["name"], g["incl"]))
            for hits, name in sorted(g["callers"], reverse=True)[:12]:
                print("    <-- %8d  %s" % (hits, name[:90]))
            for hits, name in sorted(g["callees"], reverse=True)[:16]:
                print("    --> %8d  %s" % (hits, name[:90]))
        return 0

    tables = parse(args.path)
    rows = tables.get("TblSE")
    if not rows:
        print("no 'Functions by Exclusive Hits' table found in %s" % args.path)
        return 1

    total = sum(r[1] for r in rows)
    print("%s\n%d exclusive samples over %d functions" % (args.path, total, len(rows)))

    if args.group:
        buckets = {}
        members = {}
        for name, excl, _pct, _incl in rows:
            label = bucket(name)
            buckets[label] = buckets.get(label, 0) + excl
            members.setdefault(label, []).append((excl, name))
        print("\n--- exclusive time by role ---")
        for label, count in sorted(buckets.items(), key=lambda kv: -kv[1]):
            print("  %-18s %8d  %5.1f%%" % (label, count, 100.0 * count / total))
        print("\n--- top functions within each role ---")
        for label, count in sorted(buckets.items(), key=lambda kv: -kv[1]):
            print("\n  [%s]  %.1f%%" % (label, 100.0 * count / total))
            for excl, name in sorted(members[label], reverse=True)[:8]:
                print("    %-62s %8d  %5.2f%%" % (name[:62], excl, 100.0 * excl / total))
        return 0

    want = re.compile(args.match) if args.match else None
    shown = [r for r in rows if not want or want.search(r[0])]
    if want:
        print("%d matching, %d samples (%.2f%% of the thread)"
              % (len(shown), sum(r[1] for r in shown), 100.0 * sum(r[1] for r in shown) / total))
    print("\n--- exclusive hits ---")
    for name, excl, _pct, incl in shown[: args.top]:
        print("  %-66s %8d  %5.2f%%  (incl %d)" % (name[:66], excl, 100.0 * excl / total, incl))

    if args.inclusive and "TblSI" in tables:
        print("\n--- uni-inclusive hits ---")
        inc = tables["TblSI"]
        for name, _excl, _pct, incl in inc[: args.top]:
            print("  %-66s %8d  %5.2f%%" % (name[:66], incl, 100.0 * incl / total))
    return 0


if __name__ == "__main__":
    sys.exit(main())
