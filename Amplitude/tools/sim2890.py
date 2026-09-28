"""Replay program 0x2890's maths on the game's own VIF data, to see where its vertices should land.

Reads the raw VIF1 dump, finds a batch destined for MSCAL 0x2890 (a 9-quadword header at TOPS+0 and
vertex data at TOPS+9), and prints the clip-space and screen positions the VU should produce.
"""
import struct
import sys

path = sys.argv[1]
want_batch = int(sys.argv[2]) if len(sys.argv) > 2 else 0
max_verts = int(sys.argv[3]) if len(sys.argv) > 3 else 12

raw = open(path, 'rb').read()
pos = 0
batches = []
while pos + 4 <= len(raw):
    size = struct.unpack_from('<I', raw, pos)[0]
    pos += 4
    data = raw[pos:pos + size]
    pos += size
    p = 0
    header = None
    verts = None
    while p + 4 <= len(data):
        cmd = struct.unpack_from('<I', data, p)[0]
        p += 4
        op = (cmd >> 24) & 0x7F
        imm = cmd & 0xFFFF
        num = (cmd >> 16) & 0xFF
        if op == 0x14 or op == 0x15:  # MSCAL
            if imm * 8 == 0x2890 and header is not None and verts is not None:
                batches.append((header, verts))
            header = verts = None
            continue
        if op == 0x20:
            p += 4
            continue
        if op in (0x30, 0x31):
            p += 16
            continue
        if op == 0x4A:
            p += (num if num else 256) * 8
            continue
        if op in (0x50, 0x51):
            p += (imm if imm else 65536) * 16
            continue
        if (op & 0x60) == 0x60:
            vn = (op >> 2) & 3
            vl = op & 3
            comps = vn + 1
            bits = {0: 32, 1: 16, 2: 8, 3: 4}[vl]
            bpv = 2 if (vl == 3 and vn == 3) else comps * bits // 8
            n = num if num else 256
            total = (n * bpv + 3) & ~3
            addr = imm & 0x3FF
            if vl == 0 and comps == 4 and addr == 0 and n == 9:
                header = data[p:p + total]
            elif vl == 0 and comps == 4 and addr == 9:
                verts = data[p:p + total]
            p += total
            continue
        # anything else: single word command
    # end of call

print(f"batches for MSCAL 0x2890: {len(batches)}")
if not batches:
    sys.exit(0)
header, verts = batches[min(want_batch, len(batches) - 1)]
H = [struct.unpack_from('<ffff', header, i * 16) for i in range(9)]
names = ['VF28(col x)', 'VF29(col y)', 'VF30(col z)', 'VF31(trans)', 'VF25', 'VF01', 'VF26(scale)', 'VF27(offset)', 'VF24(extrude)']
for n, v in zip(names, H):
    print(f"  {n:14s} {v[0]:12.5g} {v[1]:12.5g} {v[2]:12.5g} {v[3]:12.5g}")

count = struct.unpack_from('<I', verts, 0)[0]
print(f"vertex count word = {count}  (payload quadwords = {len(verts)//16})")

cx, cy, cz, ct = H[0], H[1], H[2], H[3]
scale, offset, extrude = H[6], H[7], H[8]


def clip_flags(v, w):
    f = 0
    aw = abs(w)
    if v[0] > aw: f |= 0x01
    if v[0] < -aw: f |= 0x02
    if v[1] > aw: f |= 0x04
    if v[1] < -aw: f |= 0x08
    if v[2] > aw: f |= 0x10
    if v[2] < -aw: f |= 0x20
    return f


print(f"{'#':>3} {'pos(x,y,z,w)':>44} {'clipA(x/w,y/w)':>22} {'screen A':>20} {'flags':>10}")
shown = 0
i = 1
while i + 1 < len(verts) // 16 and shown < max_verts:
    vf04 = struct.unpack_from('<ffff', verts, i * 16)
    vf03 = struct.unpack_from('<ffff', verts, (i + 1) * 16)
    x, y, z, w = vf03
    acc = [ct[k] + cx[k] * x + cy[k] * y + cz[k] * z for k in range(4)]
    a = [acc[k] - extrude[k] * w for k in range(4)]
    b = [acc[k] + extrude[k] * w for k in range(4)]
    q = 1.0 / a[3] if a[3] != 0 else float('inf')
    sa = [scale[k] * a[k] * q + offset[k] for k in range(2)]
    sb = [scale[k] * b[k] * q + offset[k] for k in range(2)]
    fa = clip_flags(a, a[3])
    fb = clip_flags(b, b[3])
    print(f"{shown:3d} {x:10.4g},{y:10.4g},{z:10.4g},{w:10.4g}  "
          f"{a[0]/a[3] if a[3] else 0:10.3f},{a[1]/a[3] if a[3] else 0:10.3f}  "
          f"({sa[0]:8.1f},{sa[1]:8.1f}) ({sb[0]:8.1f},{sb[1]:8.1f})  0x{fa:02X}/0x{fb:02X}")
    i += 2
    shown += 1
print("visible screen box: x 1728..2368, y 1824..2272")
