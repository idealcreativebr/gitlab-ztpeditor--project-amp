"""Replay VU1 program 0x31F0's transform on a batch from a VIF1 stream.

The 21-quadword header holds VF19 (guard-band reciprocals), the world->clip matrix in qw1..4 and
the viewport scale/offset in qw6/qw7. Vertex records are 4 quadwords at TOPS+22; slot 0 is the
position. Prints each vertex's clip-space position, screen position and both CLIP results (the
program runs CLIP twice: once on the raw clip coords, once scaled by VF19).
"""
import struct
import sys

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 0
show = int(sys.argv[3]) if len(sys.argv) > 3 else 16


def parse(raw):
    """Yield (header_bytes, {vu_addr: (fmt, count, payload)}) for each MSCAL 0x31F0 batch."""
    pos = 0
    while pos + 4 <= len(raw):
        size = struct.unpack_from('<I', raw, pos)[0]
        pos += 4
        data = raw[pos:pos + size]
        pos += size
        p = 0
        header = None
        parts = []
        cl = wl = 1
        while p + 4 <= len(data):
            cmd = struct.unpack_from('<I', data, p)[0]
            p += 4
            op = (cmd >> 24) & 0x7F
            imm = cmd & 0xFFFF
            num = (cmd >> 16) & 0xFF
            if op in (0x14, 0x15):
                if imm * 8 == 0x31F0 and header is not None:
                    yield header, parts
                header = None
                parts = []
            elif op == 0x01:
                cl = imm & 0xFF
                wl = (imm >> 8) & 0xFF
            elif op == 0x4A:
                p += (num if num else 256) * 8
            elif op in (0x50, 0x51):
                p += (imm if imm else 65536) * 16
            elif op == 0x20:
                p += 4
            elif op in (0x30, 0x31):
                p += 16
            elif (op & 0x60) == 0x60:
                vl = op & 3
                vn = (op >> 2) & 3
                comps = vn + 1
                bits = {0: 32, 1: 16, 2: 8, 3: 4}[vl]
                bpv = 2 if (vl == 3 and vn == 3) else comps * bits // 8
                n = num if num else 256
                total = (n * bpv + 3) & ~3
                addr = imm & 0x3FF
                if vl == 0 and comps == 4 and addr == 0 and n == 21:
                    header = data[p:p + 21 * 16]
                elif vl == 0 and comps == 3:
                    parts.append((addr, cl, wl, n, data[p:p + total]))
                p += total


def clip_flags(x, y, z, w):
    aw = abs(w)
    f = 0
    if x > aw: f |= 0x01
    if x < -aw: f |= 0x02
    if y > aw: f |= 0x04
    if y < -aw: f |= 0x08
    if z > aw: f |= 0x10
    if z < -aw: f |= 0x20
    return f


batches = list(parse(open(path, 'rb').read()))
print(f"{path}: {len(batches)} MSCAL 0x31F0 batches with a 21-qw header")
if not batches:
    raise SystemExit
header, parts = batches[min(want, len(batches) - 1)]
H = [struct.unpack_from('<4f', header, i * 16) for i in range(21)]
guard, colx, coly, colz, trans = H[0], H[1], H[2], H[3], H[4]
scale, offset = H[6], H[7]
print(f"  guard  {guard}\n  colx   {colx}\n  coly   {coly}\n  colz   {colz}\n  trans  {trans}")
print(f"  scale  {scale}\n  offset {offset}")
for addr, cl, wl, n, payload in parts:
    print(f"  V3-32 unpack: addr={addr} cl={cl} wl={wl} num={n} bytes={len(payload)}")

inside = 0
total = 0
for addr, cl, wl, n, payload in parts:
    if addr != 22:
        continue
    for k in range(n):
        if (k % max(1, wl)) != 0:
            continue  # slot 0 of each 4-quadword record
        x, y, z = struct.unpack_from('<3f', payload, k * 12)
        c = [trans[i] + colx[i] * x + coly[i] * y + colz[i] * z for i in range(4)]
        fs = clip_flags(c[0], c[1], c[2], c[3])
        fg = clip_flags(c[0] * guard[0], c[1] * guard[1], c[2] * guard[2], c[3])
        q = 1.0 / c[3] if c[3] else float('inf')
        sx = scale[0] * c[0] * q + offset[0]
        sy = scale[1] * c[1] * q + offset[1]
        total += 1
        if 1728 <= sx < 2368 and 1824 <= sy < 2272:
            inside += 1
        if total <= show:
            print(f"   v{total - 1:3d} model({x:9.3f},{y:9.3f},{z:9.3f})  clip({c[0]:9.3f},{c[1]:9.3f},{c[2]:9.3f},{c[3]:9.3f})"
                  f"  screen({sx:8.1f},{sy:8.1f})  scr=0x{fs:02X} guard=0x{fg:02X}")
print(f"  {inside}/{total} vertices land on screen (x 1728..2368, y 1824..2272)")
