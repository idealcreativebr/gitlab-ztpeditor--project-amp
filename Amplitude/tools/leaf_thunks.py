"""Find the three-instruction leaves (lui / jr $ra / lw) the game reaches only through vtables.

Fixes #30 and #31 were both this shape: a class-name accessor that sits inside another function in
the IDA map, so it is never registered and the indirect call to it is dropped. Lists every such
leaf in the ELF and says whether `amp_ida.csv` starts a function there.
"""
import struct
import sys

elf = r"G:\Coding\PS2Recomp\Amplitude\disc\SCUS_972.58"
csv = r"G:\Coding\PS2Recomp\Amplitude\amp_ida.csv"

data = open(elf, 'rb').read()
phoff, = struct.unpack_from('<I', data, 0x1c)
off, vaddr, filesz = struct.unpack_from('<III', data, phoff + 4)[0], 0, 0
off, vaddr, paddr, filesz = struct.unpack_from('<4I', data, phoff + 4)
base_off, base_va, size = off, vaddr, filesz

starts = set()
for line in open(csv, encoding='utf-8'):
    parts = line.strip().split(',')
    if len(parts) >= 2 and parts[1].startswith('0x'):
        starts.add(int(parts[1], 16))

found = []
for i in range(0, size - 12, 4):
    w0, w1, w2 = struct.unpack_from('<3I', data, base_off + i)
    if w1 != 0x03E00008:            # jr $ra
        continue
    if (w0 >> 26) != 0x0F:          # lui
        continue
    if (w2 >> 26) != 0x23:          # lw
        continue
    lui_rt = (w0 >> 16) & 0x1F
    lw_base = (w2 >> 21) & 0x1F
    lw_rt = (w2 >> 16) & 0x1F
    if lui_rt != lw_base or lw_rt != 2:   # must load into $v0 from the lui'd register
        continue
    va = base_va + i
    target = ((w0 & 0xFFFF) << 16) + struct.unpack('<h', struct.pack('<H', w2 & 0xFFFF))[0]
    found.append((va, target, va in starts))

missing = [f for f in found if not f[2]]
print(f"{len(found)} lui/jr/lw leaves, {len(missing)} not a function start in amp_ida.csv")
for va, target, _ in missing:
    print(f"  0x{va:06X}  returns *0x{target:06X}")
