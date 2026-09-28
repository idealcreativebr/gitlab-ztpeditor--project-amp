"""Prototype of the PS2 IPU's IDEC (intra decode + CSC) on an Amplitude .ipu file.

.ipu layout: 'ipum', u32, u16 width, u16 height, u32 frames, then per picture:
  8-bit flags (IDP bits 0-1, DTD bit 2, AS bit 4, IVF bit 5, QST bit 6, MP1 bit 7)
  macroblocks: [modes][6 blocks] ([MBA increment][modes][6 blocks])* until a start code
  32-bit start code (the game FDECs 32 bits past it)
"""
import math
import struct
import sys

from PIL import Image


class Bits:
    def __init__(self, data, pos=0):
        self.d = data
        self.p = pos * 8

    def peek(self, n):
        v = 0
        for i in range(n):
            b = self.p + i
            byte = self.d[b >> 3] if (b >> 3) < len(self.d) else 0
            v = (v << 1) | ((byte >> (7 - (b & 7))) & 1)
        return v

    def get(self, n):
        v = self.peek(n)
        self.p += n
        return v

    def skip(self, n):
        self.p += n


def table(entries):
    """{(length, code): value} from ('bits', value) pairs."""
    t = {}
    for bits, val in entries:
        t[(len(bits), int(bits, 2))] = val
    return t


def lookup(bs, t, maxlen):
    for n in range(1, maxlen + 1):
        v = t.get((n, bs.peek(n)))
        if v is not None:
            bs.skip(n)
            return v
    raise ValueError('bad vlc at bit %d: %s' % (bs.p, bin(bs.peek(maxlen))))


MBA = table([('1', 1), ('011', 2), ('010', 3), ('0011', 4), ('0010', 5), ('00011', 6), ('00010', 7),
             ('0000111', 8), ('0000110', 9), ('00001011', 10), ('00001010', 11), ('00001001', 12),
             ('00001000', 13), ('00000111', 14), ('00000110', 15), ('0000010111', 16), ('0000010110', 17),
             ('0000010101', 18), ('0000010100', 19), ('0000010011', 20), ('0000010010', 21),
             ('00000100011', 22), ('00000100010', 23), ('00000100001', 24), ('00000100000', 25),
             ('00000011111', 26), ('00000011110', 27), ('00000011101', 28), ('00000011100', 29),
             ('00000011011', 30), ('00000011010', 31), ('00000011001', 32), ('00000011000', 33),
             ('00000001000', 'escape'), ('00000001111', 'stuffing')])

DC_LUM = table([('100', 0), ('00', 1), ('01', 2), ('101', 3), ('110', 4), ('1110', 5), ('11110', 6),
                ('111110', 7), ('1111110', 8), ('11111110', 9), ('111111110', 10), ('111111111', 11)])
DC_CHR = table([('00', 0), ('01', 1), ('10', 2), ('110', 3), ('1110', 4), ('11110', 5), ('111110', 6),
                ('1111110', 7), ('11111110', 8), ('111111110', 9), ('1111111110', 10), ('1111111111', 11)])

