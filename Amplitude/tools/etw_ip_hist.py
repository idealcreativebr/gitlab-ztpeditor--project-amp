#!/usr/bin/env python3
"""Instruction-level histogram of ETW samples inside one function (session 18).

The butterfly export (etw_profile.ps1) stops at function granularity, which says nothing about
WHERE inside a 24k-instruction generated VU overlay the time goes. This reads the raw sample
instruction pointers instead:

  1. `xperf -i <etl> -o <dump> -a dumper` writes every event as text (SampledProfile lines carry
     the thread id and the raw PrgrmCtr; Image/DCStart lines carry each module's base).
  2. Give the function's RVA range (from `dumpbin /disasm` of the obj + the exe's map, or cdb
     `x module!function` minus the module base) and the thread id.

Usage:
  python etw_ip_hist.py DUMP --tid 31004 --module ps2EntryRunner.exe --start 0x1234 --end 0x5678
                        [--bucket 64] [--top 40]
Prints RVA buckets with sample counts, hottest first, plus the total for the range and thread.
"""
import argparse
import collections
import re
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dump")
    ap.add_argument("--tid", type=int, required=True)
    ap.add_argument("--module", default="ps2EntryRunner.exe")
    ap.add_argument("--start", type=lambda s: int(s, 0), default=0)
    ap.add_argument("--end", type=lambda s: int(s, 0), default=1 << 40)
    ap.add_argument("--bucket", type=int, default=64)
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--raw", help="also write every in-range RVA with its count to this file")
    args = ap.parse_args()

    base = None
    size = None
    in_thread = 0
    in_range = 0
    hist = collections.Counter()
    exact = collections.Counter()
    mod = args.module.lower()
    with open(args.dump, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            stripped = line.lstrip()
            if base is None and stripped.startswith("I-DCStart"):
                # I-DCStart, TimeStamp, Process Name ( PID), BaseAddr, EndAddr, Checksum,
                # TimeDateStamp, DefaultBase, "FileName", Relocated, "NT FileName"
                parts = [p.strip() for p in line.split(",")]
                if len(parts) > 8 and parts[8].strip('"').lower().endswith("\\" + mod):
                    base = int(parts[3], 16)
                    size = int(parts[4], 16) - base
                continue
            if not line.lstrip().startswith("SampledProfile"):
                continue
            parts = [p.strip() for p in line.split(",")]
            # SampledProfile, TimeStamp, Process Name ( PID), ThreadID, PrgrmCtr, CPU, ...
            try:
                tid = int(parts[3])
                ip = int(parts[4], 16)
            except (IndexError, ValueError):
                continue
            if tid != args.tid:
                continue
            in_thread += 1
            if base is None:
                continue
            rva = ip - base
            if args.start <= rva < args.end:
                in_range += 1
                hist[(rva - args.start) // args.bucket] += 1
                exact[rva] += 1

    if base is None:
        print("module base not found (no I-DCStart line for %s)" % args.module, file=sys.stderr)
        return 1
    print("module base 0x%X size %s; thread %d samples %d; in range %d (%.1f%%)" % (
        base, hex(size) if size else "?", args.tid, in_thread, in_range,
        100.0 * in_range / in_thread if in_thread else 0.0))
    for bucket, n in hist.most_common(args.top):
        lo = args.start + bucket * args.bucket
        print("  +0x%05X..+0x%05X  rva 0x%X  %6d  %5.2f%%" % (
            bucket * args.bucket, (bucket + 1) * args.bucket, lo, n, 100.0 * n / in_range if in_range else 0.0))
    if args.raw:
        with open(args.raw, "w") as out:
            for rva, n in sorted(exact.items()):
                out.write("0x%X %d\n" % (rva - args.start, n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
