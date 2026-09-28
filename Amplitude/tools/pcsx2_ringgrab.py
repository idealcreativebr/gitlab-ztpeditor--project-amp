"""Read PCSX2's display-list ring over PINE, follow the chain, and rebuild the VIF1 stream.

Writes the assembled stream in the same [u32 size][data] record format our runtime dumps, so the
same parser can read both.
"""
import struct
import sys
sys.path.insert(0, "G:/Coding/PS2Recomp/Amplitude/tools")
from pine import Pine

RING_BASE = 0x680000
RING_SIZE = 0x80000

out_path = sys.argv[1] if len(sys.argv) > 1 else "pcsx2_vif1.bin"

p = Pine()
print("title:", p.title())
print("reading ring...")
ring = p.read_block(RING_BASE, RING_SIZE, batch=512)
open("pcsx2_ring.bin", "wb").write(ring)


def tag_at(buf, off):
    lo, hi = struct.unpack_from("<QQ", buf, off)
    return {"qwc": lo & 0xFFFF, "id": (lo >> 28) & 7, "addr": (lo >> 32) & 0x7FFFFFF0, "lo": lo, "hi": hi}


def plausible(t):
    if t["lo"] == 0:
        return False
    if t["id"] in (1, 7):
        return 0 < t["qwc"] <= 4096
    if t["id"] in (0, 2, 3, 4):
        return t["addr"] < 0x2000000 and t["qwc"] <= 4096
    return False


# Find the longest consistent walk through the ring.
best = (0, None)
for begin in range(0, RING_SIZE, 16):
    off = begin
    steps = 0
    while 0 <= off < RING_SIZE - 16:
        t = tag_at(ring, off)
        if not plausible(t):
            break
        steps += 1
        if t["id"] in (1, 7):
            off += 16 + t["qwc"] * 16
        elif t["id"] in (2, 3, 4):
            off += 16
        else:
            break
        if t["id"] in (0, 7):
            break
    if steps > best[0]:
        best = (steps, begin)
print(f"longest walk: {best[0]} tags at ring offset 0x{best[1]:X}")

# Rebuild the stream from that point; REF payloads are read from RAM.
records = []
off = best[1]
cache = {}
steps = 0
while 0 <= off < RING_SIZE - 16 and steps < best[0]:
    t = tag_at(ring, off)
    if not plausible(t):
        break
    steps += 1
    if t["id"] in (1, 7):
        payload = ring[off + 16: off + 16 + t["qwc"] * 16]
        records.append(payload)
        off += 16 + t["qwc"] * 16
    elif t["id"] in (0, 2, 3, 4):
        addr, qwc = t["addr"], t["qwc"]
        if qwc:
            key = (addr, qwc)
            if key not in cache:
                size = qwc * 16
                cache[key] = p.read_block(addr, (size + 7) & ~7, batch=512)[:size]
            records.append(cache[key])
        off += 16
    if t["id"] in (0, 7):
        break

with open(out_path, "wb") as f:
    for r in records:
        f.write(struct.pack("<I", len(r)))
        f.write(r)
print(f"wrote {out_path}: {len(records)} records, {sum(len(r) for r in records)} bytes")
