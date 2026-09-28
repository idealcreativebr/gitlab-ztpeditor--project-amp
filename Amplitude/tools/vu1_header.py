"""Find VU1 batch headers in a raw VIF1 stream and print the matrix and viewport they carry.

`sub_2155B0` builds each header as: the guard-band reciprocals (`0x43C180`), four quadwords of
world->clip matrix, `0x43C340`, then the viewport scale (`320, 224, zscale, ...`) and offset
(`2048, 2048, zoffset, ...`). The offset quadword is the landmark: it always starts (2048, 2048).
Works on our `PS2X_VIF1_DUMP` files and on a PCSX2 ring grab (same [u32 size][data] records).
"""
import struct
import sys

path = sys.argv[1]
limit = int(sys.argv[2]) if len(sys.argv) > 2 else 8

raw = open(path, 'rb').read()
pos = 0
rec = 0
found = 0
while pos + 4 <= len(raw) and found < limit:
    size = struct.unpack_from('<I', raw, pos)[0]
    pos += 4
    data = raw[pos:pos + size]
    pos += size
    rec += 1
    for off in range(0, max(0, len(data) - 16), 4):
        x, y = struct.unpack_from('<ff', data, off)
        if x == 2048.0 and y == 2048.0:
            start = max(0, off - 6 * 16)
            print(f"\n=== record {rec} (size {size}) offset 0x{off:X}")
            for q in range(start, min(len(data) - 15, off + 32), 16):
                v = struct.unpack_from('<4f', data, q)
                tag = ""
                if q == off:
                    tag = "  <- viewport offset"
                elif q == off - 16:
                    tag = "  <- viewport scale"
                print(f"   +0x{q - off:+05X}  {v[0]:14.6g} {v[1]:14.6g} {v[2]:14.6g} {v[3]:14.6g}{tag}")
            found += 1
            break
print(f"\n{rec} records scanned, {found} headers printed")
