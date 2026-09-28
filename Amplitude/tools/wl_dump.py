"""Dump Amplitude's WorldLogic (0x43B020) and the objects it draws from, over PINE.

Session 8: the gameplay draw `sub_1B3E70` iterates the 20-byte entries between wl+140 and wl+144,
and calls the lane/gem draw `sub_1C5F00(*(wl+124))` only when `*(wl+116) & 1`. This prints those
fields from a paused PCSX2 so our runtime's `PS2X_PEEK` output can be compared against them.
"""
import struct
import sys

from pine import Pine

WL = 0x0043B020


def words(block, offset, count):
    return struct.unpack_from("<%dI" % count, block, offset)


def show(label, base, block, count):
    print(f"\n{label} 0x{base:08X}")
    for row in range(0, count, 8):
        values = words(block, row * 4, min(8, count - row))
        print(f"  +{row * 4:3d}  " + " ".join(f"{v:08X}" for v in values))


def main():
    p = Pine()
    print("title:", p.title())

    wl = p.read_block(WL, 256)
    show("WorldLogic", WL, wl, 64)

    mode = words(wl, 56, 1)[0]
    flags = words(wl, 116, 1)[0]
    layers = words(wl, 120, 1)[0]
    lanes = words(wl, 124, 1)[0]
    begin, end = words(wl, 140, 2)
    print(f"\n  mode(+56)      = {mode}")
    print(f"  drawFlags(+116) = 0x{flags:08X}  (bit0 gates the lane draw sub_1C5F00) -> {flags & 1}")
    print(f"  layers(+120)   = 0x{layers:08X}")
    print(f"  lanes(+124)    = 0x{lanes:08X}")
    print(f"  tracks(+140/144)= 0x{begin:08X}..0x{end:08X}  entries={(end - begin) // 20 if end >= begin else -1}")

    if lanes:
        lane = p.read_block(lanes & 0x01FFFFFF, 128)
        show("lane manager", lanes, lane, 32)
        a, b = words(lane, 40, 2)
        c, d = words(lane, 56, 2)
        print(f"  list A(+40/44) = 0x{a:08X}..0x{b:08X}  entries={(b - a) // 4 if b >= a else -1}")
        print(f"  list B(+56/60) = 0x{c:08X}..0x{d:08X}  entries={(d - c) // 4 if d >= c else -1}")

    if begin and end > begin:
        entry = p.read_block(begin & 0x01FFFFFF, 32)
        print("\n  first track entry:", " ".join(f"{v:08X}" for v in words(entry, 0, 5)))


if __name__ == "__main__":
    sys.exit(main())