# Shared tail of B-14/B-15 (codes of 13+ bits), without the sign bit.
TAIL = [
    ('0000000011010', (0, 12)), ('0000000011001', (0, 13)), ('0000000011000', (0, 14)), ('0000000010111', (0, 15)),
    ('0000000010110', (1, 6)), ('0000000010101', (1, 7)), ('0000000010100', (2, 5)), ('0000000010011', (3, 4)),
    ('0000000010010', (5, 3)), ('0000000010001', (9, 2)), ('0000000010000', (10, 2)), ('0000000011111', (22, 1)),
    ('0000000011110', (23, 1)), ('0000000011101', (24, 1)), ('0000000011100', (25, 1)), ('0000000011011', (26, 1)),
    ('00000000011111', (0, 16)), ('00000000011110', (0, 17)), ('00000000011101', (0, 18)), ('00000000011100', (0, 19)),
    ('00000000011011', (0, 20)), ('00000000011010', (0, 21)), ('00000000011001', (0, 22)), ('00000000011000', (0, 23)),
    ('00000000010111', (0, 24)), ('00000000010110', (0, 25)), ('00000000010101', (0, 26)), ('00000000010100', (0, 27)),
    ('00000000010011', (0, 28)), ('00000000010010', (0, 29)), ('00000000010001', (0, 30)), ('00000000010000', (0, 31)),
    ('000000000011000', (0, 32)), ('000000000010111', (0, 33)), ('000000000010110', (0, 34)), ('000000000010101', (0, 35)),
    ('000000000010100', (0, 36)), ('000000000010011', (0, 37)), ('000000000010010', (0, 38)), ('000000000010001', (0, 39)),
    ('000000000010000', (0, 40)), ('000000000011111', (1, 8)), ('000000000011110', (1, 9)), ('000000000011101', (1, 10)),
    ('000000000011100', (1, 11)), ('000000000011011', (1, 12)), ('000000000011010', (1, 13)), ('000000000011001', (1, 14)),
    ('0000000000010011', (1, 15)), ('0000000000010010', (1, 16)), ('0000000000010001', (1, 17)), ('0000000000010000', (1, 18)),
    ('0000000000010100', (6, 3)), ('0000000000011010', (11, 2)), ('0000000000011001', (12, 2)), ('0000000000011000', (13, 2)),
    ('0000000000010111', (14, 2)), ('0000000000010110', (15, 2)), ('0000000000010101', (16, 2)), ('0000000000011111', (27, 1)),
    ('0000000000011110', (28, 1)), ('0000000000011101', (29, 1)), ('0000000000011100', (30, 1)), ('0000000000011011', (31, 1)),
]
# B-14 entries of 12 bits that B-15 shares too.
TWELVE = [
    ('000000011100', (3, 3)), ('000000010010', (4, 3)), ('000000011110', (6, 2)), ('000000010101', (7, 2)),
    ('000000010001', (8, 2)), ('000000011111', (17, 1)), ('000000011010', (18, 1)), ('000000011001', (19, 1)),
    ('000000010111', (20, 1)), ('000000010110', (21, 1)),
]
B14 = table([
    ('10', 'eob'), ('11', (0, 1)), ('011', (1, 1)), ('0100', (0, 2)), ('0101', (2, 1)), ('00101', (0, 3)),
    ('00111', (3, 1)), ('00110', (4, 1)), ('000110', (1, 2)), ('000111', (5, 1)), ('000101', (6, 1)),
    ('000100', (7, 1)), ('0000110', (0, 4)), ('0000100', (2, 2)), ('0000111', (8, 1)), ('0000101', (9, 1)),
    ('000001', 'esc'), ('00100110', (0, 5)), ('00100001', (0, 6)), ('00100101', (1, 3)), ('00100100', (3, 2)),
    ('00100111', (10, 1)), ('00100011', (11, 1)), ('00100010', (12, 1)), ('00100000', (13, 1)),
    ('0000001010', (0, 7)), ('0000001100', (1, 4)), ('0000001011', (2, 3)), ('0000001111', (4, 2)),
    ('0000001001', (5, 2)), ('0000001110', (14, 1)), ('0000001101', (15, 1)), ('0000001000', (16, 1)),
    ('000000011101', (0, 8)), ('000000011000', (0, 9)), ('000000010011', (0, 10)), ('000000010000', (0, 11)),
    ('000000011011', (1, 5)), ('000000010100', (2, 4)),
] + TWELVE + TAIL)
B15 = table([
    ('0110', 'eob'), ('10', (0, 1)), ('010', (1, 1)), ('110', (0, 2)), ('00101', (2, 1)), ('0111', (0, 3)),
    ('00111', (3, 1)), ('000110', (4, 1)), ('00110', (1, 2)), ('000111', (5, 1)), ('0000110', (6, 1)),
    ('0000100', (7, 1)), ('11100', (0, 4)), ('0000111', (2, 2)), ('0000101', (8, 1)), ('1111000', (9, 1)),
    ('000001', 'esc'), ('11101', (0, 5)), ('000101', (0, 6)), ('1111001', (1, 3)), ('00100110', (3, 2)),
    ('1111010', (10, 1)), ('00100001', (11, 1)), ('00100101', (12, 1)), ('00100100', (13, 1)),
    ('000100', (0, 7)), ('00100111', (1, 4)), ('11111100', (2, 3)), ('11111101', (4, 2)),
    ('000000100', (5, 2)), ('000000101', (14, 1)), ('000000111', (15, 1)), ('0000001101', (16, 1)),
    ('1111011', (0, 8)), ('1111100', (0, 9)), ('00100011', (0, 10)), ('00100010', (0, 11)),
    ('00100000', (1, 5)), ('0000001100', (2, 4)),
    ('11111010', (0, 12)), ('11111011', (0, 13)), ('11111110', (0, 14)), ('11111111', (0, 15)),
] + TWELVE + [e for e in TAIL if e[1] not in ((0, 12), (0, 13), (0, 14), (0, 15))])

ZIGZAG = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14,
          21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53,
          60, 61, 54, 47, 55, 62, 63]
ALTERNATE = [0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42,
             50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23,
             31, 38, 46, 54, 62, 39, 47, 55, 63]
NONLINEAR = [0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88,
             96, 104, 112]
DEFAULT_INTRA = [8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22,
                 26, 27, 29, 34, 37, 40, 22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29,
                 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83]   # raster order

COS = [[math.cos((2 * x + 1) * u * math.pi / 16) * (math.sqrt(0.5) if u == 0 else 1.0) for u in range(8)] for x in range(8)]


def idct(block):
    out = [0.0] * 64
    tmp = [0.0] * 64
    for y in range(8):
        for u in range(8):
            tmp[y * 8 + u] = 0.0
    # rows then columns (separable)
    for v in range(8):
        for x in range(8):
            s = 0.0
            for u in range(8):
                c = block[v * 8 + u]
                if c:
                    s += c * COS[x][u]
            tmp[v * 8 + x] = s / 2
    for x in range(8):
        for y in range(8):
            s = 0.0
            for v in range(8):
                s += tmp[v * 8 + x] * COS[y][v]
            out[y * 8 + x] = s / 2
    return [min(255, max(0, int(math.floor(o + 0.5)))) for o in out]


