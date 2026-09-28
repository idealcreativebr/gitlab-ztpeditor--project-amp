"""Replay program 0x2D40's maths on the game's own VIF data (header 8 qw, count, 2 qw per vertex)."""
import struct
import sys

path = sys.argv[1]
want_batch = int(sys.argv[2]) if len(sys.argv) > 2 else 0
max_verts = int(sys.argv[3]) if len(sys.argv) > 3 else 10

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
        if op in (0x14, 0x15):
            if imm * 8 == 0x2D40 and header is not None and verts is not None:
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
            if addr == 0 and n == 8:
                header = data[p:p + total]
            elif addr == 8:
                verts = data[p:p + total]
            p += total
            continue
print(f"batches for MSCAL 0x2D40: {len(batches)}")
if not batches:
    sys.exit(0)
header, verts = batches[min(want_batch, len(batches) - 1)]
H = [struct.unpack_from('<ffff', header, i * 16) for i in range(8)]
names = ['VF28(col x)', 'VF29(col y)', 'VF30(col z)', 'VF31(trans)', 'VF01(giftag)', 'VF26(scale)', 'VF27(offset)', 'VF25']
for n, v in zip(names, H):
    print(f"  {n:14s} {v[0]:12.5g} {v[1]:12.5g} {v[2]:12.5g} {v[3]:12.5g}")
count = struct.unpack_from('<I', verts, 0)[0]
print(f"count word = {count} (payload quadwords = {len(verts)//16})")

cx, cy, cz, ct = H[0], H[1], H[2], H[3]
scale, offset = H[5], H[6]
inside = 0
total = 0
print(f"{'#':>3} {'pos':>34} {'x/w':>9} {'y/w':>9} {'screen':>22}")
i = 1
shown = 0
while i + 1 < len(verts) // 16:
    vf04 = struct.unpack_from('<ffff', verts, i * 16)
    x, y, z, w = vf04
    acc = [ct[k] + cx[k] * x + cy[k] * y + cz[k] * z for k in range(4)]
    if acc[3] == 0:
        i += 2
        continue
    q = 1.0 / acc[3]
    sx = scale[0] * acc[0] * q + offset[0]
    sy = scale[1] * acc[1] * q + offset[1]
    total += 1
    if 1728 <= sx <= 2368 and 1824 <= sy <= 2272:
        inside += 1
    if shown < max_verts:
        print(f"{shown:3d} {x:10.4g},{y:10.4g},{z:10.4g}  {acc[0]*q:9.3f} {acc[1]*q:9.3f}  ({sx:9.1f},{sy:9.1f})")
        shown += 1
    i += 2
print(f"vertices on screen: {inside}/{total}   (visible box x 1728..2368, y 1824..2272)")
