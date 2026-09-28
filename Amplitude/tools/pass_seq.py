"""The render passes of one frame, in order: each FRAME_1 change and what was drawn into it.

vtx_by_target.py groups a frame by target, which hides the order and merges a target that is drawn
into more than once. Amplitude's gameplay frame renders the note lanes into off-screen targets and
then maps those targets back onto the track, so the order is the interesting part.
"""
import struct
import sys

from census_lib import load, GSREG, PRIMTYPE, tex0_desc


def frame_passes(path, want):
    frame = 0
    passes = []
    current = None
    tex = None

    def start(desc):
        nonlocal current
        current = {"target": desc, "verts": 0, "tex": {}}
        passes.append(current)

    start("(inherited)")
    for rec in load(path):
        if rec is None:
            if frame == want:
                return passes
            frame += 1
            passes = []
            current = None
            start("(inherited)")
            continue
        if frame != want:
            continue
        data = rec[1]
        p = 0
        while p + 16 <= len(data):
            lo, hi = struct.unpack_from("<QQ", data, p)
            p += 16
            nloop = lo & 0x7FFF
            pre = (lo >> 46) & 1
            prim = (lo >> 47) & 0x7FF
            flg = (lo >> 58) & 3
            nreg = (lo >> 60) & 0xF or 16
            regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
            if flg == 0:
                for i in range(nloop * nreg):
                    reg = regs[i % nreg]
                    off = p + i * 16
                    if off + 16 > len(data):
                        break
                    value, addr = struct.unpack_from("<QQ", data, off)
                    if reg == 0x0E:
                        name = GSREG.get(addr & 0xFF, hex(addr & 0xFF))
                        if name == "FRAME_1":
                            fbp = value & 0x1FF
                            fbw = (value >> 16) & 0x3F
                            psm = (value >> 24) & 0x3F
                            start(f"fbp={fbp} fbw={fbw} psm=0x{psm:02X} ({fbw * 64} wide)")
                        elif name in ("TEX0_1", "TEX0_2"):
                            tex = tex0_desc(value)
                    elif reg in (4, 5) and pre:
                        current["verts"] += 1
                        key = tex or "(none)"
                        current["tex"][key] = current["tex"].get(key, 0) + 1
                p += nloop * nreg * 16
            elif flg == 1:
                p += ((nloop * nreg + 1) // 2) * 16
            elif flg == 2:
                p += nloop * 16
            else:
                break
    return passes


def main():
    path = sys.argv[1]
    want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    passes = frame_passes(path, want)
    print(f"{path} frame {want}: {len(passes)} passes")
    for index, entry in enumerate(passes):
        if entry["verts"] == 0 and entry["target"] == "(inherited)":
            continue
        print(f"\n  pass {index}: {entry['target']}  {entry['verts']} vertices")
        for key, count in sorted(entry["tex"].items(), key=lambda kv: -kv[1])[:30]:
            print(f"      {count:6d}  {key}")


main()
