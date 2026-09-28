"""Minimal VU1 disassembler for a dump of VU1 micro memory (lower word first, then upper word)."""
import struct
import sys

BC = 'xyzw'


def dest_str(d):
    s = ''
    if d & 8: s += 'x'
    if d & 4: s += 'y'
    if d & 2: s += 'z'
    if d & 1: s += 'w'
    return s or '(none)'


def upper(instr, pc):
    op = instr & 0x3F
    ft = (instr >> 16) & 0x1F
    fs = (instr >> 11) & 0x1F
    fd = (instr >> 6) & 0x1F
    d = (instr >> 21) & 0xF
    bits = []
    # Bit order per the VU manual (and ps2_vu1_core.cpp's decoder): I=31, E=30, M=29, D=28, T=27.
    # This used to be written in the reverse order, which mislabelled every program terminator.
    if instr & (1 << 31): bits.append('I')
    if instr & (1 << 30): bits.append('E')
    if instr & (1 << 29): bits.append('M')
    if instr & (1 << 28): bits.append('D')
    if instr & (1 << 27): bits.append('T')
    flag = ('[' + ''.join(bits) + ']') if bits else ''

    def f(name, extra=None):
        base = f"{name}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}"
        return base if extra is None else extra

    if op <= 0x03: return f(None, f"ADD{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}") + flag
    if op <= 0x07: return f"SUB{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}" + flag
    if op <= 0x0B: return f"MADD{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}" + flag
    if op <= 0x0F: return f"MSUB{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}" + flag
    if op <= 0x13: return f"MAX{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}" + flag
    if op <= 0x17: return f"MINI{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}" + flag
    if op <= 0x1B: return f"MUL{BC[op&3]}.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}{BC[op&3]}" + flag
    if op == 0x1C: return f"MULq.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, Q" + flag
    if op == 0x1D: return f"MAXi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x1E: return f"MULi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x1F: return f"MINIi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x20: return f"ADDq.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, Q" + flag
    if op == 0x21: return f"MADDq.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, Q" + flag
    if op == 0x22: return f"ADDi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x23: return f"MADDi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x24: return f"SUBq.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, Q" + flag
    if op == 0x25: return f"MSUBq.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, Q" + flag
    if op == 0x26: return f"SUBi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x27: return f"MSUBi.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, I" + flag
    if op == 0x28: return f"ADD.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x29: return f"MADD.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x2A: return f"MUL.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x2B: return f"MAX.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x2C: return f"SUB.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x2D: return f"MSUB.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x2E: return f"OPMSUB.xyz VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op == 0x2F: return f"MINI.{dest_str(d)} VF{fd:02d}, VF{fs:02d}, VF{ft:02d}" + flag
    if op >= 0x3C:
        sp = (instr & 3) | ((instr >> 4) & 0x7C)
        if sp <= 0x03: return f"ADDA{BC[sp&3]}.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}{BC[sp&3]}" + flag
        if sp <= 0x07: return f"SUBA{BC[sp&3]}.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}{BC[sp&3]}" + flag
        if sp <= 0x0B: return f"MADDA{BC[sp&3]}.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}{BC[sp&3]}" + flag
        if sp <= 0x0F: return f"MSUBA{BC[sp&3]}.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}{BC[sp&3]}" + flag
        if sp == 0x10: return f"ITOF0.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x11: return f"ITOF4.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x12: return f"ITOF12.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x13: return f"ITOF15.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x14: return f"FTOI0.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x15: return f"FTOI4.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x16: return f"FTOI12.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x17: return f"FTOI15.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp <= 0x1B: return f"MULA{BC[sp&3]}.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}{BC[sp&3]}" + flag
        if sp == 0x1C: return f"MULAq.{dest_str(d)} ACC, VF{fs:02d}, Q" + flag
        if sp == 0x1D: return f"ABS.{dest_str(d)} VF{ft:02d}, VF{fs:02d}" + flag
        if sp == 0x1E: return f"MULAi.{dest_str(d)} ACC, VF{fs:02d}, I" + flag
        if sp == 0x1F: return f"CLIP VF{fs:02d}.xyz, VF{ft:02d}.w" + flag
        if sp == 0x20: return f"ADDAq.{dest_str(d)} ACC, VF{fs:02d}, Q" + flag
        if sp == 0x21: return f"MADDAq.{dest_str(d)} ACC, VF{fs:02d}, Q" + flag
        if sp == 0x22: return f"ADDAi.{dest_str(d)} ACC, VF{fs:02d}, I" + flag
        if sp == 0x23: return f"MADDAi.{dest_str(d)} ACC, VF{fs:02d}, I" + flag
        if sp == 0x24: return f"SUBAq.{dest_str(d)} ACC, VF{fs:02d}, Q" + flag
        if sp == 0x25: return f"MSUBAq.{dest_str(d)} ACC, VF{fs:02d}, Q" + flag
        if sp == 0x26: return f"SUBAi.{dest_str(d)} ACC, VF{fs:02d}, I" + flag
        if sp == 0x27: return f"MSUBAi.{dest_str(d)} ACC, VF{fs:02d}, I" + flag
        if sp == 0x28: return f"ADDA.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}" + flag
        if sp == 0x29: return f"MADDA.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}" + flag
        if sp == 0x2A: return f"MULA.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}" + flag
        if sp == 0x2B: return f"OPMULA.xyz ACC, VF{fs:02d}, VF{ft:02d}" + flag
        if sp == 0x2C: return f"SUBA.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}" + flag
        if sp == 0x2D: return f"MSUBA.{dest_str(d)} ACC, VF{fs:02d}, VF{ft:02d}" + flag
        if sp == 0x2E or sp == 0x2F: return "NOP" + flag
        return f"upper?sp=0x{sp:02X}" + flag
    return f"upper?op=0x{op:02X}" + flag


