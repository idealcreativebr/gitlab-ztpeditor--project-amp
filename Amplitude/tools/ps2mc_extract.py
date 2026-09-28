"""Read a raw PS2 memory card image (.mcd/.ps2/.bin, 8 MB, with or without ECC) - session 19.

Usage: ps2mc_extract.py <card image> [--extract <dir name> <out dir>]
Lists every directory and file (size, modified time); --extract copies one top-level save
directory (e.g. BASCUS-97258freqs) to <out dir>, file by file, preserving names.

The format (the Sony "PS2 Memory Card Format 1.2.0.0" superblock, the indirect FAT, 512-byte
directory entries) is the same one PCSX2 and mymc read.
"""
import os
import struct
import sys


class Card:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        sb = self.data
        if not sb.startswith(b"Sony PS2 Memory Card Format "):
            raise SystemExit("not a PS2 memory card image")
        (self.page_len, self.pages_per_cluster, self.pages_per_block) = struct.unpack_from("<HHH", sb, 0x28)
        (self.clusters_per_card, self.alloc_offset, self.alloc_end, self.rootdir) = struct.unpack_from("<IIII", sb, 0x30)
        self.ifc = struct.unpack_from("<32I", sb, 0x50)
        # Raw page size: 512 data bytes, plus 16 spare (ECC) bytes if the image has them.
        total_pages = self.clusters_per_card * self.pages_per_cluster
        self.raw_page = len(self.data) // total_pages
        if self.raw_page not in (self.page_len, self.page_len + 16):
            raise SystemExit(f"unexpected image size {len(self.data)} for {total_pages} pages")
        self.cluster_len = self.page_len * self.pages_per_cluster
        self.entries_per_cluster = self.cluster_len // 4
        self._fat_cache = {}

    def page(self, n):
        o = n * self.raw_page
        return self.data[o:o + self.page_len]

    def cluster(self, n):
        return b"".join(self.page(n * self.pages_per_cluster + i) for i in range(self.pages_per_cluster))

    def fat_entry(self, n):
        # The FAT is reached through the indirect FAT cluster list (ifc).
        per = self.entries_per_cluster
        fat_index = n // per
        ifc_index, ifc_off = divmod(fat_index, per)
        indirect = self.cluster(self.ifc[ifc_index])
        fat_cluster = struct.unpack_from("<I", indirect, ifc_off * 4)[0]
        key = fat_cluster
        if key not in self._fat_cache:
            self._fat_cache[key] = self.cluster(fat_cluster)
        return struct.unpack_from("<I", self._fat_cache[key], (n % per) * 4)[0]

    def chain(self, first):
        n = first
        seen = set()
        while True:
            if n in seen:
                raise SystemExit("FAT loop")
            seen.add(n)
            yield n
            e = self.fat_entry(n)
            if e == 0xFFFFFFFF or not (e & 0x80000000):
                return
            nxt = e & 0x7FFFFFFF
            if nxt == 0x7FFFFFFF:
                return
            n = nxt

    def read_chain(self, first, length):
        out = bytearray()
        for c in self.chain(first):
            out += self.cluster(c + self.alloc_offset)
            if len(out) >= length:
                break
        return bytes(out[:length])

    @staticmethod
    def parse_entry(raw):
        mode, length = struct.unpack_from("<HxxI", raw, 0)
        modified = struct.unpack_from("<xBBBBBH", raw, 0x18)  # sec min hour day month year
        cluster = struct.unpack_from("<I", raw, 0x10)[0]
        name = raw[0x40:0x60].split(b"\0")[0].decode("ascii", "replace")
        return {"mode": mode, "length": length, "cluster": cluster, "name": name, "modified": modified}

    def list_dir(self, cluster, count):
        raw = self.read_chain(cluster, count * 512)
        return [self.parse_entry(raw[i * 512:(i + 1) * 512]) for i in range(count)]

    def root(self):
        first = self.parse_entry(self.read_chain(self.rootdir, 512))
        return self.list_dir(self.rootdir, first["length"])


def is_live(e):
    return (e["mode"] & 0x8000) != 0


def stamp(e):
    s, m, h, d, mo, y = e["modified"]
    return f"{y:04d}-{mo:02d}-{d:02d} {h:02d}:{m:02d}:{s:02d}"


def main():
    card = Card(sys.argv[1])
    print(f"{sys.argv[1]}: {len(card.data)} bytes, page {card.page_len}+{card.raw_page - card.page_len}, "
          f"cluster {card.cluster_len}, {card.clusters_per_card} clusters")
    for d in card.root():
        if not is_live(d) or d["name"] in (".", ".."):
            continue
        if d["mode"] & 0x20:
            print(f"[{d['name']}]  modified {stamp(d)}")
            for f in card.list_dir(d["cluster"], d["length"]):
                if is_live(f) and f["name"] not in (".", ".."):
                    print(f"    {f['name']:32s} {f['length']:8d}  {stamp(f)}")
        else:
            print(f"{d['name']:36s} {d['length']:8d}")
    if "--extract" in sys.argv:
        i = sys.argv.index("--extract")
        want, out = sys.argv[i + 1], sys.argv[i + 2]
        for d in card.root():
            if is_live(d) and d["name"] == want and d["mode"] & 0x20:
                os.makedirs(out, exist_ok=True)
                for f in card.list_dir(d["cluster"], d["length"]):
                    if is_live(f) and f["name"] not in (".", "..") and not (f["mode"] & 0x20):
                        blob = card.read_chain(f["cluster"], f["length"])
                        open(os.path.join(out, f["name"]), "wb").write(blob)
                        print(f"extracted {f['name']} ({len(blob)} bytes)")
                return
        raise SystemExit(f"no directory {want} on the card")


if __name__ == "__main__":
    main()
