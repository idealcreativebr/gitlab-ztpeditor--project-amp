"""How many of a frame's vertices land exactly on the projection origin, per primitive batch."""
import struct
import sys
from collections import Counter, defaultdict
from census_lib import load, GSREG, tex0_desc, PRIMTYPE

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
ofx_default = float(sys.argv[3]) if len(sys.argv) > 3 else 1728.0
ofy_default = float(sys.argv[4]) if len(sys.argv) > 4 else 1824.0

frame = 0
ofx, ofy = ofx_default, ofy_default
fbp = None
cur_tex = None
tot = Counter()
org = Counter()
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
                    elif name in ('TEX0_1', 'TEX0_2'):
                        cur_tex = tex0_desc(qlo)
                elif r in (0x04, 0x05, 0x0c, 0x0d):
                    x = (qlo & 0xFFFF) / 16.0 - ofx
                    y = ((qlo >> 32) & 0xFFFF) / 16.0 - ofy
                    key = (fbp, PRIMTYPE[prim & 7], cur_tex)
                    tot[key] += 1
                    # the projection origin is the screen centre: half the 640x448 window
                    if abs(x - 320.0) < 1.0 and abs(y - 224.0) < 1.0:
                        org[key] += 1
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        else:
            p += nloop * 16

print(f"{path} frame {want}: {sum(tot.values())} vertices, {sum(org.values())} on the projection origin "
      f"({100.0 * sum(org.values()) / max(1, sum(tot.values())):.1f}%)")
for key, n in tot.most_common(14):
    fbp_, ptype, tex = key
    print(f"  {org[key]:6d} / {n:6d}  fbp={fbp_} {ptype:8s} tex[{tex}]")
