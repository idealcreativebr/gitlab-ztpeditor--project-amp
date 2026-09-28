#!/usr/bin/env python3
"""Structured decoder for the PS2 VU instruction set.

`vudis.py` produces text; this produces the *facts* a recompiler needs — which registers a pair
reads and writes, with lane masks, and the pipeline/latency the interpreter assigns it.

It is a deliberate transcription of `VU1Interpreter::decodeUpperUsage` / `decodeLowerUsage` /
`decodeInstructionPair` in `ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp`. Anything that disagrees with
those functions is a bug here, not there — the interpreter is the reference, and
`PS2X_VU_RECOMP_VERIFY=1` is what catches a disagreement.
"""
import struct

FMAC_LATENCY = 4
ACC_FORWARD_LATENCY = 1

# Pipelines, matching VU1Interpreter::Pipeline.
P_NONE, P_FMAC, P_LSU, P_FDIV, P_EFU, P_IALU, P_BRANCH, P_XGKICK = range(8)
PIPELINE_NAMES = {P_NONE: "none", P_FMAC: "fmac", P_LSU: "lsu", P_FDIV: "fdiv",
                  P_EFU: "efu", P_IALU: "ialu", P_BRANCH: "branch", P_XGKICK: "xgkick"}

BC = "xyzw"


def lane_for_component(component):
    return 1 << (3 - component)


def dest_str(d):
    s = "".join(c for bit, c in ((8, "x"), (4, "y"), (2, "z"), (1, "w")) if d & bit)
    return s or "-"


class Usage(object):
    """Mirror of VU1Interpreter::InstructionUsage."""

    __slots__ = ("vf_read", "vf_write_reg", "vf_write_lanes", "vi_read", "vi_write",
                 "acc_read", "acc_write", "latency", "vf_latency", "vi_latency",
                 "pipeline", "wait_q", "wait_p", "reads_clip", "writes_clip",
                 "delays_next_branch_read", "reserved", "writes_flags")

    def __init__(self):
        self.vf_read = {}          # reg -> lane mask
        self.vf_write_reg = 0
        self.vf_write_lanes = 0
        self.vi_read = 0           # bitmask over VI0..VI15
        self.vi_write = 0
        self.acc_read = 0
        self.acc_write = 0
        self.latency = 0
        self.vf_latency = 0
        self.vi_latency = 0
        self.pipeline = P_NONE
        self.wait_q = False
        self.wait_p = False
        self.reads_clip = False
        self.writes_clip = False
        self.delays_next_branch_read = False
        self.reserved = False
        self.writes_flags = False   # writes MAC/status through the FMAC flag pipeline

    def add_vf_read(self, reg, lanes):
        if lanes:
            self.vf_read[reg] = self.vf_read.get(reg, 0) | lanes

    def add_vf_write(self, reg, lanes):
        # addVfWrite() in the interpreter merges into a single slot; a second write to a
        # different register would overwrite, which never happens in practice.
        if lanes:
            self.vf_write_reg = reg
            self.vf_write_lanes |= lanes

    def read_vi(self, reg):
        if reg:
            self.vi_read |= 1 << reg

    def write_vi(self, reg):
        if reg:
            self.vi_write |= 1 << reg


def _fields(instr):
    return {
        "ft": (instr >> 16) & 0x1F,
        "fs": (instr >> 11) & 0x1F,
        "fd": (instr >> 6) & 0x1F,
        "dest": (instr >> 21) & 0xF,
    }


