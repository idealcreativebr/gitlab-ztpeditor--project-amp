"""Name the instruction at each guest PC of a `[fpu-census]` block (session 19).

Usage: census_pcs.py <elf> <census .log>   - takes the LAST `[fpu-census] ...:` block of the log,
merges rows by (pc, kind), and prints the instruction word, its COP1/COP2 class and the counts.
"""
import re
import struct
import sys
from collections import defaultdict

sys.path.insert(0, __file__.rsplit("\\", 1)[0].rsplit("/", 1)[0])
from fpu_census import R5900_S  # noqa: E402
from poll_loops import load_elf  # noqa: E402


def word_at(segs, pc):
    for base, blob in segs:
        if base <= pc < base + len(blob):
            return struct.unpack_from("<I", blob, pc - base)[0]
    return None


def name(w):
    op = w >> 26
    if op == 0x11:
        fmt, ft, fs, fd, fn = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
        if fmt == 0x10:
            return f"COP1 {R5900_S.get(fn, f'fn{fn:02X}')} f{fd}, f{fs}, f{ft}"
        if fmt == 0x14:
            return f"COP1 CVT.S.W f{fd}, f{fs}"
        return f"COP1 fmt{fmt:02X}"
    if op == 0x12:
        return f"COP2 0x{w & 0x03FFFFFF:07X}"
    if op == 0x31:
        return "LWC1"
    return f"op{op:02X}"


def main():
    segs = load_elf(sys.argv[1])
    lines = open(sys.argv[2], encoding="utf-8", errors="replace").read().splitlines()
    starts = [i for i, l in enumerate(lines) if re.match(r"\[fpu-census\] \S.*: \d+ host", l)]
    rows = defaultdict(int)
    for l in lines[starts[-1] + 1:]:
        m = re.match(r"\[fpu-census\]\s+pc=0x([0-9A-F]+) (\S+)\s+rva=0x[0-9A-F]+ count=(\d+)", l)
        if not m:
            break
        rows[(int(m.group(1), 16), m.group(2))] += int(m.group(3))
    for (pc, kind), n in sorted(rows.items(), key=lambda kv: -kv[1]):
        w = word_at(segs, pc)
        print(f"0x{pc:06X} {kind:22s} {n:8d}  {name(w) if w is not None else '?'}")


if __name__ == "__main__":
    main()
