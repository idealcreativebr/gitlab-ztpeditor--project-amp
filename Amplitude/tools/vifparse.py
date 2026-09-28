"""Parse a raw VIF1 stream dump ([u32 size][data] records) and list the VIFcodes."""
import struct
import sys
from collections import Counter

path = sys.argv[1]
show = int(sys.argv[2]) if len(sys.argv) > 2 else 60
skip_calls = int(sys.argv[3]) if len(sys.argv) > 3 else 0

NAMES = {0x00: 'NOP', 0x01: 'STCYCL', 0x02: 'OFFSET', 0x03: 'BASE', 0x04: 'ITOP', 0x05: 'STMOD',
         0x06: 'MSKPATH3', 0x07: 'MARK', 0x10: 'FLUSHE', 0x11: 'FLUSH', 0x13: 'FLUSHA',
         0x14: 'MSCAL', 0x15: 'MSCALF', 0x17: 'MSCNT', 0x20: 'STMASK', 0x30: 'STROW', 0x31: 'STCOL',
         0x4A: 'MPG', 0x50: 'DIRECT', 0x51: 'DIRECTHL'}

raw = open(path, 'rb').read()
pos = 0
call = 0
printed = 0
hist = Counter()
while pos + 4 <= len(raw):
    size = struct.unpack_from('<I', raw, pos)[0]
    pos += 4
    data = raw[pos:pos + size]
    pos += size
    call += 1
    p = 0
    lines = []
    while p + 4 <= len(data):
        cmd = struct.unpack_from('<I', data, p)[0]
        p += 4
        op = (cmd >> 24) & 0x7F
        imm = cmd & 0xFFFF
        num = (cmd >> 16) & 0xFF
        if op in NAMES:
            name = NAMES[op]
            hist[name] += 1
            if name in ('STMASK',):
                mask = struct.unpack_from('<I', data, p)[0] if p + 4 <= len(data) else 0
                p += 4
                lines.append(f"STMASK 0x{mask:08X}")
            elif name in ('STROW', 'STCOL'):
                vals = struct.unpack_from('<ffff', data, p) if p + 16 <= len(data) else (0, 0, 0, 0)
                iv = struct.unpack_from('<IIII', data, p) if p + 16 <= len(data) else (0, 0, 0, 0)
                p += 16
                lines.append(f"{name} {vals} / {[hex(v) for v in iv]}")
            elif name == 'MPG':
                n = num if num else 256
                p += n * 8
                lines.append(f"MPG addr={imm*8:#x} n={n}")
            elif name in ('DIRECT', 'DIRECTHL'):
                qw = imm if imm else 65536
                p += qw * 16
                lines.append(f"{name} qwc={qw}")
            elif name in ('MSCAL', 'MSCALF'):
                lines.append(f"{name} pc={imm*8:#x}")
            elif name == 'STCYCL':
                lines.append(f"STCYCL cl={imm & 0xFF} wl={(imm >> 8) & 0xFF}")
            else:
                lines.append(f"{name} imm=0x{imm:X} num={num}")
        elif (op & 0x60) == 0x60:
            vn = (op >> 2) & 3
            vl = op & 3
            m = (op >> 4) & 1
            comps = vn + 1
            bits = {0: 32, 1: 16, 2: 8, 3: 4}[vl]
            if vl == 3 and vn == 3:
                bpv = 2
                fmt = 'V4-5'
            else:
                bpv = comps * bits // 8
                fmt = f"V{comps}-{bits}"
            n = num if num else 256
            total = (n * bpv + 3) & ~3
            hist[f"UNPACK {fmt}{' m' if m else ''}"] += 1
            addr = imm & 0x3FF
            flags = []
            if imm & 0x8000: flags.append('TOPS')
            if imm & 0x4000: flags.append('USN')
            sample = ''
            if fmt in ('V4-32', 'V3-32') and p + bpv * 2 <= len(data):
                v = struct.unpack_from('<' + 'f' * (bpv // 4), data, p)
                sample = ' first=' + ','.join(f"{x:g}" for x in v)
            lines.append(f"UNPACK {fmt}{' m' if m else ''} num={n} addr={addr}{'+' if imm & 0x8000 else ''} {','.join(flags)} bytes={total}{sample}")
            p += total
        else:
            lines.append(f"?? cmd=0x{cmd:08X} op=0x{op:02X}")
            hist[f"?op{op:02X}"] += 1
            break
    if call > skip_calls and printed < show:
        print(f"===== call {call} size={size}")
        for l in lines[:40]:
            print("   ", l)
        printed += 1

print("\n=== histogram over", call, "calls ===")
for k, v in hist.most_common(30):
    print(f"  {v:7d}  {k}")