def decode_upper_usage(upper):
    """Transcription of VU1Interpreter::decodeUpperUsage."""
    u = Usage()
    u.pipeline = P_FMAC
    u.latency = FMAC_LATENCY

    op = upper & 0x3F
    f = _fields(upper)
    dest, fs, ft, fd = f["dest"], f["fs"], f["ft"], f["fd"]

    if op <= 0x2F:
        u.add_vf_read(fs, dest)
        u.add_vf_write(fd, dest)
        if op <= 0x1B:
            u.add_vf_read(ft, lane_for_component(op & 3))
        elif op >= 0x28:
            u.add_vf_read(ft, 0xE if op == 0x2E else dest)
        if op in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
                  0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E):
            u.acc_read = dest
        u.writes_flags = dest != 0
        return u

    if op >= 0x3C:
        special = (upper & 3) | ((upper >> 4) & 0x7C)
        writes_acc = (special <= 0x0F or 0x18 <= special <= 0x1C or special == 0x1E
                      or 0x20 <= special <= 0x2A or 0x2C <= special <= 0x2E)
        if writes_acc:
            u.add_vf_read(fs, dest)
            if special <= 0x1B:
                u.add_vf_read(ft, lane_for_component(special & 3))
            elif 0x28 <= special <= 0x2E:
                u.add_vf_read(ft, 0xE if special == 0x2E else dest)
            u.acc_write = dest
            if (0x08 <= special <= 0x0F or special in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D)):
                u.acc_read = dest
            u.writes_flags = dest != 0
        elif 0x10 <= special <= 0x17:      # ITOF / FTOI
            u.add_vf_read(fs, dest)
            u.add_vf_write(ft, dest)
        elif special == 0x1D:              # ABS
            u.add_vf_read(fs, dest)
            u.add_vf_write(ft, dest)
        elif special == 0x1F:              # CLIP
            u.add_vf_read(fs, 0xE)
            u.add_vf_read(ft, 0x1)
            u.writes_clip = True
        elif special not in (0x2F, 0x30):  # NOP
            u.reserved = True
        return u

    u.reserved = True
    return u