def imm11(instr):
    v = instr & 0x7FF
    return v - 0x800 if v & 0x400 else v


def imm15(instr):
    v = (instr & 0x7FF) | ((instr >> 10) & 0x7800)
    return v


def lower(instr, pc, prev_upper_i_bit=False):
    if instr == 0 or instr == 0x8000033C:
        return "NOP"
    op = (instr >> 25) & 0x7F
    ft = (instr >> 16) & 0x1F
    fs = (instr >> 11) & 0x1F
    it = ft
    is_ = fs
    idd = (instr >> 6) & 0x1F
    d = (instr >> 21) & 0xF
    i11 = imm11(instr)
    target = ((instr & 0x7FF) if (instr & 0x400) == 0 else (instr & 0x7FF) - 0x800)
    branch_target = (pc + 8 + target * 8) & 0x3FFF

    if op == 0x00: return f"LQ.{dest_str(d)} VF{ft:02d}, {i11}(VI{is_:02d})"
    if op == 0x01: return f"SQ.{dest_str(d)} VF{fs:02d}, {i11}(VI{it:02d})"
    if op == 0x04: return f"ILW.{dest_str(d)} VI{it:02d}, {i11}(VI{is_:02d})"
    if op == 0x05: return f"ISW.{dest_str(d)} VI{it:02d}, {i11}(VI{is_:02d})"
    if op == 0x08: return f"IADDIU VI{it:02d}, VI{is_:02d}, 0x{imm15(instr):X}"
    if op == 0x09: return f"ISUBIU VI{it:02d}, VI{is_:02d}, 0x{imm15(instr):X}"
    if op == 0x10: return f"FCEQ VI01, 0x{instr & 0xFFFFFF:06X}"
    if op == 0x11: return f"FCSET 0x{instr & 0xFFFFFF:06X}"
    if op == 0x12: return f"FCAND VI01, 0x{instr & 0xFFFFFF:06X}"
    if op == 0x13: return f"FCOR VI01, 0x{instr & 0xFFFFFF:06X}"
    if op == 0x14: return f"FSEQ VI{it:02d}, 0x{instr & 0xFFF:03X}"
    if op == 0x15: return f"FSSET 0x{instr & 0xFFF:03X}"
    if op == 0x16: return f"FSAND VI{it:02d}, 0x{instr & 0xFFF:03X}"
    if op == 0x17: return f"FSOR VI{it:02d}, 0x{instr & 0xFFF:03X}"
    if op == 0x18: return f"FMEQ VI{it:02d}, VI{is_:02d}"
    if op == 0x1A: return f"FMAND VI{it:02d}, VI{is_:02d}"
    if op == 0x1B: return f"FMOR VI{it:02d}, VI{is_:02d}"
    if op == 0x1C: return f"FCGET VI{it:02d}"
    if op == 0x20: return f"B 0x{branch_target:04X}"
    if op == 0x21: return f"BAL VI{it:02d}, 0x{branch_target:04X}"
    if op == 0x24: return f"JR VI{is_:02d}"
    if op == 0x25: return f"JALR VI{it:02d}, VI{is_:02d}"
    if op == 0x28: return f"IBEQ VI{it:02d}, VI{is_:02d}, 0x{branch_target:04X}"
    if op == 0x29: return f"IBNE VI{it:02d}, VI{is_:02d}, 0x{branch_target:04X}"
    if op == 0x2C: return f"IBLTZ VI{is_:02d}, 0x{branch_target:04X}"
    if op == 0x2D: return f"IBGTZ VI{is_:02d}, 0x{branch_target:04X}"
    if op == 0x2E: return f"IBLEZ VI{is_:02d}, 0x{branch_target:04X}"
    if op == 0x2F: return f"IBGEZ VI{is_:02d}, 0x{branch_target:04X}"
    if op == 0x40:
        funct = instr & 0x3F
        if funct == 0x30: return f"IADD VI{idd:02d}, VI{is_:02d}, VI{it:02d}"
        if funct == 0x31: return f"ISUB VI{idd:02d}, VI{is_:02d}, VI{it:02d}"
        if funct == 0x32: return f"IADDI VI{it:02d}, VI{is_:02d}, {((instr >> 6) & 0x1F) - 32 if ((instr >> 6) & 0x10) else ((instr >> 6) & 0x1F)}"
        if funct == 0x34: return f"IAND VI{idd:02d}, VI{is_:02d}, VI{it:02d}"
        if funct == 0x35: return f"IOR VI{idd:02d}, VI{is_:02d}, VI{it:02d}"
        if funct >= 0x3C:
            sp = (instr & 3) | ((instr >> 4) & 0x7C)
            names = {0x30: f"MOVE.{dest_str(d)} VF{ft:02d}, VF{fs:02d}",
                     0x31: f"MR32.{dest_str(d)} VF{ft:02d}, VF{fs:02d}",
                     0x34: f"LQI.{dest_str(d)} VF{ft:02d}, (VI{is_:02d}++)",
                     0x35: f"SQI.{dest_str(d)} VF{fs:02d}, (VI{it:02d}++)",
                     0x36: f"LQD.{dest_str(d)} VF{ft:02d}, (--VI{is_:02d})",
                     0x37: f"SQD.{dest_str(d)} VF{fs:02d}, (--VI{it:02d})",
                     0x38: f"DIV Q, VF{fs:02d}{BC[(instr>>21)&3]}, VF{ft:02d}{BC[(instr>>23)&3]}",
                     0x39: f"SQRT Q, VF{ft:02d}{BC[(instr>>23)&3]}",
                     0x3A: f"RSQRT Q, VF{fs:02d}{BC[(instr>>21)&3]}, VF{ft:02d}{BC[(instr>>23)&3]}",
                     0x3B: "WAITQ",
                     0x3C: f"MTIR VI{it:02d}, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x3D: f"MFIR.{dest_str(d)} VF{ft:02d}, VI{is_:02d}",
                     0x3E: f"ILWR.{dest_str(d)} VI{it:02d}, (VI{is_:02d})",
                     0x3F: f"ISWR.{dest_str(d)} VI{it:02d}, (VI{is_:02d})",
                     0x40: f"RNEXT.{dest_str(d)} VF{ft:02d}, R",
                     0x41: f"RGET.{dest_str(d)} VF{ft:02d}, R",
                     0x42: f"RINIT R, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x43: f"RXOR R, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x64: f"MFP.{dest_str(d)} VF{ft:02d}, P",
                     0x68: f"XTOP VI{it:02d}",
                     0x69: f"XITOP VI{it:02d}",
                     0x6C: f"XGKICK VI{is_:02d}",
                     0x70: f"ESADD P, VF{fs:02d}",
                     0x71: f"ERSADD P, VF{fs:02d}",
                     0x72: f"ELENG P, VF{fs:02d}",
                     0x73: f"ERLENG P, VF{fs:02d}",
                     0x74: f"EATANxy P, VF{fs:02d}",
                     0x75: f"EATANxz P, VF{fs:02d}",
                     0x76: f"ESUM P, VF{fs:02d}",
                     0x77: f"ERSQRT P, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x78: f"ESQRT P, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x79: f"ESIN P, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x7A: f"ERCPR P, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x7B: f"EEXP P, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x7C: f"EATAN P, VF{fs:02d}{BC[(instr>>21)&3]}",
                     0x7E: f"ERCPR? P, VF{fs:02d}"}
            return names.get(sp, f"lower1?sp=0x{sp:02X}")
        return f"lower1?funct=0x{funct:02X}"
    return f"lower?op=0x{op:02X}"


def main():
    path = sys.argv[1]
    start = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 64
    code = open(path, 'rb').read()
    pc = start
    pending_imm = None
    for _ in range(count):
        if pc + 8 > len(code):
            break
        lo, up = struct.unpack_from('<II', code, pc)
        u = upper(up, pc)
        if up & (1 << 31):  # I bit: the lower word is a float immediate (I=31, as upper() has it)
            imm = struct.unpack_from('<f', code, pc)[0]
            l = f"[I] {imm:g}"
        else:
            l = lower(lo, pc)
        print(f"{pc:04X}  {up:08X} {lo:08X}  {u:<46s} {l}")
        pc += 8


if __name__ == '__main__':
    main()
