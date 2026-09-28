"""Print every A+D write of the named GS registers in a frame."""
import struct, sys
from census_lib import load, GSREG

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
names = set(sys.argv[3].split(',')) if len(sys.argv) > 3 else {'XYOFFSET_1', 'SCISSOR_1', 'FRAME_1', 'TEST_1'}

frame = 0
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
        flg = (lo >> 58) & 3
        nreg = (lo >> 60) & 0xF or 16
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
            for i in range(nloop * nreg):
                if regs[i % nreg] == 0x0e and p + i * 16 + 16 <= len(data):
                    v, addr = struct.unpack_from('<QQ', data, p + i * 16)
                    nm = GSREG.get(addr & 0xFF, hex(addr & 0xFF))
                    if nm in names:
                        if nm == 'XYOFFSET_1':
                            print(f"{nm}: ofx={(v & 0xFFFF)/16.0} ofy={((v >> 32) & 0xFFFF)/16.0}")
                        elif nm == 'SCISSOR_1':
                            print(f"{nm}: x=[{v & 0x7FF},{(v >> 16) & 0x7FF}] y=[{(v >> 32) & 0x7FF},{(v >> 48) & 0x7FF}]")
                        elif nm == 'FRAME_1':
                            print(f"{nm}: fbp={(v & 0x1FF)} fbw={(v >> 16) & 0x3F} psm=0x{(v >> 24) & 0x3F:X} fbmsk=0x{(v >> 32) & 0xFFFFFFFF:08X}")
                        else:
                            print(f"{nm}: 0x{v:016X}")
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            p += nloop * 16
        else:
            break
