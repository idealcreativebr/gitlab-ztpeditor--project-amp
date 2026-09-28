"""List the distinct camera header quadwords (guard scale, viewport scale, viewport offset) in a stream.

Works on our PS2X_VIF1_DUMP records and on a raw PCSX2 ring dump (pass --ring), where the 21-quadword
0x31F0 headers are found by their first quadword instead of by walking the chain.
"""
import struct
import sys
from collections import Counter

path = sys.argv[1]
ring = '--ring' in sys.argv

hdrs = []
if ring:
    raw = open(path, 'rb').read()
    for off in range(0, len(raw) - 21 * 16, 16):
        a, b, c, d = struct.unpack_from('<4f', raw, off)
        if abs(a - 0.159375) < 1e-6 and abs(b - 0.111562) < 1e-5 and c == 1.0 and d == 0.0:
            hdrs.append(raw[off:off + 21 * 16])
else:
    raw = open(path, 'rb').read()
    pos = 0
    while pos + 4 <= len(raw):
        size = struct.unpack_from('<I', raw, pos)[0]
        pos += 4
        data = raw[pos:pos + size]
        pos += size
        p = 0
        while p + 4 <= len(data):
            cmd = struct.unpack_from('<I', data, p)[0]
            p += 4
            op = (cmd >> 24) & 0x7F
            imm = cmd & 0xFFFF
            num = (cmd >> 16) & 0xFF
            if op == 0x4A:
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
                if vl == 0 and comps == 4 and (imm & 0x3FF) == 0 and n == 21:
                    hdrs.append(data[p:p + 21 * 16])
                p += total

cams = Counter()
modes = Counter()
for h in hdrs:
    if len(h) < 21 * 16:
        continue
    scale = struct.unpack_from('<4f', h, 6 * 16)
    offset = struct.unpack_from('<4f', h, 7 * 16)
    cams[(scale, offset)] += 1
    modes[struct.unpack_from('<I', h, 13 * 16)[0]] += 1
print(f"{path}: {len(hdrs)} headers")
for (s, o), n in cams.most_common():
    print(f"  {n:5d}x  scale=({s[0]:g}, {s[1]:g}, {s[2]:g}, {s[3]:g})  offset=({o[0]:g}, {o[1]:g}, {o[2]:g}, {o[3]:g})")
print("  lighting sub-program (qw13.x):", dict(modes))
