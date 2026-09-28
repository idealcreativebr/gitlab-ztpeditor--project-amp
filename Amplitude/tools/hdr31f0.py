"""Print the 22-quadword header of a MSCAL 0x31F0 batch from a VIF1 stream dump."""
import struct
import sys

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 0

raw = open(path, 'rb').read()
pos = 0
batches = []
while pos + 4 <= len(raw):
    size = struct.unpack_from('<I', raw, pos)[0]
    pos += 4
    data = raw[pos:pos + size]
    pos += size
    p = 0
    parts = {}
    while p + 4 <= len(data):
        cmd = struct.unpack_from('<I', data, p)[0]
        p += 4
        op = (cmd >> 24) & 0x7F
        imm = cmd & 0xFFFF
        num = (cmd >> 16) & 0xFF
        if op in (0x14, 0x15):
            if imm * 8 == 0x31F0 and parts:
                batches.append(parts)
            parts = {}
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
            if vl == 0 and comps == 4:
                parts[addr] = data[p:p + total]
            p += total
            continue
    # loop
print(f"{path}: MSCAL 0x31F0 batches with V4-32 unpacks: {len(batches)}")
if not batches:
    sys.exit(0)
b = batches[min(want, len(batches) - 1)]
print("  unpack addrs:", sorted(b.keys()))
names = {0: 'VF19', 1: 'VF20(col x)', 2: 'VF21(col y)', 3: 'VF22(col z)', 4: 'VF23(trans)', 5: 'VF13', 6: 'VF14',
         7: 'VF15', 8: 'VF16', 9: 'VF17', 10: 'VF18', 11: 'VF01(giftag)', 12: 'VF09', 13: 'counts',
         14: 'VF25', 15: 'VF26(scale)', 16: 'VF27(offset)', 17: 'VF28', 18: 'VF29', 19: 'VF30', 20: 'VF31', 21: 'count'}
if 0 in b:
    blob = b[0]
    for i in range(min(22, len(blob) // 16)):
        f = struct.unpack_from('<ffff', blob, i * 16)
        u = struct.unpack_from('<IIII', blob, i * 16)
        print(f"  qw{i:2d} {names.get(i,''):14s} {f[0]:13.6g} {f[1]:13.6g} {f[2]:13.6g} {f[3]:13.6g}   "
              f"{u[0]:08X} {u[1]:08X} {u[2]:08X} {u[3]:08X}")
