import collections, hashlib, io, os, struct, sys

PAL_ISO = r"G:\Coding\PS2Recomp\Amplitude PAL\Amplitude (Europe) (En,Fr,De,Es,It).iso"
US_DISC = r"G:\Coding\PS2Recomp\Amplitude\disc"
US_ARK = os.path.join(US_DISC, "GEN", "MAIN.ARK")


class Src:
    """A file-like window: a whole file, or a byte range inside the ISO."""
    def __init__(self, f, base):
        self.f, self.base = f, base

    def read_at(self, off, n):
        self.f.seek(self.base + off)
        return self.f.read(n)


def cstr(blob, off):
    end = blob.find(b"\0", off)
    return blob[off:end if end >= 0 else len(blob)].decode("latin1")


def ark_index(src):
    version, num = struct.unpack("<II", src.read_at(0, 8))
    assert version == 2, version
    raw = src.read_at(8, num * 20)
    ntsize = struct.unpack("<I", src.read_at(8 + num * 20, 4))[0]
    blob = src.read_at(12 + num * 20, ntsize)
    nn = struct.unpack("<I", src.read_at(12 + num * 20 + ntsize, 4))[0]
    offs = struct.unpack("<%di" % nn, src.read_at(16 + num * 20 + ntsize, 4 * nn))
    names = [(cstr(blob, o) if o else None) for o in offs]
    out = {}
    for i in range(num):
        off, nid, did, size, zero = struct.unpack_from("<IiiII", raw, i * 20)
        if zero:
            continue
        name = names[nid] if 0 <= nid < len(names) else None
        folder = names[did] if 0 < did < len(names) else ""
        if name:
            out[(folder + "/" + name) if folder else name] = (off, size)
    return out


def md5(src, off, size):
    h = hashlib.md5()
    pos = 0
    while pos < size:
        n = min(1 << 20, size - pos)
        h.update(src.read_at(off + pos, n))
        pos += n
    return h.hexdigest()


