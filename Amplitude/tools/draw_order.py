"""Every draw of one frame on the 640-wide screen, in order, with its z range.

pass_seq.py groups a pass by texture and z_bands.py groups the frame by texture; neither shows the
sequence. Amplitude draws the gameplay screen as four layer views one after another
(sub_1B3E70's per-entry loop, with sub_1DED28/sub_1DEDE8/sub_1DEF00 setting the depth range
between them), so a change of z band marks a layer boundary. Consecutive batches sharing a texture
and a z band are merged into one row.
"""
import struct
import sys

from census_lib import load, GSREG, PRIMTYPE, tex0_desc

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
band = int(sys.argv[3]) if len(sys.argv) > 3 else 65536  # z granularity for "same band"

frame = 0
fbw = None
fbp = None
tex = None
rows = []


def add(key, zmin, zmax, count):
    if rows:
        last = rows[-1]
        if last[0] == key and abs(last[1] - zmin) < band:
            rows[-1] = (key, min(last[1], zmin), max(last[2], zmax), last[3] + count)
            return
    rows.append((key, zmin, zmax, count))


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
            zs = []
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
                    elif name == "FRAME_1":
                        fbp = qlo & 0x1FF
                        fbw = (qlo >> 16) & 0x3F
                elif reg in (4, 5):
                    zs.append(qhi & 0xFFFFFFFF)
            if pre and zs and (fbw or 0) >= 8:
                add((PRIMTYPE[prim & 7], tex), min(zs), max(zs), len(zs))
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            p += nloop * 16
        else:
            break

print(f"{path} frame {want}: screen draws in order ({len(rows)} groups)")
previous = None
for key, zmin, zmax, count in rows:
    marker = ""
    if previous is not None and abs(zmin - previous) >= band:
        marker = "  <-- z band change"
    previous = zmin
    print(f"  {count:6d} verts  z {zmin:8d}..{zmax:8d}  {key[0]:8s} {key[1]}{marker}")
