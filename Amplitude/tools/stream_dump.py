"""Linear summary of one frame's GIF stream: one line per packet, for eyeballing two streams side by side."""
import struct, sys
from census_lib import load, GSREG, PRIMTYPE, tex0_desc

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 80
skip = int(sys.argv[4]) if len(sys.argv) > 4 else 0

frame = 0
n = 0
for rec in load(path):
    if rec is None:
        if frame == want:
            break
        frame += 1
        continue
    if frame != want:
        continue
    pid, data = rec
    parts = []
    p = 0
    while p + 16 <= len(data):
        lo, hi = struct.unpack_from('<QQ', data, p)
        p += 16
        nloop = lo & 0x7FFF
        eop = (lo >> 15) & 1
        pre = (lo >> 46) & 1
        prim = (lo >> 47) & 0x7FF
        flg = (lo >> 58) & 3
        nreg = (lo >> 60) & 0xF or 16
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
            if pre:
                parts.append(f"{PRIMTYPE[prim & 7]}[{nloop}x{nreg}]")
            else:
                names = []
                for i in range(nloop * nreg):
                    if regs[i % nreg] == 0x0e and p + i * 16 + 16 <= len(data):
                        v, addr = struct.unpack_from('<QQ', data, p + i * 16)
                        nm = GSREG.get(addr & 0xFF, hex(addr & 0xFF))
                        if nm in ('TEX0_1', 'TEX0_2'):
                            nm += "(" + tex0_desc(v) + ")"
                        names.append(nm)
                parts.append("AD:" + ",".join(names) if names else f"regs[{nloop}x{nreg}]")
            p += nloop * nreg * 16
        elif flg == 1:
            parts.append(f"reglist[{nloop}x{nreg}]")
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            parts.append(f"image[{nloop*16}B]")
            p += nloop * 16
        else:
            parts.append("DISABLE")
            break
    n += 1
    if n <= skip:
        continue
    print(f"{n:4d} path{pid} {len(data):6d}B  " + "  ".join(parts)[:200])
    if n - skip >= limit:
        break
