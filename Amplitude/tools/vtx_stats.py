"""Vertex position statistics for one frame of a GIF stream.

Screen coordinates are 12.4 fixed point with a 2048 pixel offset, so a 640x448 screen sits in
[2048, 2688) x [2048, 2272) once the 4 fractional bits are dropped. Prints how the frame's vertices
spread over that box, which is what tells a collapsed camera from a correct one.
"""
import struct
import sys
from collections import Counter
from census_lib import load

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1

frame = 0
xs = []
ys = []
zs = []
for rec in load(path):
    if rec is None:
        if frame == want:
            break
        frame += 1
        continue
    if frame != want:
        continue
    pid, data = rec
    p = 0
    while p + 16 <= len(data):
        lo, hi = struct.unpack_from('<QQ', data, p)
        p += 16
        nloop = lo & 0x7FFF
        flg = (lo >> 58) & 3
        nreg = ((lo >> 60) & 0xF) or 16
        if flg == 0:  # PACKED
            regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
            for _ in range(nloop):
                for r in regs:
                    if p + 16 > len(data):
                        break
                    qlo, qhi = struct.unpack_from('<QQ', data, p)
                    p += 16
                    if r in (0x04, 0x05):  # XYZF2 / XYZ2
                        x = (qlo & 0xFFFF) / 16.0
                        y = ((qlo >> 32) & 0xFFFF) / 16.0
                        z = (qhi & 0xFFFFFFFF) if r == 0x05 else ((qhi >> 4) & 0xFFFFFF)
                        xs.append(x)
                        ys.append(y)
                        zs.append(z)
        elif flg == 1:  # REGLIST
            total = nloop * nreg
            p += ((total + 1) // 2) * 16
        else:  # IMAGE / disabled
            p += nloop * 16

if not xs:
    print("no vertices in frame", want)
    raise SystemExit

n = len(xs)
inside = sum(1 for x, y in zip(xs, ys) if 2048.0 <= x < 2688.0 and 2048.0 <= y < 2272.0)
near_centre = sum(1 for x, y in zip(xs, ys) if abs(x - 2368.0) < 32.0 and abs(y - 2160.0) < 32.0)
xs_s = sorted(xs)
ys_s = sorted(ys)


def pct(v, q):
    return v[min(len(v) - 1, int(len(v) * q))]


print(f"{path} frame {want}: {n} vertices")
print(f"  on screen [2048,2688)x[2048,2272): {inside} ({100.0 * inside / n:.1f}%)")
print(f"  within 32 px of the screen centre: {near_centre} ({100.0 * near_centre / n:.1f}%)")
print(f"  x  min {min(xs):9.1f}  p10 {pct(xs_s, 0.1):8.1f}  median {pct(xs_s, 0.5):8.1f}  p90 {pct(xs_s, 0.9):8.1f}  max {max(xs):9.1f}")
print(f"  y  min {min(ys):9.1f}  p10 {pct(ys_s, 0.1):8.1f}  median {pct(ys_s, 0.5):8.1f}  p90 {pct(ys_s, 0.9):8.1f}  max {max(ys):9.1f}")
print(f"  z  min {min(zs)}  median {sorted(zs)[len(zs) // 2]}  max {max(zs)}")
