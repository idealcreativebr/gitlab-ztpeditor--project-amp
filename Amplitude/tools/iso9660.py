"""Minimal ISO9660 reader: list files, read a file's bytes (for PS2 DVD images)."""
import struct

SECTOR = 2048


class Iso:
    def __init__(self, path):
        self.f = open(path, "rb")
        pvd = self.read_sectors(16, 1)
        assert pvd[1:6] == b"CD001", "not ISO9660"
        self.root = self._rec(pvd, 156)
        self.volume_id = pvd[40:72].decode("ascii", "replace").strip()

    def read_sectors(self, lba, count):
        self.f.seek(lba * SECTOR)
        return self.f.read(count * SECTOR)

    def read(self, lba, size, offset=0, length=None):
        self.f.seek(lba * SECTOR + offset)
        return self.f.read(size - offset if length is None else length)

    @staticmethod
    def _rec(buf, off):
        ln = buf[off]
        lba = struct.unpack_from("<I", buf, off + 2)[0]
        size = struct.unpack_from("<I", buf, off + 10)[0]
        flags = buf[off + 25]
        nlen = buf[off + 32]
        name = buf[off + 33: off + 33 + nlen].decode("latin1")
        return {"len": ln, "lba": lba, "size": size, "dir": bool(flags & 2), "name": name}

    def listdir(self, rec):
        data = self.read(rec["lba"], rec["size"])
        out, off = [], 0
        while off < len(data):
            ln = data[off]
            if ln == 0:
                off = (off // SECTOR + 1) * SECTOR
                continue
            r = self._rec(data, off)
            if r["name"] not in ("\x00", "\x01"):
                r["name"] = r["name"].split(";")[0]
                out.append(r)
            off += ln
        return out

    def walk(self, rec=None, prefix=""):
        rec = rec or self.root
        for r in self.listdir(rec):
            path = prefix + r["name"]
            if r["dir"]:
                yield path + "/", r
                yield from self.walk(r, path + "/")
            else:
                yield path, r

    def find(self, path):
        for p, r in self.walk():
            if p.upper() == path.upper():
                return r
        return None

    def read_file(self, path):
        r = self.find(path)
        return self.read(r["lba"], r["size"])
