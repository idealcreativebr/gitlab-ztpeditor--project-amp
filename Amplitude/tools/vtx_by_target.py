"""Vertex spread per render target.

Amplitude renders small off-screen targets (128x128, XYOFFSET 1984) in the same frame as the
640x448 screen (XYOFFSET 1728/1824), so a frame-wide vertex histogram mixes the two. This splits
the frame by the FRAME/XYOFFSET in effect and reports each target's spread in *screen* pixels.
"""
import struct
import sys
from collections import Counter, defaultdict
from census_lib import load, GSREG, tex0_desc, PRIMTYPE

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1

frame = 0
ofx = ofy = 2048.0
fbp = fbw = None
cur_tex = None
groups = defaultdict(list)
pertex = defaultdict(Counter)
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
        pre = (lo >> 46) & 1
        prim = (lo >> 47) & 0x7FF
        flg = (lo >> 58) & 3
        nreg = ((lo >> 60) & 0xF) or 16
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
            for i in range(nloop * nreg):
                r = regs[i % nreg]
                off = p + i * 16
                if off + 16 > len(data):
                    break
                qlo, qhi = struct.unpack_from('<QQ', data, off)
                if r == 0x0e:
                    name = GSREG.get(qhi & 0xFF)
                    if name in ('XYOFFSET_1', 'XYOFFSET_2'):
                        ofx = (qlo & 0xFFFF) / 16.0
                        ofy = ((qlo >> 32) & 0xFFFF) / 16.0
                    elif name in ('FRAME_1', 'FRAME_2'):
                        fbp = qlo & 0x1FF
                        fbw = (qlo >> 16) & 0x3F
                    elif name in ('TEX0_1', 'TEX0_2'):
                        cur_tex = tex0_desc(qlo)
                elif r in (0x04, 0x05, 0x0c, 0x0d):
                    x = (qlo & 0xFFFF) / 16.0 - ofx
                    y = ((qlo >> 32) & 0xFFFF) / 16.0 - ofy
                    key = (fbp, fbw, ofx, ofy)
                    groups[key].append((x, y))
                    pertex[key][(PRIMTYPE[prim & 7], cur_tex)] += 1
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        else:
            p += nloop * 16


def pct(v, q):
    return v[min(len(v) - 1, int(len(v) * q))]


print(f"{path} frame {want}")
for key, pts in sorted(groups.items(), key=lambda kv: -len(kv[1])):
    fbp_, fbw_, ox, oy = key
    xs = sorted(pt[0] for pt in pts)
    ys = sorted(pt[1] for pt in pts)
    print(f"\n=== target fbp={fbp_} fbw={fbw_} xyoffset=({ox},{oy}): {len(pts)} vertices")
    print(f"    x  min {xs[0]:8.1f}  p10 {pct(xs,0.1):8.1f}  median {pct(xs,0.5):8.1f}  p90 {pct(xs,0.9):8.1f}  max {xs[-1]:8.1f}")
    print(f"    y  min {ys[0]:8.1f}  p10 {pct(ys,0.1):8.1f}  median {pct(ys,0.5):8.1f}  p90 {pct(ys,0.9):8.1f}  max {ys[-1]:8.1f}")
    for (ptype, tex), n in pertex[key].most_common(8):
        print(f"    {n:6d} {ptype:8s} tex[{tex}]")
