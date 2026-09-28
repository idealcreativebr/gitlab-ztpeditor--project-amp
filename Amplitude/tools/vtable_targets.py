"""Look for code pointers in the ELF's data that are not function starts in `amp_ida.csv`.

A vtable entry that points into the middle of a mapped function is a call our runtime cannot make:
`dispatchGuestBranch` reports a missing target and unwinds (that was fix #30 and #31). Candidates
are ranked by how vtable-like their surroundings are - a run of consecutive words that all point at
code.
"""
import struct
from collections import Counter

elf = r"G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
csv = r"G:\Coding\PS2Recomp\Amplitude\amp_ida.csv"

data = open(elf, 'rb').read()
phoff, = struct.unpack_from('<I', data, 0x1c)
off, vaddr, paddr, filesz = struct.unpack_from('<4I', data, phoff + 4)

starts = {}
ranges = []
for line in open(csv, encoding='utf-8'):
    parts = line.strip().split(',')
    if len(parts) >= 3 and parts[1].startswith('0x'):
        start = int(parts[1], 16)
        end = int(parts[2], 16)
        starts[start] = parts[0]
        ranges.append((start, end, parts[0]))
ranges.sort()

text_lo = min(r[0] for r in ranges)
text_hi = max(r[1] for r in ranges)


def owner(addr):
    lo, hi = 0, len(ranges) - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        s, e, name = ranges[mid]
        if addr < s:
            hi = mid - 1
        elif addr >= e:
            lo = mid + 1
        else:
            return name, s
    return None, None


words = len(data[off:off + filesz]) // 4
vals = struct.unpack_from(f'<{words}I', data, off)
code_like = [i for i, v in enumerate(vals) if text_lo <= v < text_hi]
code_set = set(code_like)

suspect = Counter()
for i in code_like:
    v = vals[i]
    if v in starts or (v & 3):
        continue
    name, start = owner(v)
    if name is None:
        continue
    # vtable-like: at least two of the four neighbouring words also point at code
    neighbours = sum(1 for j in (i - 2, i - 1, i + 1, i + 2) if j in code_set)
    if neighbours >= 2:
        suspect[(v, name, start)] += 1

print(f"{len(code_like)} code-looking words; {len(suspect)} distinct non-start targets in vtable-like runs")
for (target, name, start), n in suspect.most_common(40):
    print(f"  0x{target:06X}  inside {name} (0x{start:06X}, +0x{target - start:X})  referenced {n}x")
