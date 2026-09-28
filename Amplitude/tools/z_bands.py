"""Z distribution of the 640-wide screen pass, grouped by texture.

Amplitude gives each render layer its own slice of the z buffer (the arena config has arena_z,
tnlz_z, tnl_z, freq_z and hud_z), so the distinct z ranges in one frame count the layers that
actually drew. Session 6 measured this frame-wide, which mixed the off-screen targets in; this
looks at the screen only and reports the band per texture.
"""
import struct
import sys
from collections import defaultdict

from census_lib import load, GSREG, PRIMTYPE, tex0_desc

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1

frame = 0
fbw = None
tex = None
zs = defaultdict(list)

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
        flg = (lo >> 58) & 3
        nreg = (lo >> 60) & 0xF or 16
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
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
                        fbw = (qlo >> 16) & 0x3F
                elif reg in (4, 5) and pre and (fbw or 0) >= 8:
                    # PACKED XYZ2/XYZF2: X in bits 0-15, Y in 32-47, Z in the upper quadword.
                    zs[tex].append(qhi & 0xFFFFFFFF)
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            p += nloop * 16
        else:
            break

print(f"{path} frame {want}: z per texture on the 640-wide screen")
rows = sorted(zs.items(), key=lambda kv: -len(kv[1]))
for tex_key, values in rows[:20]:
    values.sort()
    lo = values[0]
    hi = values[-1]
    mid = values[len(values) // 2]
    print(f"  {len(values):6d} verts  z {lo:6d}..{hi:6d} (median {mid:6d})  {tex_key}")
