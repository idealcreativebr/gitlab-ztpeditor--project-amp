"""Print the vertices of the first N drawing packets of a frame (ST / RGBAQ / XYZF2)."""
import struct, sys
from census_lib import load, PRIMTYPE

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
max_packets = int(sys.argv[3]) if len(sys.argv) > 3 else 3
max_verts = int(sys.argv[4]) if len(sys.argv) > 4 else 6

frame = 0
shown = 0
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
        if flg == 0 and pre and nloop > 0:
            print(f"-- packet {shown} prim={PRIMTYPE[prim & 7]} nloop={nloop} nreg={nreg} regs={regs}")
            count = 0
            for i in range(nloop * nreg):
                reg = regs[i % nreg]
                off = p + i * 16
                if off + 16 > len(data):
                    break
                lo2, hi2 = struct.unpack_from('<QQ', data, off)
                if reg == 2:  # ST
                    s_, t_ = struct.unpack_from('<ff', data, off)
                    print(f"   ST   s={s_:.5f} t={t_:.5f}")
                elif reg == 1:  # RGBAQ
                    r, g, b, a = data[off], data[off + 4], data[off + 8], data[off + 12]
                    q = struct.unpack_from('<f', data, off + 12)[0] if False else 0
                    qv = struct.unpack_from('<f', data, off + 12)[0]
                    print(f"   RGBA r={r} g={g} b={b} a={a} q={qv:.5f}")
                elif reg in (4, 5):  # XYZF2 / XYZ2
                    x = lo2 & 0xFFFF
                    y = (lo2 >> 32) & 0xFFFF
                    z = hi2 & 0xFFFFFF if reg == 4 else (hi2 & 0xFFFFFFFF)
                    f = (hi2 >> 36) & 0xFF
                    print(f"   XYZ  x={x/16.0:.2f} y={y/16.0:.2f} z={z} f={f}")
                    count += 1
                    if count >= max_verts:
                        break
            shown += 1
            if shown >= max_packets:
                sys.exit(0)
        if flg == 0:
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            p += nloop * 16
        else:
            break
