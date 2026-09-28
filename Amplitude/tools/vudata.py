"""Print VU1 data memory as quadwords: floats and the integer view."""
import struct, sys

path = sys.argv[1]
start = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
count = int(sys.argv[3]) if len(sys.argv) > 3 else 32
data = open(path, 'rb').read()
for i in range(start, start + count):
    off = i * 16
    if off + 16 > len(data):
        break
    f = struct.unpack_from('<ffff', data, off)
    u = struct.unpack_from('<IIII', data, off)
    print(f"{i:4d} {f[0]:12.5g} {f[1]:12.5g} {f[2]:12.5g} {f[3]:12.5g}   "
          f"{u[0]:08X} {u[1]:08X} {u[2]:08X} {u[3]:08X}")