def decode_lower_usage(lower, unit_is_vu1=True):
    """Transcription of VU1Interpreter::decodeLowerUsage."""
    u = Usage()
    if lower == 0 or lower == 0x8000033C:
        return u

    op_hi = (lower >> 25) & 0x7F
    f = _fields(lower)
    dest, vf_s, vf_t = f["dest"], f["fs"], f["ft"]
    vi_t, vi_s, vi_d = f["ft"] & 0xF, f["fs"] & 0xF, f["fd"] & 0xF

    if op_hi == 0x00:      # LQ
        u.pipeline, u.latency = P_LSU, 4
        u.read_vi(vi_s)
        u.add_vf_write(vf_t, dest)
        return u
    if op_hi == 0x01:      # SQ
        u.pipeline, u.latency = P_LSU, 1
        u.read_vi(vi_t)
        u.add_vf_read(vf_s, dest)
        return u
    if op_hi == 0x04:      # ILW
        u.pipeline, u.latency = P_LSU, 4
        u.read_vi(vi_s)
        u.write_vi(vi_t)
        return u
    if op_hi == 0x05:      # ISW
        u.pipeline, u.latency = P_LSU, 1
        u.read_vi(vi_s)
        u.read_vi(vi_t)
        return u
    if op_hi in (0x08, 0x09):   # IADDIU / ISUBIU
        u.pipeline, u.latency = P_IALU, 1
        u.delays_next_branch_read = True
        u.read_vi(vi_s)
        u.write_vi(vi_t)
        return u
    if op_hi in (0x10, 0x12, 0x13):   # FCEQ / FCAND / FCOR
        u.pipeline, u.latency = P_IALU, 1
        u.reads_clip = True
        u.write_vi(1)
        return u
    if op_hi == 0x11:      # FCSET
        u.pipeline, u.latency = P_FMAC, FMAC_LATENCY
        u.writes_clip = True
        return u
    if op_hi in (0x14, 0x16, 0x17):   # FSEQ / FSAND / FSOR
        u.pipeline, u.latency = P_IALU, 1
        u.write_vi(vi_t)
        return u
    if op_hi == 0x15:      # FSSET
        u.pipeline, u.latency = P_FMAC, FMAC_LATENCY
        return u
    if op_hi in (0x18, 0x1A, 0x1B):   # FMEQ / FMAND / FMOR
        u.pipeline, u.latency = P_IALU, 1
        u.read_vi(vi_s)
        u.write_vi(vi_t)
        return u
    if op_hi == 0x1C:      # FCGET
        u.pipeline, u.latency = P_IALU, 1
        u.reads_clip = True
        u.write_vi(vi_t)
        return u
    if op_hi == 0x20:      # B
        u.pipeline = P_BRANCH
        return u
    if op_hi == 0x21:      # BAL
        u.pipeline, u.latency = P_BRANCH, 1
        u.write_vi(vi_t)
        return u
    if op_hi == 0x24:      # JR
        u.pipeline = P_BRANCH
        u.read_vi(vi_s)
        return u
    if op_hi == 0x25:      # JALR
        u.pipeline, u.latency = P_BRANCH, 1
        u.read_vi(vi_s)
        u.write_vi(vi_t)
        return u
    if op_hi in (0x28, 0x29):   # IBEQ / IBNE
        u.pipeline = P_BRANCH
        u.read_vi(vi_s)
        u.read_vi(vi_t)
        return u
    if op_hi in (0x2C, 0x2D, 0x2E, 0x2F):   # IBLTZ / IBGTZ / IBLEZ / IBGEZ
        u.pipeline = P_BRANCH
        u.read_vi(vi_s)
        return u
    if op_hi != 0x40:
        u.reserved = True
        return u

    direct = lower & 0x3F
    if direct in (0x30, 0x31, 0x34, 0x35):   # IADD / ISUB / IAND / IOR
        u.pipeline, u.latency = P_IALU, 1
        u.delays_next_branch_read = True
        u.read_vi(vi_s)
        u.read_vi(vi_t)
        u.write_vi(vi_d)
        return u
    if direct == 0x32:                        # IADDI
        u.pipeline, u.latency = P_IALU, 1
        u.delays_next_branch_read = True
        u.read_vi(vi_s)
        u.write_vi(vi_t)
        return u
    if direct < 0x3C:
        u.reserved = True
        return u

    special = (lower & 3) | ((lower >> 4) & 0x7C)
    if special in (0x30, 0x31):               # MOVE / MR32
        u.pipeline, u.latency = P_FMAC, 4
        u.add_vf_read(vf_s, 0xF if special == 0x31 else dest)
        u.add_vf_write(vf_t, dest)
    elif special in (0x34, 0x36):             # LQI / LQD
        u.pipeline, u.latency, u.vi_latency = P_LSU, 4, 1
        u.delays_next_branch_read = True
        u.read_vi(vi_s)
        u.write_vi(vi_s)
        u.add_vf_write(vf_t, dest)
    elif special in (0x35, 0x37):             # SQI / SQD
        u.pipeline, u.latency = P_LSU, 1
        u.delays_next_branch_read = True
        u.read_vi(vi_t)
        u.write_vi(vi_t)
        u.add_vf_read(vf_s, dest)
    elif special == 0x38:                     # DIV
        u.pipeline, u.latency = P_FDIV, 7
        u.add_vf_read(vf_s, lane_for_component((lower >> 21) & 3))
        u.add_vf_read(vf_t, lane_for_component((lower >> 23) & 3))
    elif special == 0x39:                     # SQRT
        u.pipeline, u.latency = P_FDIV, 7
        u.add_vf_read(vf_t, lane_for_component((lower >> 23) & 3))
    elif special == 0x3A:                     # RSQRT
        u.pipeline, u.latency = P_FDIV, 13
        u.add_vf_read(vf_s, lane_for_component((lower >> 21) & 3))
        u.add_vf_read(vf_t, lane_for_component((lower >> 23) & 3))
    elif special == 0x3B:                     # WAITQ
        u.pipeline = P_FDIV
        u.wait_q = True
    elif special == 0x3C:                     # MTIR
        u.pipeline, u.latency = P_IALU, 1
        u.delays_next_branch_read = True
        u.add_vf_read(vf_s, lane_for_component((lower >> 21) & 3))
        u.write_vi(vi_t)
    elif special == 0x3D:                     # MFIR
        u.pipeline, u.latency = P_FMAC, 4
        u.read_vi(vi_s)
        u.add_vf_write(vf_t, dest)
    elif special == 0x3E:                     # ILWR
        u.pipeline, u.latency = P_LSU, 4
        u.read_vi(vi_s)
        u.write_vi(vi_t)
    elif special == 0x3F:                     # ISWR
        u.pipeline, u.latency = P_LSU, 1
        u.read_vi(vi_s)
        u.read_vi(vi_t)
    elif special in (0x40, 0x41):             # RNEXT / RGET
        u.pipeline, u.latency = P_FMAC, 4
        u.add_vf_write(vf_t, dest)
    elif special in (0x42, 0x43):             # RINIT / RXOR
        u.pipeline, u.latency = P_IALU, 1
        u.add_vf_read(vf_s, lane_for_component((lower >> 21) & 3))
    elif special == 0x64:                     # MFP
        if not unit_is_vu1:
            u.reserved = True
        else:
            u.pipeline, u.latency = P_FMAC, 4
            u.add_vf_write(vf_t, dest)
    elif special in (0x68, 0x69):             # XTOP / XITOP
        u.pipeline, u.latency = P_IALU, 1
        u.write_vi(vi_t)
    elif special == 0x6C:                     # XGKICK
        if not unit_is_vu1:
            u.reserved = True
        else:
            u.pipeline, u.latency = P_XGKICK, 2
            u.read_vi(vi_s)
    elif special in (0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77,
                     0x78, 0x79, 0x7A, 0x7C, 0x7D):
        if not unit_is_vu1:
            u.reserved = True
        else:
            u.pipeline = P_EFU
            u.latency = {0x70: 11, 0x71: 18, 0x72: 18, 0x77: 18, 0x73: 24,
                         0x74: 54, 0x75: 54, 0x7C: 54, 0x76: 12, 0x78: 12,
                         0x7A: 12, 0x79: 29, 0x7D: 44}.get(special, 0)
            if 0x70 <= special <= 0x73:
                u.add_vf_read(vf_s, 0xE)
            elif special == 0x74:
                u.add_vf_read(vf_s, 0xC)
            elif special == 0x75:
                u.add_vf_read(vf_s, 0xA)
            elif special == 0x76:
                u.add_vf_read(vf_s, 0xF)
            else:
                u.add_vf_read(vf_s, lane_for_component((lower >> 21) & 3))
    elif special == 0x7B:                     # WAITP
        if not unit_is_vu1:
            u.reserved = True
        else:
            u.pipeline = P_EFU
            u.wait_p = True
    else:
        u.reserved = True
    return u


