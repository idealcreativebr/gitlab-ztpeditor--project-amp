"""Decode a PSMT8/PSMT4 texture out of a raw GS memory dump and save it as a PNG."""
import struct
import sys
from PIL import Image

blockTable8 = [
    [0, 1, 4, 5, 16, 17, 20, 21],
    [2, 3, 6, 7, 18, 19, 22, 23],
    [8, 9, 12, 13, 24, 25, 28, 29],
    [10, 11, 14, 15, 26, 27, 30, 31],
]
columnTable8 = [
    [0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54],
    [8, 12, 24, 28, 40, 44, 56, 60, 10, 14, 26, 30, 42, 46, 58, 62],
    [33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23],
    [41, 45, 57, 61, 9, 13, 25, 29, 43, 47, 59, 63, 11, 15, 27, 31],
    [96, 100, 112, 116, 64, 68, 80, 84, 98, 102, 114, 118, 66, 70, 82, 86],
    [104, 108, 120, 124, 72, 76, 88, 92, 106, 110, 122, 126, 74, 78, 90, 94],
    [65, 69, 81, 85, 97, 101, 113, 117, 67, 71, 83, 87, 99, 103, 115, 119],
    [73, 77, 89, 93, 105, 109, 121, 125, 75, 79, 91, 95, 107, 111, 123, 127],
    [128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182],
    [136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190],
    [161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151],
    [169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159],
    [224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214],
    [232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222],
    [193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247],
    [201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255],
]


def addr_psmt8(block, width, x, y):
    pages_per_row = max(width >> 1, 1)
    page = (block >> 5) + (y >> 6) * pages_per_row + (x >> 7)
    block_id = (block & 0x1F) + blockTable8[(y >> 4) & 3][(x >> 4) & 7]
    page_offset = (block_id >> 5) << 13
    local_block = block_id & 0x1F
    return (page << 13) + page_offset + local_block * 256 + columnTable8[y & 0xF][x & 0xF]


def clut_rgba(vram, cbp, index):
    # CSM1, PSMCT32 CLUT: 16x16 entries, block-swizzled in 8x2 groups.
    block = (index >> 4) & 0xF
    inner = index & 0xF
    x = (inner & 7) + ((block & 1) * 8)
    y = (inner >> 3) + ((block >> 1) * 2)
    base = cbp * 256
    off = base + (y * 16 + x) * 4
    r, g, b, a = vram[off], vram[off + 1], vram[off + 2], vram[off + 3]
    return (r, g, b, min(255, a * 2))


vram = open(sys.argv[1], 'rb').read()
tbp = int(sys.argv[2])
tbw = int(sys.argv[3])
w = int(sys.argv[4])
h = int(sys.argv[5])
cbp = int(sys.argv[6])
out = sys.argv[7]

img = Image.new('RGBA', (w, h))
px = img.load()
nonzero = 0
for y in range(h):
    for x in range(w):
        a = addr_psmt8(tbp, tbw, x, y)
        idx = vram[a] if a < len(vram) else 0
        if idx:
            nonzero += 1
        px[x, y] = clut_rgba(vram, cbp, idx)
img.save(out)
print(f"wrote {out}; {nonzero}/{w*h} non-zero indices")
