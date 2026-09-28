"""Shared GIF-packet census: works on a PCSX2 GS dump or on our runtime's raw packet dump."""
import struct
from collections import Counter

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


def load(path):
    """Yield (path_id, packet_bytes) records and None for each vsync/flip."""
    raw = open(path, 'rb').read()
    if path.endswith('.zst'):
        import zstandard
        raw = zstandard.ZstdDecompressor().decompress(raw, max_output_size=512 * 1024 * 1024)
        base = 8
        state_offset = struct.unpack_from('<I', raw, 4)[0]
        hdr = struct.unpack_from('<9I', raw, base)
        pos = base + state_offset + hdr[1] + 8192
    else:
        pos = 0
    while pos < len(raw):
        kind = raw[pos]
        pos += 1
        if kind == 0:
            if pos + 5 > len(raw):
                break
            pid = raw[pos]
            size = struct.unpack_from('<I', raw, pos + 1)[0]
            pos += 5
            yield (pid, raw[pos:pos + size])
            pos += size
        elif kind == 1:
            if path.endswith('.zst'):
                pos += 1
            yield None
        elif kind == 2:
            pos += 4
        elif kind == 3:
            pos += 8192
        else:
            break


def tex0_desc(v):
    tbp0 = v & 0x3FFF
    tbw = (v >> 14) & 0x3F
    psm = (v >> 20) & 0x3F
    tw = (v >> 26) & 0xF
    th = (v >> 30) & 0xF
    cbp = (v >> 37) & 0x3FFF
    cpsm = (v >> 51) & 0xF
    return f"tbp={tbp0} tbw={tbw} psm=0x{psm:02X} {1<<tw}x{1<<th} cbp={cbp} cpsm=0x{cpsm:X}"


class Census:
    def __init__(self):
        self.prims = Counter()
        self.regwrites = Counter()
        self.vertcount = Counter()
        self.uploads = []
        self.paths = Counter()
        self.pathbytes = Counter()
        self.tags = 0
        self.packets = 0
        self.packed = 0
        self.image_bytes = 0
        self.bad_tags = 0
        self.cur_tex = None
        self._blt = {}

    def add(self, pid, data):
        self.packets += 1
        self.paths[pid] += 1
        self.pathbytes[pid] += len(data)
        p = 0
        while p + 16 <= len(data):
            lo, hi = struct.unpack_from('<QQ', data, p)
            p += 16
            nloop = lo & 0x7FFF
            pre = (lo >> 46) & 1
            prim = (lo >> 47) & 0x7FF
            flg = (lo >> 58) & 3
            nreg = (lo >> 60) & 0xF or 16
            self.tags += 1
            regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
            if pre:
                ptype = PRIMTYPE[prim & 7]
                self.prims[(ptype, f"tme={(prim>>4)&1} abe={(prim>>6)&1} fst={(prim>>8)&1}", str(self.cur_tex))] += 1
                self.vertcount[ptype] += nloop * sum(1 for r in regs if r in (4, 5, 0x0c, 0x0d))
            if flg == 0:
                self.packed += nloop * nreg
                for i in range(nloop * nreg):
                    reg = regs[i % nreg]
                    off = p + i * 16
                    if off + 16 > len(data):
                        break
                    if reg == 0x0e:
                        v, addr = struct.unpack_from('<QQ', data, off)
                        name = GSREG.get(addr & 0xFF, hex(addr & 0xFF))
                        self.regwrites[name] += 1
                        if name in ('TEX0_1', 'TEX0_2'):
                            self.cur_tex = tex0_desc(v)
                        elif name == 'BITBLTBUF':
                            self._blt = {'dbp': (v >> 32) & 0x3FFF, 'dbw': (v >> 48) & 0x3F, 'dpsm': (v >> 56) & 0x3F}
                        elif name == 'TRXREG':
                            self._blt['w'] = v & 0xFFF
                            self._blt['h'] = (v >> 32) & 0xFFF
                        elif name == 'TRXDIR':
                            self.uploads.append(dict(self._blt))
                p += nloop * nreg * 16
            elif flg == 1:
                p += ((nloop * nreg + 1) // 2) * 16
            elif flg == 2:
                self.image_bytes += nloop * 16
                p += nloop * 16
            else:
                self.bad_tags += 1
                break

    def report(self, label, top=25):
        print(f"=== {label}: packets={self.packets} tags={self.tags} packedRegs={self.packed} "
              f"imageBytes={self.image_bytes} badTags={self.bad_tags}")
        print("    paths:", {k: (v, self.pathbytes[k]) for k, v in sorted(self.paths.items())})
        print("    verts by prim:", dict(self.vertcount))
        print("    prim tags:", sum(self.prims.values()))
        print("    top prims:")
        for (ptype, flags, tex), n in self.prims.most_common(top):
            print(f"      {n:5d}  {ptype:9s} {flags}  tex[{tex}]")
        print("    register writes:", dict(self.regwrites.most_common(24)))
        if self.uploads:
            agg = Counter((u.get('dbp'), u.get('dbw'), u.get('dpsm'), u.get('w'), u.get('h')) for u in self.uploads)
            print("    uploads:", dict(agg))