# ---------------------------------------------------------------------------------------------
# Control-flow classification


def lower_control(lower, pc, pc_mask=0x3FFF):
    """Return (kind, target) for a lower word: kind in {'', 'b', 'bc', 'jr', 'jalr', 'bal'}."""
    if lower == 0 or lower == 0x8000033C:
        return ("", None)
    op_hi = (lower >> 25) & 0x7F
    imm = lower & 0x7FF
    if imm & 0x400:
        imm -= 0x800
    target = (pc + 8 + imm * 8) & pc_mask
    if op_hi == 0x20:
        return ("b", target)
    if op_hi == 0x21:
        return ("bal", target)
    if op_hi == 0x24:
        return ("jr", None)
    if op_hi == 0x25:
        return ("jalr", None)
    if op_hi in (0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):
        return ("bc", target)
    return ("", None)


class Pair(object):
    """One VU instruction pair, decoded the way the interpreter decodes it."""

    __slots__ = ("pc", "lower", "upper", "i_bit", "e_bit", "m_bit", "d_bit", "t_bit",
                 "uu", "lu", "shadow_reg", "suppressed_lower_vf", "ctrl", "target",
                 "upper_text", "lower_text")

    def __init__(self, pc, lower, upper, pc_mask=0x3FFF):
        self.pc = pc
        self.lower = lower
        self.upper = upper
        self.i_bit = bool(upper & 0x80000000)
        self.e_bit = bool(upper & 0x40000000)
        self.m_bit = bool(upper & 0x20000000)
        self.d_bit = bool(upper & 0x10000000)
        self.t_bit = bool(upper & 0x08000000)
        self.uu = decode_upper_usage(upper)
        self.lu = decode_lower_usage(lower) if not self.i_bit else Usage()
        self.shadow_reg = 0
        self.suppressed_lower_vf = 0
        w = self.uu.vf_write_reg
        if w != 0 and (self.lu.vf_read.get(w, 0) != 0 or self.lu.vf_write_reg == w):
            self.shadow_reg = w
            if self.lu.vf_write_reg == w:
                self.suppressed_lower_vf = w
        if self.i_bit:
            self.ctrl, self.target = ("", None)
        else:
            self.ctrl, self.target = lower_control(lower, pc, pc_mask)

    @property
    def upper_is_nop(self):
        op = self.upper & 0x3F
        if op < 0x3C:
            return False
        special = (self.upper & 3) | ((self.upper >> 4) & 0x7C)
        return special in (0x2F, 0x30)

    @property
    def lower_is_nop(self):
        return (not self.i_bit) and (self.lower == 0 or self.lower == 0x8000033C)

    @property
    def is_branch(self):
        return self.ctrl != ""


def decode_image(blob, base=0, pc_mask=0x3FFF):
    """Decode a byte image of VU micro memory into {pc: Pair}."""
    pairs = {}
    for offset in range(0, len(blob) - 7, 8):
        lo, up = struct.unpack_from("<II", blob, offset)
        pc = base + offset
        pairs[pc] = Pair(pc, lo, up, pc_mask)
    return pairs
