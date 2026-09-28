"""Where inside a primitive batch do the collapsed vertices sit?

A vertex whose projected position is zero lands on the screen-space origin (2048, 2048) in 12.4
fixed point. This prints, per GIFtag, how many of its vertices land there and the index pattern of
the ones that do, which separates "the whole batch is wrong" from "half the input is stale".
"""
import struct
import sys
from collections import Counter
from census_lib import load, tex0_desc, PRIMTYPE

path = sys.argv[1]
want = int(sys.argv[2]) if len(sys.argv) > 2 else 1
minverts = int(sys.argv[3]) if len(sys.argv) > 3 else 64

def origin(x, y):
    return abs(x - 2048.0) < 8.0 and abs(y - 2048.0) < 8.0

frame = 0
cur_tex = None
tagno = 0
rows = []
for rec in load(path):
    if rec is None:
        if frame == want:
            break
        frame += 1
        continue
    if frame != want:
        continue
    pid, data = rec
    p = 0
    while p + 16 <= len(data):
        lo, hi = struct.unpack_from('<QQ', data, p)
        p += 16
        nloop = lo & 0x7FFF
        pre = (lo >> 46) & 1
        prim = (lo >> 47) & 0x7FF
        flg = (lo >> 58) & 3
        nreg = ((lo >> 60) & 0xF) or 16
        tagno += 1
        regs = [(hi >> (4 * i)) & 0xF for i in range(nreg)]
        if flg == 0:
            verts = []
            for i in range(nloop * nreg):
                reg = regs[i % nreg]
                off = p + i * 16
                if off + 16 > len(data):
                    break
                qlo, qhi = struct.unpack_from('<QQ', data, off)
                if reg == 0x0e:
                    if (qhi & 0xFF) in (0x06, 0x07):
                        cur_tex = tex0_desc(qlo)
                elif reg in (0x04, 0x05, 0x0c, 0x0d):
                    x = (qlo & 0xFFFF) / 16.0
                    y = ((qlo >> 32) & 0xFFFF) / 16.0
                    verts.append((x, y, i // nreg, i % nreg))
            p += nloop * nreg * 16
            if pre and len(verts) >= minverts:
                bad = [k for k, v in enumerate(verts) if origin(v[0], v[1])]
                if bad:
                    rows.append((tagno, PRIMTYPE[prim & 7], nloop, nreg, regs, len(verts), bad, verts, cur_tex))
        elif flg == 1:
            p += ((nloop * nreg + 1) // 2) * 16
        else:
            p += nloop * 16

print(f"{path} frame {want}: {len(rows)} prim tags with >= {minverts} verts and at least one on the origin")
for tagno, ptype, nloop, nreg, regs, nv, bad, verts, tex in rows:
    print(f"\n--- tag #{tagno} {ptype} nloop={nloop} nreg={nreg} regs={[hex(r) for r in regs]} verts={nv} bad={len(bad)} tex[{tex}]")
    # index pattern: which loop iterations are bad, and which slot within the loop
    vperloop = sum(1 for r in regs if r in (4, 5, 0x0c, 0x0d))
    loops_bad = Counter()
    for k in bad:
        loops_bad[verts[k][2]] += 1
    print(f"    vertsPerLoop={vperloop} loopsWithBad={len(loops_bad)} distribution={dict(Counter(loops_bad.values()))}")
    first = sorted(loops_bad)[:40]
    print(f"    first bad loops: {first}")
    allb = sorted(loops_bad)
    if len(allb) > 1:
        diffs = Counter(b - a for a, b in zip(allb, allb[1:]))
        print(f"    gaps between bad loops: {dict(diffs.most_common(8))}")
    print(f"    bad-loop range: {allb[0]}..{allb[-1]} of 0..{nloop-1}")
    # show a couple of good and bad loops verbatim
    for lbl, sel in (("bad", allb[:2]), ("good", [l for l in range(nloop) if l not in loops_bad][:2])):
        for l in sel:
            vs = [v for v in verts if v[2] == l]
            print(f"    {lbl} loop {l}: " + "  ".join(f"({v[0]:.1f},{v[1]:.1f})" for v in vs))
