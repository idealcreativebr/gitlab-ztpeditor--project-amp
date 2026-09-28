"""Census of one frame of a PCSX2 GS dump: primitives by type, textures, uploads, register writes."""
import struct, sys, zstandard
from collections import Counter

raw = open(sys.argv[1], 'rb').read()
if sys.argv[1].endswith('.zst'):
    raw = zstandard.ZstdDecompressor().decompress(raw, max_output_size=512 * 1024 * 1024)
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1

base = 8
state_offset = struct.unpack_from('<I', raw, 4)[0]
hdr = struct.unpack_from('<9I', raw, base)
pos = base + state_offset + hdr[1] + 8192

GSREG = {0x00: 'PRIM', 0x01: 'RGBAQ', 0x02: 'ST', 0x03: 'UV', 0x04: 'XYZF2', 0x05: 'XYZ2', 0x06: 'TEX0_1',
         0x07: 'TEX0_2', 0x08: 'CLAMP_1', 0x09: 'CLAMP_2', 0x0a: 'FOG', 0x0c: 'XYZF3', 0x0d: 'XYZ3',
         0x14: 'TEX1_1', 0x15: 'TEX1_2', 0x16: 'TEX2_1', 0x17: 'TEX2_2', 0x18: 'XYOFFSET_1', 0x19: 'XYOFFSET_2',
         0x1a: 'PRMODECONT', 0x1b: 'PRMODE', 0x1c: 'TEXCLUT', 0x22: 'SCANMSK', 0x34: 'MIPTBP1_1', 0x36: 'MIPTBP2_1',
         0x3b: 'TEXA', 0x3d: 'FOGCOL', 0x3f: 'TEXFLUSH', 0x40: 'SCISSOR_1', 0x41: 'SCISSOR_2', 0x42: 'ALPHA_1',
         0x43: 'ALPHA_2', 0x44: 'DIMX', 0x45: 'DTHE', 0x46: 'COLCLAMP', 0x47: 'TEST_1', 0x48: 'TEST_2',
         0x49: 'PABE', 0x4a: 'FBA_1', 0x4b: 'FBA_2', 0x4c: 'FRAME_1', 0x4d: 'FRAME_2', 0x4e: 'ZBUF_1',
         0x4f: 'ZBUF_2', 0x50: 'BITBLTBUF', 0x51: 'TRXPOS', 0x52: 'TRXREG', 0x53: 'TRXDIR', 0x54: 'HWREG',
         0x60: 'SIGNAL', 0x61: 'FINISH', 0x62: 'LABEL'}
PRIMTYPE = {0: 'point', 1: 'line', 2: 'linestrip', 3: 'tri', 4: 'tristrip', 5: 'trifan', 6: 'sprite', 7: 'invalid'}

prims = Counter()
regwrites = Counter()
tex0s = Counter()
uploads = []
vertcount = Counter()
tags = 0
packed = 0
image_bytes = 0
cur_tex = None
pending_blt = {}


def tex0_desc(v):
    tbp0 = v & 0x3FFF
    tbw = (v >> 14) & 0x3F
    psm = (v >> 20) & 0x3F
    tw = (v >> 26) & 0xF
    th = (v >> 30) & 0xF
    cbp = (v >> 37) & 0x3FFF
    cpsm = (v >> 51) & 0xF
    return f"tbp={tbp0} tbw={tbw} psm=0x{psm:02X} {1<<tw}x{1<<th} cbp={cbp} cpsm=0x{cpsm:X}"


def walk(data):
    global tags, packed, image_bytes, cur_tex
    p = 0
    while p + 16 <= len(data):
        lo, hi = struct.unpack_from('<QQ', data, p)
        p += 16
        nloop = lo & 0x7FFF
        pre = (lo >> 46) & 1
        prim = (lo >> 47) & 0x7FF
        flg = (lo >> 58) & 3
        nreg = (lo >> 60) & 0xF or 16
        tags += 1
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if pre:
            ptype = PRIMTYPE[prim & 7]
            prims[(ptype, f"tme={(prim>>4)&1} abe={(prim>>6)&1} fst={(prim>>8)&1}", str(cur_tex))] += 1
            nverts = nloop * sum(1 for r in regs if r in (4, 5, 0x0c, 0x0d))
            vertcount[ptype] += nverts
        if flg == 0:
            packed += nloop * nreg
            for i in range(nloop * nreg):
                reg = regs[i % nreg]
                off = p + i * 16
                if off + 16 > len(data):
                    break
                if reg == 0x0e:
                    v, addr = struct.unpack_from('<QQ', data, off)
                    name = GSREG.get(addr & 0xFF, hex(addr & 0xFF))
                    regwrites[name] += 1
                    if name in ('TEX0_1', 'TEX0_2'):
                        cur_tex = tex0_desc(v)
                        tex0s[cur_tex] += 1
                    elif name == 'BITBLTBUF':
                        pending_blt['dbp'] = (v >> 32) & 0x3FFF
                        pending_blt['dbw'] = (v >> 48) & 0x3F
                        pending_blt['dpsm'] = (v >> 56) & 0x3F
                    elif name == 'TRXREG':
                        pending_blt['w'] = v & 0xFFF
                        pending_blt['h'] = (v >> 32) & 0xFFF
                    elif name == 'TRXDIR':
                        uploads.append(dict(pending_blt))
            p += nloop * nreg * 16
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        elif flg == 2:
            image_bytes += nloop * 16
            p += nloop * 16
        else:
            break


frame = 0
packets = 0
while pos < len(raw):
    kind = raw[pos]
    pos += 1
    if kind == 0:
        pid = raw[pos]
        size = struct.unpack_from('<I', raw, pos + 1)[0]
        pos += 5
        if frame == want:
            walk(raw[pos:pos + size])
            packets += 1
        pos += size
    elif kind == 1:
        pos += 1
        frame += 1
        if frame > want:
            break
    elif kind == 2:
        pos += 4
    elif kind == 3:
        pos += 8192
    else:
        break

print(f"frame {want}: packets={packets} tags={tags} packedRegs={packed} imageBytes={image_bytes}")
print("\nprimitives by (type, flags, texture):")
for (ptype, flags, tex), n in prims.most_common(30):
    print(f"  {n:5d}  {ptype:9s} {flags}  tex[{tex}]")
print("\nvertices by prim type:", dict(vertcount))
print("\nregister writes:", dict(regwrites.most_common(24)))
print("\nuploads:")
for u in uploads:
    print("  ", u)