def decode_block(bs, flags, qscale, iq, pred, comp):
    idp = flags & 3
    ivf = (flags >> 5) & 1
    mp1 = (flags >> 7) & 1
    scan = ALTERNATE if (flags >> 4) & 1 else ZIGZAG
    size = lookup(bs, DC_LUM if comp == 0 else DC_CHR, 11)
    diff = 0
    if size:
        v = bs.get(size)
        diff = v if v >= (1 << (size - 1)) else v - (1 << size) + 1
    pred[comp] += diff
    coef = [0] * 64
    coef[0] = pred[comp] * (8 >> idp)
    tab = B15 if ivf else B14
    i = 0
    total = coef[0]
    while True:
        e = lookup(bs, tab, 16)
        if e == 'eob':
            break
        if e == 'esc':
            run = bs.get(6)
            if mp1:
                lv = bs.get(8)
                if lv == 0:
                    lv = bs.get(8)
                elif lv == 128:
                    lv = bs.get(8) - 256
                elif lv > 128:
                    lv -= 256
            else:
                lv = bs.get(12)
                if lv >= 2048:
                    lv -= 4096
        else:
            run, lv = e
            if bs.get(1):
                lv = -lv
        i += run + 1
        if i >= 64:
            raise ValueError('coefficient overflow at bit %d' % bs.p)
        pos = scan[i]
        val = (lv * qscale * iq[pos]) // 16 if lv >= 0 else -((-lv * qscale * iq[pos]) // 16)
        if mp1 and val != 0 and (val & 1) == 0:
            val = val - 1 if val > 0 else val + 1
        val = max(-2048, min(2047, val))
        coef[pos] = val
        total += val
    if not mp1 and (total & 1) == 0:
        coef[63] ^= 1
    return idct(coef)


def csc_rgb(y, cb, cr):
    lum = 0x12a * (y - 16)
    cb -= 128
    cr -= 128
    r = (lum + 0x198 * cr) >> 8
    g = (lum - 0xd0 * cr - 0x64 * cb) >> 8
    b = (lum + 0x204 * cb) >> 8
    return tuple(min(255, max(0, c)) for c in (r, g, b))


def decode_picture(bs, width, height, iq):
    flags = bs.get(8)
    dtd = (flags >> 2) & 1
    qst = (flags >> 6) & 1
    idp = flags & 3
    qscale = 2   # IDEC QSC=1 from the game's command
    pred = [128 << idp] * 3
    mbs = []
    while True:
        mtype = 1 if bs.get(1) else (bs.get(1) and 2)
        if mtype == 0:
            raise ValueError('bad macroblock_type at bit %d' % bs.p)
        field = bs.get(1) if dtd else 0
        if mtype == 2:
            code = bs.get(5)
            qscale = NONLINEAR[code] if qst else code * 2
        blocks = [decode_block(bs, flags, qscale, iq, pred, 0 if k < 4 else k - 3) for k in range(6)]
        mbs.append((blocks, field))
        # macroblock_address_increment, or the end of the picture
        inc = 0
        while True:
            if bs.peek(23) == 0 or bs.peek(11) == 0:
                return flags, mbs
            e = lookup(bs, MBA, 11)
            if e == 'escape':
                inc += 33
                continue
            if e == 'stuffing':
                continue
            inc += e
            break
        if inc > 1:
            pred = [128 << idp] * 3


def picture_image(mbs, width, height):
    img = Image.new('RGB', (width, height))
    px = img.load()
    mbw = width // 16
    for n, (blocks, field) in enumerate(mbs):
        bx, by = (n % mbw) * 16, (n // mbw) * 16
        if by >= height:
            break
        for y in range(16):
            for x in range(16):
                k = (x >> 3) + (2 if (y & 1 if field else y >= 8) else 0)
                ly = (y >> 1) if field else (y & 7)
                yv = blocks[k][ly * 8 + (x & 7)]
                c = (y >> 1) * 8 + (x >> 1)
                px[bx + x, by + y] = csc_rgb(yv, blocks[4][c], blocks[5][c])
    return img


def main():
    data = open(sys.argv[1], 'rb').read()
    frames_wanted = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    out = sys.argv[3] if len(sys.argv) > 3 else 'frame'
    magic, _, width, height, nframes = struct.unpack_from('<4sIHHI', data, 0)
    print(magic, width, height, nframes)
    bs = Bits(data, 16)
    for f in range(frames_wanted):
        start = bs.p
        flags, mbs = decode_picture(bs, width, height, DEFAULT_INTRA)
        code = bs.peek(32)
        print('frame %d: flags=0x%02X mbs=%d bits=%d next32=0x%08X (byte %d, bit %d)' %
              (f, flags, len(mbs), bs.p - start, code, bs.p // 8, bs.p % 8))
        picture_image(mbs, width, height).save('%s_%02d.png' % (out, f))
        # skip to the start code (byte aligned), then past it
        while bs.peek(24) != 1:
            bs.skip(1)
        bs.skip(32)


if __name__ == '__main__':
    main()
