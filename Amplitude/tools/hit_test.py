"""Which textures cover a screen pixel, per render target, for one frame.

center_prims.py works in raw GS units and assembles triangles itself, which misses the layouts this
game actually emits. This reuses vtx_by_target.py's parsing: it collects every vertex with the
XYOFFSET in effect, groups them three at a time per primitive tag, and reports the textures whose
triangles contain the point. Use it to ask "what draws the red track here?" of either stream.
"""
import struct
import sys
from collections import Counter

from census_lib import load, GSREG, PRIMTYPE, tex0_desc

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
px = float(sys.argv[3]) if len(sys.argv) > 3 else 320.0
py = float(sys.argv[4]) if len(sys.argv) > 4 else 250.0

frame = 0
ofx = ofy = 2048.0
fbp = fbw = None
tex = None
hits = Counter()
area = {}


def emit(verts, key):
    for i in range(0, len(verts) - 2, 3):
        tri = verts[i:i + 3]
        xs = [v[0] for v in tri]
        ys = [v[1] for v in tri]
        if min(xs) <= px <= max(xs) and min(ys) <= py <= max(ys):
            hits[key] += 1
            box = (max(xs) - min(xs)) * (max(ys) - min(ys))
            area[key] = max(area.get(key, 0.0), box)


for rec in load(path):
    if rec is None:
        if frame == want:
            break
        frame += 1
        continue
    if frame != want:
        continue
    data = rec[1]
    p = 0
    while p + 16 <= len(data):
        lo, hi = struct.unpack_from("<QQ", data, p)
        p += 16
        nloop = lo & 0x7FFF
        pre = (lo >> 46) & 1
        prim = (lo >> 47) & 0x7FF
        flg = (lo >> 58) & 3
        nreg = (lo >> 60) & 0xF or 16
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
            verts = []
            for i in range(nloop * nreg):
                reg = regs[i % nreg]
                off = p + i * 16
                if off + 16 > len(data):
                    break
                qlo, qhi = struct.unpack_from("<QQ", data, off)
                if reg == 0x0E:
                    name = GSREG.get(qhi & 0xFF, hex(qhi & 0xFF))
                    if name in ("TEX0_1", "TEX0_2"):
                        tex = tex0_desc(qlo)
                    elif name == "XYOFFSET_1":
                        ofx = (qlo & 0xFFFF) / 16.0
                        ofy = ((qlo >> 32) & 0xFFFF) / 16.0
                    elif name == "FRAME_1":
                        fbp = qlo & 0x1FF
                        fbw = (qlo >> 16) & 0x3F
                elif reg in (4, 5):
                    verts.append(((qlo & 0xFFFF) / 16.0 - ofx, ((qlo >> 32) & 0xFFFF) / 16.0 - ofy))
            if pre and verts and (fbw or 0) >= 8:  # the 640-wide screen only
                emit(verts, (PRIMTYPE[prim & 7], tex))
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            p += nloop * 16
        else:
            break

print(f"{path} frame {want}: triangles covering screen ({px}, {py}) on the 640-wide target")
for key, count in hits.most_common(15):
    print(f"  {count:5d}  max box {area[key]:8.0f} px^2  {key[0]:8s} {key[1]}")
