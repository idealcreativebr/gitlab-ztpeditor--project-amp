"""Static census of COP1 (R5900 scalar FPU) instructions in an ELF (session 19, FPU audit).

Counts every COP1 encoding in the executable segments by format/function, names the ones the
R5900 does NOT implement (it is not generic MIPS: no ROUND/TRUNC/CEIL/FLOOR, only C.F/EQ/LT/LE),
and lists every CFC1/CTC1 (FCR31 reads/writes) with its address.

Usage: fpu_census.py <elf> [--sites FUNCT_NAME]   e.g. --sites DIV.S
"""
import struct
import sys
from collections import Counter, defaultdict

sys.path.insert(0, __file__.rsplit("\\", 1)[0].rsplit("/", 1)[0])
from poll_loops import load_elf  # noqa: E402

# R5900 COP1.S functions (EE core manual / PCSX2 R5900OpcodeTables)
R5900_S = {
    0x00: "ADD.S", 0x01: "SUB.S", 0x02: "MUL.S", 0x03: "DIV.S", 0x04: "SQRT.S", 0x05: "ABS.S",
    0x06: "MOV.S", 0x07: "NEG.S", 0x16: "RSQRT.S", 0x18: "ADDA.S", 0x19: "SUBA.S", 0x1A: "MULA.S",
    0x1C: "MADD.S", 0x1D: "MSUB.S", 0x1E: "MADDA.S", 0x1F: "MSUBA.S", 0x24: "CVT.W.S",
    0x28: "MAX.S", 0x29: "MIN.S", 0x30: "C.F.S", 0x32: "C.EQ.S", 0x34: "C.LT.S", 0x36: "C.LE.S",
}
# Generic MIPS names for the encodings the R5900 does not have (what our translator also accepts)
MIPS_ONLY_S = {
    0x0C: "ROUND.W.S", 0x0D: "TRUNC.W.S", 0x0E: "CEIL.W.S", 0x0F: "FLOOR.W.S", 0x31: "C.UN.S",
    0x33: "C.UEQ.S", 0x35: "C.ULT.S", 0x37: "C.ULE.S", 0x38: "C.SF.S", 0x39: "C.NGLE.S",
    0x3A: "C.SEQ.S", 0x3B: "C.NGL.S", 0x3C: "C.LT(sig).S", 0x3D: "C.NGE.S", 0x3E: "C.LE(sig).S",
    0x3F: "C.NGT.S",
}


def main():
    elf = sys.argv[1]
    want = sys.argv[sys.argv.index("--sites") + 1] if "--sites" in sys.argv else None
    counts = Counter()
    sites = defaultdict(list)
    fcr = []
    for base, blob in load_elf(elf):
        for off in range(0, len(blob) - 3, 4):
            w = struct.unpack_from("<I", blob, off)[0]
            addr = base + off
            op = w >> 26
            if op == 0x31:
                counts["LWC1"] += 1
                continue
            if op == 0x39:
                counts["SWC1"] += 1
                continue
            if op != 0x11:
                continue
            fmt, ft, fs, fd, fn = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
            if fmt == 0x00:
                name = "MFC1"
            elif fmt == 0x02:
                name = f"CFC1 fcr{fs}"
                fcr.append((addr, name, ft))
            elif fmt == 0x04:
                name = "MTC1"
            elif fmt == 0x06:
                name = f"CTC1 fcr{fs}"
                fcr.append((addr, name, ft))
            elif fmt == 0x08:
                name = ["BC1F", "BC1T", "BC1FL", "BC1TL"][ft & 3] if ft < 4 else f"BC1?{ft}"
            elif fmt == 0x10:
                name = R5900_S.get(fn) or ("!" + MIPS_ONLY_S.get(fn, f"S.fn{fn:02X}"))
            elif fmt == 0x14:
                name = "CVT.S.W" if fn == 0x20 else f"!W.fn{fn:02X}"
            else:
                name = f"!fmt{fmt:02X}.fn{fn:02X}"
            counts[name] += 1
            sites[name].append((addr, fd, fs, ft))
    total = sum(v for k, v in counts.items() if k not in ("LWC1", "SWC1"))
    print(f"{elf}: {total} COP1 ops (+ {counts['LWC1']} LWC1, {counts['SWC1']} SWC1)")
    for name, n in sorted(counts.items(), key=lambda kv: -kv[1]):
        if name in ("LWC1", "SWC1"):
            continue
        tag = "   <- NOT an R5900 encoding (data, or a decoder mismatch)" if name.startswith("!") else ""
        print(f"  {name:14s} {n:6d}{tag}")
    print(f"FCR accesses: {len(fcr)}")
    for addr, name, gpr in fcr:
        print(f"  0x{addr:06X} {name} gpr{gpr}")
    if want:
        print(f"sites of {want}:")
        for addr, fd, fs, ft in sites.get(want, []):
            print(f"  0x{addr:06X} fd=f{fd} fs=f{fs} ft=f{ft}")


if __name__ == "__main__":
    main()
