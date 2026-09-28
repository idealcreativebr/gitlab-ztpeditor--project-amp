"""Diff the per-texture primitive counts of two GIF streams (one frame each)."""
import sys
from collections import Counter
from census_lib import load, Census

def census_of(path, want):
    frame = 0
    c = Census()
    for rec in load(path):
        if rec is None:
            if frame == want:
                return c
            frame += 1
            c = Census()
            continue
        if frame == want:
            c.add(rec[0], rec[1])
    return c

a = census_of(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 1)
b = census_of(sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 1)

ka = Counter()
kb = Counter()
for (ptype, flags, tex), n in a.prims.items():
    ka[(ptype, flags, tex)] += n
for (ptype, flags, tex), n in b.prims.items():
    kb[(ptype, flags, tex)] += n

only_a = [(k, v) for k, v in ka.items() if k not in kb]
only_b = [(k, v) for k, v in kb.items() if k not in ka]
both_diff = [(k, ka[k], kb[k]) for k in ka if k in kb and ka[k] != kb[k]]

print(f"A = {sys.argv[1]}  ({sum(ka.values())} prim tags)")
print(f"B = {sys.argv[3]}  ({sum(kb.values())} prim tags)")
print(f"\nonly in A ({sum(v for _, v in only_a)} prims):")
for k, v in sorted(only_a, key=lambda kv: -kv[1])[:20]:
    print(f"  {v:5d}  {k[0]:8s} {k[1]}  {k[2]}")
print(f"\nonly in B ({sum(v for _, v in only_b)} prims):")
for k, v in sorted(only_b, key=lambda kv: -kv[1])[:20]:
    print(f"  {v:5d}  {k[0]:8s} {k[1]}  {k[2]}")
print("\ncount differences (A vs B), largest first:")
for k, va, vb in sorted(both_diff, key=lambda t: -abs(t[1] - t[2]))[:12]:
    print(f"  {va:5d} vs {vb:5d}  {k[0]:8s} {k[1]}  {k[2]}")
