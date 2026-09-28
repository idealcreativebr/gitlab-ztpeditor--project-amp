"""List the primitives that cover a screen point, with the GS state in effect, for both streams."""
import struct
import sys
from census_lib import load, GSREG, PRIMTYPE, tex0_desc

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
px = float(sys.argv[3]) if len(sys.argv) > 3 else 2048.0
py = float(sys.argv[4]) if len(sys.argv) > 4 else 2100.0
limit = int(sys.argv[5]) if len(sys.argv) > 5 else 20

frame = 0
cur_tex = None
cur_alpha = None
cur_test = None
hits = []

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
        nreg = (lo >> 60) & 0xF or 16
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
            verts = []
            colors = []
            for i in range(nloop * nreg):
                reg = regs[i % nreg]
                off = p + i * 16
                if off + 16 > len(data):
                    break
                lo2, hi2 = struct.unpack_from('<QQ', data, off)
                if reg == 0x0e:
                    v, addr = struct.unpack_from('<QQ', data, off)
                    name = GSREG.get(addr & 0xFF, hex(addr & 0xFF))
                    if name in ('TEX0_1', 'TEX0_2'):
                        cur_tex = tex0_desc(v)
                    elif name in ('ALPHA_1', 'ALPHA_2'):
                        cur_alpha = v & 0xFFFFFFFF
                    elif name in ('TEST_1', 'TEST_2'):
                        cur_test = v & 0xFFFFFFFF
                elif reg == 1:
                    colors.append((data[off], data[off + 4], data[off + 8], data[off + 12]))
                elif reg in (4, 5):
                    x = (lo2 & 0xFFFF) / 16.0
                    y = ((lo2 >> 32) & 0xFFFF) / 16.0
                    verts.append((x, y))
            if pre and verts:
                ptype = PRIMTYPE[prim & 7]
                step = 3 if ptype in ('tri',) else (2 if ptype == 'sprite' else 3)
                for i in range(0, len(verts) - step + 1, step):
                    tri = verts[i:i + step]
                    xs = [v[0] for v in tri]
                    ys = [v[1] for v in tri]
                    if min(xs) <= px <= max(xs) and min(ys) <= py <= max(ys):
                        area = (max(xs) - min(xs)) * (max(ys) - min(ys))
                        col = colors[i // 1] if i // 1 < len(colors) else None
                        hits.append((area, ptype, prim, cur_tex, cur_alpha, cur_test, tri, col))
                        break
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            p += nloop * 16
        else:
            break

hits.sort(key=lambda h: -h[0])
print(f"{path} frame {want}: {len(hits)} primitives covering ({px}, {py}); largest first")
for area, ptype, prim, tex, alpha, test, tri, col in hits[:limit]:
    a = alpha or 0
    print(f"  area={area:9.0f} {ptype:7s} tme={(prim>>4)&1} abe={(prim>>6)&1} "
          f"ALPHA=(A={a&3} B={(a>>2)&3} C={(a>>4)&3} D={(a>>6)&3} FIX={(a>>32)&0xFF if alpha else 0}) "
          f"TEST=0x{test or 0:08X} rgba={col} tex[{tex}]")
    print(f"      verts={[(round(x,1), round(y,1)) for x, y in tri]}")
