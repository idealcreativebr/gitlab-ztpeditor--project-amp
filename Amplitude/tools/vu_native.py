#!/usr/bin/env python3
"""Native-SIMD emitter for the VU1 recompiler (session 16).

    python vu_native.py --emit ../../ps2xRuntime/src/lib/vu/generated/ps2_vu1_native.cpp

vu_emit.py recovered the microcode's control flow but still ran every instruction through the
interpreter's execUpper/execLower, its flag machinery and a per-pair tick; #105 showed the cost is
the SEMANTICS, and session 16's profile put them at ~70% of the guest thread. This emitter writes
the semantics out as SSE, per overlay, into the same dispatch (`g_vuNativeOverlays`, selected by
PS2X_VU_NATIVE). The runtime half and the reasoning for each rule is in
ps2xRuntime/src/lib/vu/ps2_vu1_native.h; what is decided HERE, statically:

  * Which registers are locals: every VF/VI the overlay touches, plus ACC. Loaded once on entry,
    stored once on every exit.
  * Where the PS2 operand rule is applied. Each VF register (and ACC) may have a normalised shadow
    `nfN`; it is only maintained at writes where a later instruction can read the register as an
    FMAC-style operand - a backward liveness analysis over the pair graph. FMAC, MAX/MINI and ITOF
    results are already normalised, so their shadow is a copy; LQ/MFIR/FTOI/MR32 results pay one
    normalisation, once, at the load.
  * Which VI a branch reads: the value from before the previous pair wrote it (the interpreter's
    m_viBranchBackup), resolved per predecessor.
  * The flag schedule (native_flag_schedule): a flag write is immediate unless a reader of THAT
    register can follow within four cycles, in which case it goes through the interpreter's queue.
    MAC/status and CLIP are separate registers with separate readers, which vu_recomp's schedule
    lumped together - there an FMAC near an FCGET was queued for nothing. The cascade rule
    (a write behind a queued one must queue too) is enforced at run time instead: see
    `flagsQueued` in pair_body.

Semantics follow the INTERPRETER (the verify's reference), with the recompiler's one licence: a pair
never stalls. Within a pair the upper runs first, a lower that reads VF or flags sees the values
from before the pair, and the upper's VF/ACC write lands after the lower (the shadow rule).
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu_isa
import vudis
import vu_recomp
from vu_emit import Overlay, load_overlays, fnv1a64, pair_is_zero

PC_MASK = 0x3FFF
ACC = 32                    # register number used for ACC in the analyses

HERE = os.path.dirname(os.path.abspath(__file__))
AMPLITUDE = os.path.dirname(HERE)
DEFAULT_ELF = os.path.join(AMPLITUDE, "amp_ee.elf")
DEFAULT_OUT = os.path.join(os.path.dirname(AMPLITUDE), "ps2xRuntime", "src", "lib", "vu", "generated",
                           "ps2_vu1_native.cpp")


def sse_lanes(dest):
    return ((dest >> 3) & 1) | ((dest >> 1) & 2) | ((dest << 1) & 4) | ((dest << 3) & 8)


def imm11(instr):
    v = instr & 0x7FF
    return v - 0x800 if v & 0x400 else v


# ---------------------------------------------------------------------------------------------
# Decoding. Both decoders transcribe VU1Interpreter::execUpper / execLower; anything they do not
# cover returns kind "bail" and the pair is handed to the interpreter.


class Op(object):
    def __init__(self, kind, **kw):
        self.kind = kind
        self.nreads = set()     # registers read through the operand rule (VF 1..31, ACC)
        self.rawreads = set()   # VF registers read as raw bits
        self.write = None       # (reg, dest, "norm"|"raw"); reg 0 = discarded
        self.__dict__.update(kw)


FMAC_Q_I = {
    0x1C: ("mul", "q"), 0x1E: ("mul", "i"),
    0x20: ("add", "q"), 0x21: ("madd", "q"), 0x22: ("add", "i"), 0x23: ("madd", "i"),
    0x24: ("sub", "q"), 0x25: ("msub", "q"), 0x26: ("sub", "i"), 0x27: ("msub", "i"),
}
FMAC_FULL = {0x28: "add", 0x29: "madd", 0x2A: "mul", 0x2C: "sub", 0x2D: "msub"}
BC_FAMILY = ["add", "sub", "madd", "msub"]


def decode_upper(instr):
    op = instr & 0x3F
    dest = (instr >> 21) & 0xF
    ft = (instr >> 16) & 0x1F
    fs = (instr >> 11) & 0x1F
    fd = (instr >> 6) & 0x1F

    def fmac(arith, right, dst):
        o = Op("fmac", arith=arith, fs=fs, right=right, dst=dst, dest=dest)
        o.nreads.add(fs)
        if right[0] in ("bc", "vf"):
            o.nreads.add(right[1])
        if arith in ("madd", "msub"):
            o.nreads.add(ACC)
        o.write = (ACC if dst == "acc" else fd, dest, "norm")
        return o

    def minmax(which, right):
        o = Op("minmax", which=which, fs=fs, right=right, dest=dest)
        o.nreads.add(fs)
        if right[0] in ("bc", "vf"):
            o.nreads.add(right[1])
        o.write = (fd, dest, "norm")
        return o

    if op < 0x3C:
        if op <= 0x0F:
            return fmac(BC_FAMILY[op >> 2], ("bc", ft, op & 3), "vf")
        if op <= 0x17:
            return minmax("max" if op < 0x14 else "min", ("bc", ft, op & 3))
        if op <= 0x1B:
            return fmac("mul", ("bc", ft, op & 3), "vf")
        if op in FMAC_Q_I:
            arith, src = FMAC_Q_I[op]
            return fmac(arith, (src,), "vf")
        if op in (0x1D, 0x1F):
            return minmax("max" if op == 0x1D else "min", ("i",))
        if op in FMAC_FULL:
            return fmac(FMAC_FULL[op], ("vf", ft), "vf")
        if op in (0x2B, 0x2F):
            return minmax("max" if op == 0x2B else "min", ("vf", ft))
        return Op("bail", why="upper op 0x%02X" % op)

    sp = (instr & 3) | ((instr >> 4) & 0x7C)
    if sp <= 0x0F:
        return fmac(BC_FAMILY[sp >> 2], ("bc", ft, sp & 3), "acc")
    if sp <= 0x13:
        o = Op("itof", shift=[0, 4, 12, 15][sp & 3], fs=fs, dest=dest)
        o.rawreads.add(fs)
        o.write = (ft, dest, "norm")
        return o
    if sp <= 0x17:
        o = Op("ftoi", shift=[0, 4, 12, 15][sp & 3], fs=fs, dest=dest)
        o.nreads.add(fs)
        o.write = (ft, dest, "raw")
        return o
    if sp <= 0x1B:
        return fmac("mul", ("bc", ft, sp & 3), "acc")
    if sp in (0x1C, 0x1E):
        return fmac("mul", ("q" if sp == 0x1C else "i",), "acc")
    if sp == 0x1D:
        o = Op("abs", fs=fs, dest=dest)
        o.nreads.add(fs)
        o.write = (ft, dest, "norm")
        return o
    if sp == 0x1F:
        o = Op("clip", fs=fs, ft=ft)
        o.rawreads.update((fs, ft))
        return o
    if 0x20 <= sp <= 0x27:
        arith, src = FMAC_Q_I[sp]
        return fmac(arith, (src,), "acc")
    if sp in FMAC_FULL:
        return fmac(FMAC_FULL[sp], ("vf", ft), "acc")
    if sp in (0x2F, 0x30):
        return Op("nop")
    return Op("bail", why="upper special 0x%02X" % sp)


BRANCH_COND = {0x28: "ibeq", 0x29: "ibne", 0x2C: "ibltz", 0x2D: "ibgtz", 0x2E: "iblez", 0x2F: "ibgez"}
FLAG_TESTS = {0x10: "fceq", 0x12: "fcand", 0x13: "fcor", 0x14: "fseq", 0x16: "fsand", 0x17: "fsor",
              0x1C: "fcget"}


def decode_lower(instr):
    if instr == 0 or instr == 0x8000033C:
        return Op("nop")
    op_hi = (instr >> 25) & 0x7F
    dest = (instr >> 21) & 0xF
    vf_t = (instr >> 16) & 0x1F
    vf_s = (instr >> 11) & 0x1F
    vi_t = vf_t & 0xF
    vi_s = vf_s & 0xF
    vi_d = (instr >> 6) & 0xF

    if op_hi == 0x00:
        o = Op("lq", t=vf_t, s=vi_s, imm=imm11(instr), dest=dest)
        o.write = (vf_t, dest, "raw")
        return o
    if op_hi == 0x01:
        o = Op("sq", s=vf_s, t=vi_t, imm=imm11(instr), dest=dest)
        o.rawreads.add(vf_s)
        return o
    if op_hi == 0x04:
        return Op("ilw", t=vi_t, s=vi_s, imm=imm11(instr), dest=dest)
    if op_hi == 0x05:
        return Op("isw", t=vi_t, s=vi_s, imm=imm11(instr), dest=dest)
    if op_hi in (0x08, 0x09):
        imm = (instr & 0x7FF) | ((instr >> 10) & 0x7800)
        return Op("iaddiu" if op_hi == 0x08 else "isubiu", t=vi_t, s=vi_s, imm=imm)
    if op_hi in FLAG_TESTS:
        imm12 = (((instr >> 21) & 1) << 11) | (instr & 0x7FF)
        return Op(FLAG_TESTS[op_hi], t=vi_t, imm24=instr & 0xFFFFFF, imm12=imm12)
    if op_hi == 0x11:
        return Op("fcset", imm24=instr & 0xFFFFFF)
    if op_hi == 0x20:
        return Op("b")
    if op_hi == 0x21:
        return Op("bal", t=vi_t)
    if op_hi == 0x24:
        return Op("jr", s=vi_s)
    if op_hi == 0x25:
        return Op("jalr", s=vi_s, t=vi_t)
    if op_hi in BRANCH_COND:
        return Op(BRANCH_COND[op_hi], s=vi_s, t=vi_t)
    if op_hi != 0x40:
        return Op("bail", why="lower op 0x%02X" % op_hi)

    funct = instr & 0x3F
    if funct in (0x30, 0x31, 0x34, 0x35):
        return Op({0x30: "iadd", 0x31: "isub", 0x34: "iand", 0x35: "ior"}[funct], d=vi_d, s=vi_s, t=vi_t)
    if funct == 0x32:
        imm5 = (instr >> 6) & 0x1F
        if imm5 & 0x10:
            imm5 -= 0x20
        return Op("iaddi", t=vi_t, s=vi_s, imm=imm5)
    if funct < 0x3C:
        return Op("bail", why="lower funct 0x%02X" % funct)

    sp = (instr & 3) | ((instr >> 4) & 0x7C)
    if sp in (0x30, 0x31):
        o = Op("move" if sp == 0x30 else "mr32", t=vf_t, s=vf_s, dest=dest)
        o.rawreads.add(vf_s)
        o.write = (vf_t, dest, "raw")
        return o
    if sp in (0x34, 0x36):
        o = Op("lqi" if sp == 0x34 else "lqd", t=vf_t, s=vi_s, dest=dest)
        o.write = (vf_t, dest, "raw")
        return o
    if sp in (0x35, 0x37):
        o = Op("sqi" if sp == 0x35 else "sqd", s=vf_s, t=vi_t, dest=dest)
        o.rawreads.add(vf_s)
        return o
    if sp in (0x38, 0x39, 0x3A):
        o = Op({0x38: "div", 0x39: "sqrt", 0x3A: "rsqrt"}[sp], s=vf_s, t=vf_t,
               fsf=(instr >> 21) & 3, ftf=(instr >> 23) & 3)
        if sp != 0x39:
            o.nreads.add(vf_s)
        o.nreads.add(vf_t)
        return o
    if sp == 0x3B:
        return Op("waitq")
    if sp == 0x3C:
        o = Op("mtir", t=vi_t, s=vf_s, comp=(instr >> 21) & 3)
        o.rawreads.add(vf_s)
        return o
    if sp == 0x3D:
        o = Op("mfir", t=vf_t, s=vi_s, dest=dest)
        o.write = (vf_t, dest, "raw")
        return o
    if sp in (0x3E, 0x3F):
        return Op("ilwr" if sp == 0x3E else "iswr", t=vi_t, s=vi_s, dest=dest)
    if sp in (0x68, 0x69):
        return Op("xtop" if sp == 0x68 else "xitop", t=vi_t)
    if sp == 0x6C:
        return Op("xgkick", s=vi_s)
    return Op("bail", why="lower special 0x%02X" % sp)


STORES = ("sq", "sqi", "sqd", "isw", "iswr")
MEMORY_OPS = {"lq", "sq", "ilw", "isw", "lqi", "sqi", "lqd", "sqd", "ilwr", "iswr"}
VU1_ONLY_OPS = {"xgkick", "xtop", "xitop", "jr", "jalr"}
FLAG_READERS = ("fceq", "fcand", "fcor", "fseq", "fsand", "fsor", "fcget")
BRANCHES = ("b", "bal", "jr", "jalr") + tuple(BRANCH_COND.values())


class Native(object):
    """Everything the generator needs about one pair."""

    def __init__(self, pair):
        self.pair = pair
        self.up = decode_upper(pair.upper)
        if pair.i_bit:
            self.lo = Op("nop")
        else:
            self.lo = decode_lower(pair.lower)
        self.bail = None
        if pair.uu.reserved or pair.lu.reserved:
            self.bail = "reserved"
        elif pair_is_zero(pair):
            self.bail = "empty"
        elif self.up.kind == "bail":
            self.bail = self.up.why
        elif self.lo.kind == "bail":
            self.bail = self.lo.why

    @property
    def nreads(self):
        return (self.up.nreads | self.lo.nreads) - {0}

    def kills(self):
        """Registers every lane of which this pair overwrites (normalised-shadow liveness)."""
        out = set()
        for o in (self.up, self.lo):
            if o.write and o.write[0] != 0 and o.write[1] == 0xF:
                out.add(o.write[0])
        return out

    def writes(self):
        return [o.write for o in (self.up, self.lo) if o.write and o.write[0] != 0]


# ---------------------------------------------------------------------------------------------


STATUS_READERS = {0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B}   # FSEQ FSAND FSOR FMEQ FMAND FMOR
CLIP_READERS = {0x10, 0x12, 0x13, 0x1C}                 # FCEQ FCAND FCOR FCGET


def native_flag_schedule(pairs, covered):
    """pc -> (queue MAC/status write, queue CLIP write).

    A flag write lands four cycles after it issues, so a reader of the same register in the next
    three pairs must see the older value: such a write goes through the interpreter's queue, which
    lands it at the right cycle. Everything else commits at once. Conservative wherever control is
    unknown - an indirect jump, or leaving the overlay - exactly as vu_recomp.flag_schedule.
    The end of a program is NOT a reader: flushPipelines lands every queued write before the next
    program runs, so the next program sees the final values either way.
    """
    succ = vu_recomp.build_successors(pairs, covered)
    depth = vu_isa.FMAC_LATENCY - 1

    def op_hi(pair):
        if pair.i_bit or pair.lower_is_nop:
            return None
        return (pair.lower >> 25) & 0x7F

    def reader_within(pc, readers):
        frontier = {pc}
        for _ in range(depth):
            nxt = set()
            for p in frontier:
                for s in succ.get(p, ()):
                    if s is vu_recomp.UNKNOWN or s not in covered:
                        return True
                    if op_hi(pairs[s]) in readers:
                        return True
                    nxt.add(s)
            frontier = nxt
            if not frontier:
                break
        return False

    schedule = {}
    for pc in covered:
        pair = pairs[pc]
        writes_s = pair.uu.writes_flags
        writes_c = pair.uu.writes_clip or pair.lu.writes_clip
        queue_s = writes_s and reader_within(pc, STATUS_READERS)
        queue_c = writes_c and reader_within(pc, CLIP_READERS)
        if queue_s or queue_c:
            schedule[pc] = (queue_s, queue_c)
    return schedule


class NativeEmitter(object):
    def __init__(self, overlay, pairs, flag_immediate, out, debug=0, old_sync=False, defer=True,
                 defer_poison=False, general_defer=True):
        self.defer_poison = defer_poison
        # --straight-defer: only session 18's fall-through windows (the A/B for session 20's).
        self.general_defer = general_defer
        # --defer-poison-branching: land only the session-20 branching deferrals a pair early -
        # the positive control for them alone. Never ship it.
        self.poison_branching = False
        self.debug = debug
        # --old-sync: session 16's clock handling (a sync before every store during a kick, and a
        # sync plus queueQ at every DIV/SQRT/RSQRT and every due Q/flag read), for A/B builds.
        self.old_sync = old_sync
        # --no-defer: FMAC flag writes a reader must not see yet go through the interpreter's
        # queue (session 16) instead of the static delay in flag_deferral().
        self.defer = defer and not old_sync
        self.o = overlay
        self.pairs = pairs
        self.imm = flag_immediate
        self.out = out
        self.base = overlay.vu_address
        self.end = overlay.end
        self.pcs = list(range(self.base, self.end, 8))
        self.nat = {pc: Native(pairs[pc]) for pc in self.pcs}
        self.notes = []
        self.bails = {}
        # Session 33: MAC-flag elision - allowed for the whole microcode by emit()
        # (mac_elision_allowed), decided per overlay in analyse(), per FMAC by mac_liveness().
        self.mac_elide_allowed = False
        self.mac_elide = False
        self.mac_live = set()
        self.mac_elided = 0  # FMACs emitted without MAC flags (report)

    def w(self, text=""):
        self.out.append(text)

    def in_range(self, pc):
        return self.base <= pc < self.end

    def label(self, pc):
        return "L_%04X" % pc

    # --- structure (as vu_emit.Emitter) ----------------------------------------------------
    def structure(self):
        delay_slots = set()
        targets = set()
        for pc in self.pcs:
            pair = self.pairs[pc]
            if pair.is_branch or pair.e_bit:
                delay_slots.add((pc + 8) & PC_MASK)
            if pair.target is not None and self.in_range(pair.target):
                targets.add(pair.target)
        orphans = []
        pending = sorted(delay_slots & targets)
        seen = set()
        while pending:
            pc = pending.pop(0)
            if pc in seen or not self.in_range(pc):
                continue
            seen.add(pc)
            orphans.append(pc)
            nxt = (pc + 8) & PC_MASK
            if nxt in delay_slots and self.in_range(nxt):
                pending.append(nxt)
        self.delay_slots = delay_slots
        self.orphans = orphans
        self.orphan_set = set(orphans)
        self.entries = [pc for pc in self.pcs if pc not in delay_slots or pc in self.orphan_set]

        # Which pairs are unit-bailed: a branch or E pair whose delay slot cannot be emitted.
        for pc in self.pcs:
            n = self.nat[pc]
            pair = self.pairs[pc]
            if n.bail:
                self.bails[pc] = n.bail
                continue
            if pair.e_bit or pair.is_branch:
                delay = (pc + 8) & PC_MASK
                if not self.in_range(delay):
                    self.bails[pc] = "delay slot outside the overlay"
                    continue
                dp = self.pairs[delay]
                if dp.is_branch or dp.e_bit or self.nat[delay].bail:
                    self.bails[pc] = "delay slot is a branch, an E bit or unsupported"

    # --- analyses ---------------------------------------------------------------------------
    def analyse(self):
        covered = set(self.pcs)
        succ = vu_recomp.build_successors(self.pairs, covered)
        self.raw_succ = succ
        entries = set(self.entries)
        # UNKNOWN (an indirect jump's delay slot) goes back through the dispatch switch.
        self.succ = {}
        for pc in self.pcs:
            out = set()
            for s in succ.get(pc, ()):
                if s is vu_recomp.UNKNOWN:
                    out |= entries
                elif s in covered:
                    out.add(s)
            self.succ[pc] = out
        self.preds = {pc: set() for pc in self.pcs}
        for pc, out in self.succ.items():
            for s in out:
                self.preds[s].add(pc)

        # Backward liveness of the normalised shadows. A bail pair hands its state to the
        # interpreter as raw registers, so nothing is live into it.
        live_in = {pc: set() for pc in self.pcs}
        changed = True
        while changed:
            changed = False
            for pc in reversed(self.pcs):
                if pc in self.bails:
                    continue
                n = self.nat[pc]
                lo = set()
                for s in self.succ[pc]:
                    lo |= live_in[s]
                new = n.nreads | (lo - n.kills())
                if new != live_in[pc]:
                    live_in[pc] = new
                    changed = True
        self.live_in = live_in
        self.live_out = {}
        for pc in self.pcs:
            lo = set()
            for s in self.succ[pc]:
                lo |= live_in[s]
            self.live_out[pc] = lo
        self.entry_live = set()
        for pc in self.entries:
            self.entry_live |= live_in[pc]

        # VI branch backups: a branch reads the VI value from before the pair that executed just
        # before it, if that pair wrote the register through an op that delays the next branch.
        self.arms = {}
        for pc in self.pcs:
            lu = self.pairs[pc].lu
            if pc in self.bails or self.pairs[pc].i_bit:
                continue
            mask = lu.vi_write & 0xFFFE
            if lu.delays_next_branch_read and mask:
                self.arms[pc] = (mask & -mask).bit_length() - 1
        self.backup_regs = {}
        for pc in self.pcs:
            pair = self.pairs[pc]
            if not pair.is_branch or pc in self.bails:
                continue
            reads = {r for r in range(1, 16) if pair.lu.vi_read & (1 << r)}
            regs = {self.arms[q] for q in self.preds[pc] if q in self.arms} & reads
            if regs:
                self.backup_regs[pc] = regs
        self.sets_bk = {}
        for pc in self.pcs:
            regs = set()
            for s in self.succ[pc]:
                regs |= self.backup_regs.get(s, set())
            if regs:
                self.sets_bk[pc] = regs
        self.bk_regs = set()
        for regs in self.backup_regs.values():
            self.bk_regs |= regs

        # Registers the function touches.
        vf = set()
        vf_written = set()
        vi = set()
        vi_written = set()
        for pc in self.pcs:
            if pc in self.bails:
                continue
            n = self.nat[pc]
            for o in (n.up, n.lo):
                vf |= o.nreads | o.rawreads
                if o.write:
                    vf.add(o.write[0])
                    vf_written.add(o.write[0])
            lu = self.pairs[pc].lu
            for r in range(1, 16):
                if lu.vi_read & (1 << r) or lu.vi_write & (1 << r):
                    vi.add(r)
                if lu.vi_write & (1 << r):
                    vi_written.add(r)
        vf.discard(0)
        vf_written.discard(0)
        self.acc = ACC in vf
        self.acc_written = ACC in vf_written
        vf.discard(ACC)
        vf_written.discard(ACC)
        self.vf = sorted(vf)
        self.vf_written = sorted(vf_written)
        self.vi_regs = sorted(vi)
        self.vi_written = sorted(vi_written)
        self.nf = sorted(r for r in set().union(*[self.nat[pc].nreads for pc in self.pcs
                                                   if pc not in self.bails]) if r != ACC)
        self.nacc = any(ACC in self.nat[pc].nreads for pc in self.pcs if pc not in self.bails)
        self.flag_deferral()
        kinds = {self.nat[pc].lo.kind for pc in self.pcs if pc not in self.bails}
        self.uses_memory = bool(kinds & MEMORY_OPS)
        # VU0 can run it too: no VU memory, no PATH1, no VIF TOP, no indirect jump (its PC mask
        # differs), and nothing handed to the interpreter.
        self.vu0_safe = not (kinds & (MEMORY_OPS | VU1_ONLY_OPS)) and not self.bails
        # Session 33: VU0's flags are the EE's to read too (CFC2, sticky bits included), so an overlay
        # VU0 may run keeps computing every flag.
        self.mac_elide = self.mac_elide_allowed and not self.vu0_safe
        if self.mac_elide:
            self.mac_live = self.mac_liveness()

    def mac_liveness(self):
        """Session 33: the pairs AFTER which the current MAC flags (status bits 0-3) can still be
        read - by an FSAND/FSEQ/FSOR, or by whatever runs once the program leaves this code (an E bit's
        end, a jump out of the overlay, a bail: the next program's first FSAND may read them - Amplitude's
        0x0B60 does, on its first pair). A Budget exit is not a read: the run resumes at the branch
        target with the flags it left in the state, which is exactly the successor edge. An FMAC whose
        flag write is immediate overwrites them; a queued or deferred one is treated as not overwriting
        (conservative). An FMAC not in the returned set computes no MAC flags (pair_body)."""
        covered = set(self.pcs)

        def kills(pc):
            up = self.nat[pc].up
            if up.kind != "fmac" or up.dest == 0:
                return False
            return not self.imm.get(pc, (False, False))[0] and pc not in self.deferred

        def reads(pc):
            return self.nat[pc].lo.kind in ("fseq", "fsand", "fsor")

        def leaves(pc):
            raw = self.raw_succ.get(pc, set())
            return (not raw) or any(s is not vu_recomp.UNKNOWN and s not in covered for s in raw)

        live_in = {pc: False for pc in self.pcs}
        changed = True
        while changed:
            changed = False
            for pc in reversed(self.pcs):
                if pc in self.bails:
                    new = True
                else:
                    out = leaves(pc) or any(live_in[s] for s in self.succ[pc])
                    new = reads(pc) or (out and not kills(pc))
                if new != live_in[pc]:
                    live_in[pc] = new
                    changed = True
        return {pc for pc in self.pcs
                if pc in self.bails or leaves(pc) or any(live_in[s] for s in self.succ[pc])}

    def flag_deferral(self):
        """THE STATIC FLAG DELAY (session 18). An FMAC's MAC/status write lands four cycles after
        it issues, so a status reader (FSAND/FSEQ/FSOR) in the next three pairs must not see it.
        native_flag_schedule sent such writes through the interpreter's queue - a full sync plus
        an out-of-line queueFmacFlags each, and a sync again at the reader: in VU0's 0x0AB0
        (three SUBw.w VF00 range tests read by FSAND four pairs later) that was ~2/3 of the
        program's cost. Where the four pairs from the write fall straight through - no branch,
        E bit or bail, one successor each - the landing point is static: the write goes to locals
        (dm_/dp_ + pend_) and pair P+4 commits it at its top, exactly where commitReadyPipelines
        would. `pend_` makes the commit safe against any entry into the window from elsewhere
        (a jump there happens only while nothing is pending, since the window has no exit).

        Order. A later write inside the window is either deferred too (it commits after this one,
        at its own P+4), queued on the interpreter (it lands at a sync after P+4), or IMMEDIATE -
        it already set fMac, and it is the newer value, so this commit only ORs its sticky bits
        and leaves fMac alone (`keep_mac`). The interpreter would show this write's MAC between
        P+4 and the later one's landing, but an immediate write has no reader within three pairs,
        so nothing can look there. The runtime rule still applies on top: with anything already
        on the interpreter's queue, a write joins it."""
        self.deferred = set()
        self.defer_at = {}
        self.keep_mac = set()
        self.keep_at = {}  # (write pc, landing pc or "exit") -> keep fMac (branching windows)
        self.deferred_general = set()
        self.budget_hold = {}
        if not self.defer:
            return

        def nxt(pc):
            return (pc + 8) & PC_MASK

        def straight(p):
            # Pairs p+1..p+4 run, in order, whenever p does: p..p+2 fall through (no branch, E bit
            # or bail); p+3 may branch or end the program, because p+4 is then its delay slot,
            # which runs either way (and pair_body emits the commit into every copy of it).
            cur = p
            for k in range(4):
                pair = self.pairs[cur]
                if cur in self.bails or (k < 3 and (pair.e_bit or pair.is_branch)):
                    return False
                after = nxt(cur)
                if not self.in_range(after) or self.succ.get(cur) != {after}:
                    return False
                cur = after
            return cur not in self.bails  # the commit lives in pair P+4's body

        def window(p):
            return [(p + 8 * k) & PC_MASK for k in (1, 2, 3)]

        def levels_of(p):
            """THE WINDOW ACROSS BRANCHES (session 20). straight() needs four pairs that fall
            through; Amplitude's lighting loop (0x0360/0x0B60) tests a SUBx.w VF00 range check with
            FSAND four pairs later, across the loop's own IBGTZ - so that write went through the
            interpreter's queue, and the runtime cascade rule then queued EVERY following FMAC of
            the loop (each lands behind a queued one): ~37% of the VU1 worker in heavy scenes, in
            commitReadyPipelines / updateFmacFlags / queueFmacFlags / syncTo.

            Every pair costs exactly one cycle here, so "four cycles after P" is "four steps along
            any path from P". The pairs at step 4 on every path land the write (pend_ as before);
            returns the steps [1..4] as sets, or None when that is not a fixed point in time: a pair
            reachable at two distances, P inside its own window, a bail, an orphan, an indirect
            jump, or an exit before step 4 - leaving the overlay or the end of a program. An exit
            exactly between step 3 and step 4 is allowed: the write is due there, and the epilogue
            commits it. The budget check a backward branch makes after its delay slot is only a
            safety cap (65,536 cycles per run; programs end long before), so inside a window it is
            simply held while the write is pending (`holds`: branch pc -> writes) - the loop then
            yields at a later back-edge instead. Without that the FMACs just before a loop's
            back-edge (0x05B8-0x05C8) could not be deferred, and they cascade the same way."""
            levels = [{p}]
            holds = set()
            for d in range(1, 5):
                nxt = set()
                for q in levels[-1]:
                    pair = self.pairs[q]
                    if q in self.bails or q in self.orphan_set or pair.ctrl in ("jr", "jalr"):
                        return None
                    prev = (q - 8) & PC_MASK
                    prev_pair = self.pairs.get(prev) if self.in_range(prev) else None
                    if (d != 4 and prev_pair is not None and prev_pair.is_branch and
                            prev_pair.target is not None and prev_pair.target <= prev):
                        holds.add(prev)  # a budget check after this delay slot, before step 4
                    raw = self.raw_succ.get(q, set())
                    if not raw and d != 4:
                        return None  # the program ends before step 4
                    for s in raw:
                        if s is vu_recomp.UNKNOWN or not self.in_range(s):
                            if d != 4:
                                return None
                            continue
                        nxt.add(s)
                levels.append(nxt)
            seen = set()
            for d in range(1, 5):
                if levels[d] & seen:
                    return None
                seen |= levels[d]
            if any(p in levels[d] for d in (1, 2, 3)):
                return None
            if any(q in self.bails for q in levels[4]):
                return None
            # keep_mac, per landing: a newer IMMEDIATE write inside the window already set fMac, so
            # the commit must only OR the sticky bits - but with branches that write may be on
            # some paths to a landing and not on others. Walk the paths (at most 2^4): each landing
            # (and the epilogue, "exit") must agree, or the write stays queued.
            keep = {}
            paths = [[p]]
            for d in range(1, 5):
                grown = []
                for path in paths:
                    raw = self.raw_succ.get(path[-1], set())
                    ends = [s for s in raw if s is vu_recomp.UNKNOWN or not self.in_range(s)] or ([] if raw else [None])
                    last = path[-1]
                    prev = (last - 8) & PC_MASK
                    prev_pair = self.pairs.get(prev) if self.in_range(prev) else None
                    if (prev_pair is not None and prev_pair.is_branch and prev_pair.target is not None and
                            prev_pair.target <= prev):
                        ends.append("budget")  # the back-edge may yield right here, write due
                    if d == 4 and ends:
                        grown.append(path + ["exit"])
                    grown.extend(path + [s] for s in raw if s is not vu_recomp.UNKNOWN and self.in_range(s))
                paths = grown
            for path in paths:
                newer = any(q in writers and q not in queued for q in path[1:4])
                if keep.setdefault(path[4], newer) != newer:
                    return None
            return levels[1:], holds, keep

        writers = {pc for pc in self.pcs if pc not in self.bails and self.nat[pc].up.kind == "fmac"
                   and self.nat[pc].up.dest != 0 and self.pairs[pc].uu.writes_flags}
        queued = {pc for pc in writers if self.imm.get(pc, (False, False))[0]}
        self.deferred = {pc for pc in queued if straight(pc)}
        # --defer-poison: land every deferred write a pair EARLY - the positive control for
        # PS2X_VU_RECOMP_VERIFY (a status reader three pairs on then sees it). Never ship it.
        land = 24 if self.defer_poison else 32
        for p in sorted(self.deferred):
            self.defer_at.setdefault((p + land) & PC_MASK, []).append(p)
            if any(q in writers and q not in queued for q in window(p)):
                self.keep_mac.add(p)
        self.deferred_general = set()
        if not self.general_defer:
            return
        for p in sorted(queued - self.deferred):
            found = levels_of(p)
            if found is None:
                continue
            levels, holds, keep = found
            for at, k in keep.items():
                self.keep_at[(p, at)] = k
            for b in holds:
                self.budget_hold.setdefault(b, set()).add(p)
            self.deferred.add(p)
            self.deferred_general.add(p)
            for q in (levels[2] if (self.defer_poison or self.poison_branching) else levels[3]):
                self.defer_at.setdefault(q, []).append(p)

    # --- operand spelling -------------------------------------------------------------------
    @staticmethod
    def raw(r):
        return "vun::vf0()" if r == 0 else "vf%d" % r

    @staticmethod
    def norm(r):
        if r == ACC:
            return "VUN_NF(nacc, acc)"
        return "vun::vf0()" if r == 0 else "VUN_NF(nf%d, vf%d)" % (r, r)

    def bcn(self, r, lane):
        if r == 0:
            return "_mm_set1_ps(1.0f)" if lane == 3 else "_mm_setzero_ps()"
        return "vun::bc<%d>(VUN_NF(nf%d, vf%d))" % (lane, r, r)

    def right(self, spec):
        if spec[0] == "bc":
            return self.bcn(spec[1], spec[2])
        if spec[0] == "vf":
            return self.norm(spec[1])
        if spec[0] == "q":
            return "vun::N(_mm_set1_ps(st.q))"
        return "vun::N(_mm_set1_ps(st.i))"

    @staticmethod
    def vi(r):
        return "0" if r == 0 else "vi%d" % r

    def vi_branch(self, pc, r):
        if r == 0:
            return "0"
        if r in self.backup_regs.get(pc, ()):
            return "(bkv%d ? bk%d : vi%d)" % (r, r, r)
        return "vi%d" % r

    # --- writes -----------------------------------------------------------------------------
    def assign(self, reg, dest, value, kind, pc, lines, ind):
        """Write `value` (already the full new register or the lanes to blend) into reg."""
        if reg == 0:
            return
        lanes = sse_lanes(dest)
        name = "acc" if reg == ACC else "vf%d" % reg
        shadow = "nacc" if reg == ACC else "nf%d" % reg
        lines.append(ind + "%s = vun::blend<%d>(%s, %s);" % (name, lanes, name, value))
        if reg in self.live_out[pc]:
            if kind == "norm":
                lines.append(ind + "%s = vun::blend<%d>(%s, %s);" % (shadow, lanes, shadow, value))
            else:
                lines.append(ind + "%s = vun::N(%s);" % (shadow, name))

    def deferred_commit(self, p, at=None):
        prod = " fProdOr |= dp_%04X;" % p if self.nat[p].up.arith in ("madd", "msub") else ""
        keep = self.keep_at.get((p, at), False) if p in self.deferred_general else p in self.keep_mac
        mac = "" if keep else " fMac = dm_%04X;" % p
        return "if (pend_%04X) { pend_%04X = false;%s fMacOr |= dm_%04X;%s }" % (p, p, mac, p, prod)

    # --- one pair ---------------------------------------------------------------------------
    def pair_body(self, pc, ind="        "):
        """Statements for one pair, including its cycle. Branch decisions are left in locals
        named after the pair (`tk_XXXX`, `jt_XXXX`), declared by the caller."""
        pair = self.pairs[pc]
        n = self.nat[pc]
        up, lo = n.up, n.lo
        queue_s, queue_c = self.imm.get(pc, (False, False))
        L = []

        up_flags = up.kind == "fmac" and up.dest != 0
        up_clip = up.kind == "clip"
        lo_flag_read = lo.kind in FLAG_READERS
        lo_flag_write = lo.kind == "fcset"
        reads_q = (up.kind == "fmac" and up.right[0] == "q")
        deferred = pc in self.deferred
        # A deferred flag write from four pairs back lands here, before this pair reads anything.
        for p in self.defer_at.get(pc, ()):
            L.append(ind + self.deferred_commit(p, pc))
        if lo_flag_read or reads_q:
            if self.old_sync:
                L.append(ind + "if (VUA::readyMin(vu) <= cyc) VUN_SYNC();")
            else:
                # Usually the only thing due is the Q a DIV queued: commit that in place.
                L.append(ind + "if (VUA::readyMin(vu) <= cyc) { if (VUA::fdivOnlyDue(vu, cyc)) VUN_COMMIT_Q(); else VUN_SYNC(); }")
        # An immediate flag write must not be overtaken by an older queued one still in flight
        # (issued by the previous three pairs - possibly in another overlay, or before a resume).
        # So: if anything is queued, commit what is due, and queue this write too if some entry is
        # still pending. That is the static schedule's cascade rule, checked where it can be.
        guarded = (up_flags and (not queue_s or deferred)) or ((up_clip or lo_flag_write) and not queue_c)
        fb = "fb_%04X" % pc
        if guarded:
            L.append(ind + "bool %s = false;" % fb)
            L.append(ind + "if (VUA::flagsQueued(vu)) { VUN_SYNC(); %s = VUA::flagsQueued(vu); }" % fb)

        arm = self.arms.get(pc)
        if arm is not None and arm in self.sets_bk.get(pc, ()):
            L.append(ind + "const int32_t old%d_%04X = vi%d;" % (arm, pc, arm))

        # Branch decision, from the VI values before this pair (the upper cannot touch VI).
        k = lo.kind
        if k in BRANCH_COND.values():
            a = "(int16_t)%s" % self.vi_branch(pc, lo.s)
            b = "(int16_t)%s" % self.vi_branch(pc, lo.t)
            cond = {"ibeq": "%s == %s" % (a, b), "ibne": "%s != %s" % (a, b),
                    "ibltz": "%s < 0" % a, "ibgtz": "%s > 0" % a,
                    "iblez": "%s <= 0" % a, "ibgez": "%s >= 0" % a}[k]
            L.append(ind + "tk_%04X = %s;" % (pc, cond))
        elif k in ("jr", "jalr"):
            L.append(ind + "jt_%04X = ((uint32_t)(uint16_t)%s * 8u) & 0x3FFFu;" % (pc, self.vi_branch(pc, lo.s)))

        # ---- upper: compute (commit comes after the lower) ----
        commit_up = []   # VF/ACC write, after the lower
        flag_up = []     # flag commit
        if up.kind == "fmac":
            s = self.norm(up.fs)
            t = self.right(up.right)
            L.append(ind + "{")
            L.append(ind + "    const __m128 us = %s;" % s)
            L.append(ind + "    const __m128 ut = %s;" % t)
            lanes = sse_lanes(up.dest)
            kind = {"add": "kVuFmacAdd", "sub": "kVuFmacSub", "mul": "kVuFmacMul",
                    "madd": "kVuFmacMadd", "msub": "kVuFmacMsub"}[up.arith]
            acc_in = self.norm(ACC) if up.arith in ("madd", "msub") else "_mm_setzero_ps()"
            if up.arith in ("add", "sub"):
                L.append(ind + "    ur = _mm_%s_ps(us, ut);" % up.arith)
                test = "vun::addFlags<%d>(ur, um)" % lanes
                L.append(ind + "    upm = 0u;")
            elif up.arith == "mul":
                L.append(ind + "    ur = _mm_mul_ps(us, ut);")
                test = "vun::mulFlags<%d>(ur, vun::zeroOperand(us, ut), um)" % lanes
                L.append(ind + "    upm = 0u;")
            else:
                L.append(ind + "    const __m128 up = _mm_mul_ps(us, ut);")
                L.append(ind + "    ur = _mm_%s_ps(%s, up);" % ("add" if up.arith == "madd" else "sub", self.norm(ACC)))
                test = "vun::maddFlags<%d>(ur, up, vun::zeroOperand(us, ut), um, upm)" % lanes
            # Session 33: MAC-flag elision (mac_liveness). A write nothing can read keeps only the
            # special-value test that makes the RESULT exact; the slow path still computes its flags,
            # and so does the rare cascade case (fb), which queues this write after all.
            elided = (self.mac_elide and up.dest != 0 and not queue_s and not deferred
                      and pc not in self.mac_live)
            if up.dest != 0:
                if elided:
                    self.mac_elided += 1
                    fast = (test.replace("addFlags", "addFast").replace("mulFlags", "mulFast")
                            .replace("maddFlags", "maddFast").replace(", um, upm)", ")").replace(", um)", ")"))
                    L.append(ind + "    if (!VUN_FAST(%s))" % fast)
                    L.append(ind + "        ur = VUA::fmacSlow(vu, %s, %s, us, ut, ur, 0x%Xu, um, upm);"
                             % (kind, acc_in, up.dest))
                    L.append(ind + "    else if (%s)" % fb)
                    L.append(ind + "        (void)%s; // the cascade rule queues this write: it needs the flags" % test)
                else:
                    L.append(ind + "    if (!VUN_FAST(%s))" % test)
                    L.append(ind + "        ur = VUA::fmacSlow(vu, %s, %s, us, ut, ur, 0x%Xu, um, upm);"
                             % (kind, acc_in, up.dest))
            L.append(ind + "}")
            reg = ACC if up.dst == "acc" else up.write[0]
            if reg != 0 and up.dest != 0:
                name = "acc" if reg == ACC else "vf%d" % reg
                L.append(ind + "uw = vun::blend<%d>(%s, ur);" % (lanes, name))
                commit_up.append(("uw", reg, up.dest, "norm", True))
            if up.dest != 0:
                queue = ("VUN_SYNC_THEN(VUA::queueFmacFlags(vu, vun::macOrder(um), 0x%Xu, vun::curOf(upm)));"
                         % up.dest)
                if deferred:
                    now = "{ dm_%04X = um;%s pend_%04X = true; }" % (
                        pc, " dp_%04X = upm;" % pc if up.arith in ("madd", "msub") else "", pc)
                elif up.arith in ("madd", "msub"):
                    now = "{ fMac = um; fMacOr |= um; fProdOr |= upm; }"
                else:
                    now = "{ fMac = um; fMacOr |= um; }"
                if elided:
                    now = "{ }"
                elif self.mac_elide and not deferred:
                    now = "{ fMac = um; }"  # the sticky bits are never read (mac_elision_allowed)
                if queue_s and not deferred:
                    flag_up.append(ind + queue)
                else:
                    flag_up.append(ind + "if (%s) %s" % (fb, queue))
                    flag_up.append(ind + "else %s" % now)
        elif up.kind == "minmax":
            fn = "_mm_max_ps" if up.which == "max" else "_mm_min_ps"
            L.append(ind + "ur = %s(%s, %s);" % (fn, self.norm(up.fs), self.right(up.right)))
            self._upper_value_commit(up, "ur", "norm", L, commit_up, ind)
        elif up.kind == "itof":
            L.append(ind + "ur = vun::itof<%d>(%s);" % (up.shift, self.raw(up.fs)))
            self._upper_value_commit(up, "ur", "norm", L, commit_up, ind)
        elif up.kind == "ftoi":
            L.append(ind + "ur = vun::ftoi<%d>(%s);" % (up.shift, self.norm(up.fs)))
            self._upper_value_commit(up, "ur", "raw", L, commit_up, ind)
        elif up.kind == "abs":
            L.append(ind + "ur = _mm_and_ps(%s, vun::f32(0x7FFFFFFFu));" % self.norm(up.fs))
            self._upper_value_commit(up, "ur", "norm", L, commit_up, ind)
        elif up.kind == "clip":
            L.append(ind + "{")
            L.append(ind + "    const uint32_t cj = vun::clip(%s, %s);" % (self.raw(up.fs), self.raw(up.ft)))
            L.append(ind + "    PS2X_VU_COUNT(++ps2xgfx::g_census.clipTotal); // TEMP diag (PS2X_VU_CENSUS builds only)")
            L.append(ind + "    if (cj != 0u) PS2X_VU_COUNT(++ps2xgfx::g_census.clipOutside);")
            L.append(ind + "    ucj = cj;")
            L.append(ind + "}")
            queue = "VUN_SYNC_THEN(VUA::queueClipFlags(vu, ucj));"
            if queue_c:
                flag_up.append(ind + queue)
            else:
                flag_up.append(ind + "if (%s) %s" % (fb, queue))
                flag_up.append(ind + "else { fWork = ((fWork << 6) | ucj) & 0xFFFFFFu; fClip = fWork; }")

        if pair.i_bit:
            bits = pair.lower
            f = struct.unpack("<f", struct.pack("<I", bits))[0]
            # normalizeOperand at generation time
            e = (bits >> 23) & 0xFF
            if e == 0:
                bits &= 0x80000000
            elif e == 0xFF:
                bits = (bits & 0x80000000) | 0x7F7FFFFF
            lower_lines = [ind + "st.i = _mm_cvtss_f32(vun::f32(0x%08Xu)); // %g" % (bits, f)]
        else:
            lower_lines = self.lower_body(pc, lo, ind)

        # A lower that READS flags sees them from before this pair; one that WRITES them lands after
        # the upper's (FCSET after CLIP: the working clip is the FCSET value).
        if lo_flag_read:
            L.extend(lower_lines)
            L.extend(flag_up)
        else:
            L.extend(flag_up)
            L.extend(lower_lines)

        for value, reg, dest, kind, _ in commit_up:
            name = "acc" if reg == ACC else "vf%d" % reg
            L.append(ind + "%s = %s;" % (name, value))
            if reg in self.live_out[pc]:
                shadow = "nacc" if reg == ACC else "nf%d" % reg
                if kind == "norm" and not pair.shadow_reg:
                    L.append(ind + "%s = vun::blend<%d>(%s, ur);" % (shadow, sse_lanes(dest), shadow))
                else:
                    L.append(ind + "%s = vun::N(%s);" % (shadow, name))

        # Hand the branch in the next pair the VI value from before this pair's write.
        for r in sorted(self.sets_bk.get(pc, ())):
            if arm == r:
                L.append(ind + "bk%d = old%d_%04X; bkv%d = true;" % (r, r, pc, r))
            else:
                L.append(ind + "bkv%d = false;" % r)
        L.append(ind + "++cyc;")
        if self.debug == 3:
            L.append(ind + "if (g_vuTraceArmed)")
            L.append(ind + "{")
            L.append(ind + "    VUN_SYNC();")
            L.append(ind + "    if (VU1State *t_ = VUA::traceNative(vu, 0x%04Xu))" % pc)
            L.append(ind + "    {")
            for r in self.vf:
                L.append(ind + "        _mm_storeu_ps(t_->vf[%d], vf%d);" % (r, r))
            if self.acc:
                L.append(ind + "        _mm_storeu_ps(t_->acc, acc);")
            for r in self.vi_regs:
                L.append(ind + "        t_->vi[%d] = vi%d;" % (r, r))
            L.append(ind + "        t_->status = vun::status(fMac, fMacOr, fProdOr, fBase);")
            L.append(ind + "        t_->mac = vun::macOrder(fMac);")
            L.append(ind + "        t_->clip = fClip;")
            L.append(ind + "    }")
            L.append(ind + "}")
        return L

    def _upper_value_commit(self, up, value, kind, L, commit_up, ind):
        reg = up.write[0]
        if reg == 0 or up.dest == 0:
            return
        L.append(ind + "uw = vun::blend<%d>(vf%d, %s);" % (sse_lanes(up.dest), reg, value))
        commit_up.append(("uw", reg, up.dest, kind, False))

    def lower_body(self, pc, lo, ind):
        L = []
        k = lo.kind
        vi = self.vi

        def addr(base_reg, imm):
            if base_reg == 0:
                return "0x%04Xu" % ((imm << 4) & 0x3FF0)
            return "(((uint32_t)(%s + (%d)) << 4) & 0x3FF0u)" % (vi(base_reg), imm)

        def addr_reg(base_reg):
            if base_reg == 0:
                return "0x0000u"
            return "(((uint32_t)%s << 4) & 0x3FF0u)" % vi(base_reg)

        def store(addr_expr, body):
            """A VU-memory store. `body` writes through `sa`, the store's qword address. PATH1
            reads VU memory while a kick is in flight, so it has to catch up first - but only a
            store into the part of the packet it has not copied yet can change what it sends
            (VUA::kickHit), and such a store may rewrite a GIFtag, so the guard is re-walked."""
            L.append(ind + "{")
            L.append(ind + "    const uint32_t sa = %s;" % addr_expr)
            if self.old_sync:
                L.append(ind + "    if (VUA::kicking(vu)) VUN_SYNC();")
                L.extend(ind + "    " + line for line in body)
            else:
                L.append(ind + "    const bool kh = VUA::kickHit(vu, sa);")
                L.append(ind + "    if (kh) VUN_SYNC();")
                L.extend(ind + "    " + line for line in body)
                L.append(ind + "    if (kh) VUA::kickGuardUpdate(vu);")
            L.append(ind + "}")

        def write_vf(reg, dest, value):
            self.assign(reg, dest, value, "raw", pc, L, ind)

        def set_vi(reg, expr):
            if reg != 0:
                L.append(ind + "%s = %s;" % (vi(reg), expr))

        if k in ("nop", "waitq", "b") or k in BRANCH_COND.values() or k == "jr":
            return L
        if k == "lq":
            if lo.t != 0:
                write_vf(lo.t, lo.dest, "vun::load(mem, %s)" % addr(lo.s, lo.imm))
        elif k == "sq":
            store(addr(lo.t, lo.imm), ["vun::store<%d>(mem, sa, %s);" % (sse_lanes(lo.dest), self.raw(lo.s))])
        elif k in ("ilw", "ilwr"):
            comp = 0 if lo.dest & 8 else 1 if lo.dest & 4 else 2 if lo.dest & 2 else 3
            a = addr(lo.s, lo.imm) if k == "ilw" else addr_reg(lo.s)
            set_vi(lo.t, "(int32_t)(int16_t)(vun::loadWord(mem, %s + %du) & 0xFFFFu)" % (a, comp * 4))
        elif k in ("isw", "iswr"):
            a = addr(lo.s, lo.imm) if k == "isw" else addr_reg(lo.s)
            body = ["const uint32_t v = (uint32_t)(uint16_t)(%s & 0xFFFF);" % vi(lo.t)]
            for c in range(4):
                if lo.dest & (8 >> c):
                    body.append("vun::storeWord(mem, sa + %du, v);" % (c * 4))
            store(a, body)
        elif k == "iaddiu":
            set_vi(lo.t, "(int16_t)(%s + %d)" % (vi(lo.s), lo.imm))
        elif k == "isubiu":
            set_vi(lo.t, "(int16_t)(%s - %d)" % (vi(lo.s), lo.imm))
        elif k == "iaddi":
            set_vi(lo.t, "(int16_t)(%s + (%d))" % (vi(lo.s), lo.imm))
        elif k == "iadd":
            set_vi(lo.d, "(int16_t)(%s + %s)" % (vi(lo.s), vi(lo.t)))
        elif k == "isub":
            set_vi(lo.d, "(int16_t)(%s - %s)" % (vi(lo.s), vi(lo.t)))
        elif k == "iand":
            set_vi(lo.d, "%s & %s" % (vi(lo.s), vi(lo.t)))
        elif k == "ior":
            set_vi(lo.d, "%s | %s" % (vi(lo.s), vi(lo.t)))
        elif k == "fceq":
            set_vi(1, "(fClip & 0xFFFFFFu) == 0x%06Xu ? 1 : 0" % lo.imm24)
        elif k == "fcand":
            set_vi(1, "(fClip & 0x%06Xu) != 0u ? 1 : 0" % lo.imm24)
        elif k == "fcor":
            set_vi(1, "(fClip | 0x%06Xu) == 0xFFFFFFu ? 1 : 0" % lo.imm24)
        elif k == "fcget":
            set_vi(lo.t, "(int32_t)(fClip & 0x0FFFu)")
        elif k in ("fseq", "fsand", "fsor"):
            stat = "(vun::status(fMac, fMacOr, fProdOr, fBase) & 0xFFFu)"
            expr = {"fseq": "%s == 0x%03Xu ? 1 : 0", "fsand": "(int32_t)(%s & 0x%03Xu)",
                    "fsor": "(int32_t)(%s | 0x%03Xu)"}[k] % (stat, lo.imm12)
            set_vi(lo.t, expr)
        elif k == "fcset":
            queue = "VUN_SYNC_THEN(VUA::queueFcsetFlags(vu, 0x%06Xu));" % lo.imm24
            if self.imm.get(pc, (False, False))[1]:
                L.append(ind + queue)
            else:
                L.append(ind + "if (fb_%04X) %s" % (pc, queue))
                L.append(ind + "else { fWork = 0x%06Xu; fClip = fWork; }" % lo.imm24)
        elif k == "bal":
            set_vi(lo.t, "%d" % (((pc + 16) & 0xFFFFFFFF) // 8))
        elif k == "jalr":
            L.append(ind + "ps2xgfx::g_lastVuJalr = jt_%04X; // TEMP diag (session 15)" % pc)
            set_vi(lo.t, "%d" % (((pc + 16) & 0xFFFFFFFF) // 8))
        elif k in ("lqi", "lqd"):
            if k == "lqd" and lo.s != 0:
                set_vi(lo.s, "(int16_t)(%s - 1)" % vi(lo.s))
            if lo.t != 0:
                write_vf(lo.t, lo.dest, "vun::load(mem, %s)" % addr_reg(lo.s))
            if k == "lqi" and lo.s != 0:
                set_vi(lo.s, "(int16_t)(%s + 1)" % vi(lo.s))
        elif k in ("sqi", "sqd"):
            if k == "sqd" and lo.t != 0:
                set_vi(lo.t, "(int16_t)(%s - 1)" % vi(lo.t))
            store(addr_reg(lo.t), ["vun::store<%d>(mem, sa, %s);" % (sse_lanes(lo.dest), self.raw(lo.s))])
            if k == "sqi" and lo.t != 0:
                set_vi(lo.t, "(int16_t)(%s + 1)" % vi(lo.t))
        elif k == "move":
            if lo.t != 0:
                write_vf(lo.t, lo.dest, self.raw(lo.s))
        elif k == "mr32":
            if lo.t != 0:
                src = self.raw(lo.s)
                write_vf(lo.t, lo.dest, "_mm_shuffle_ps(%s, %s, _MM_SHUFFLE(0, 3, 2, 1))" % (src, src))
        elif k == "mtir":
            if lo.t != 0:
                src = self.raw(lo.s)
                set_vi(lo.t, "(int32_t)(int16_t)(vun::laneBits<%d>(%s) & 0xFFFFu)" % (lo.comp, src))
        elif k == "mfir":
            if lo.t != 0:
                write_vf(lo.t, lo.dest, "vun::f32((uint32_t)(int32_t)(int16_t)(%s & 0xFFFF))" % vi(lo.s))
        elif k in ("xtop", "xitop"):
            set_vi(lo.t, "(int32_t)(st.%s & 0x3FFu)" % ("top" if k == "xtop" else "itop"))
        elif k == "xgkick":
            L.append(ind + "VUN_SYNC_THEN(VUA::kick(vu, (uint32_t)(uint16_t)%s));" % vi(lo.s))
        elif k in ("div", "sqrt", "rsqrt"):
            t = "vun::lane<%d>(%s)" % (lo.ftf, self.norm(lo.t))
            L.append(ind + "{")
            L.append(ind + "    uint32_t di;")
            if k == "div":
                s = "vun::lane<%d>(%s)" % (lo.fsf, self.norm(lo.s))
                L.append(ind + "    const float q = vun::div(%s, %s, di);" % (s, t))
                lat = 7
            elif k == "sqrt":
                L.append(ind + "    const float q = vun::sqrtQ(%s, di);" % t)
                lat = 7
            else:
                s = "vun::lane<%d>(%s)" % (lo.fsf, self.norm(lo.s))
                L.append(ind + "    const float q = vun::rsqrt(%s, %s, di);" % (s, t))
                lat = 13
            if self.old_sync:
                L.append(ind + "    VUN_SYNC_THEN(VUA::queueQ(vu, q, %du, di));" % lat)
            else:
                L.append(ind + "    VUN_QUEUE_Q(q, %du, di);" % lat)
            L.append(ind + "}")
        else:
            raise SystemExit("0x%04X: no emission for lower kind %s" % (pc, k))
        return L

    def comment(self, pc, ind="    "):
        pair = self.pairs[pc]
        up = vudis.upper(pair.upper, pc)
        if pair.i_bit:
            lo = "[I] %g" % struct.unpack("<f", struct.pack("<I", pair.lower))[0]
        else:
            lo = vudis.lower(pair.lower, pc)
        return "%s// %04X  %-40s | %s" % (ind, pc, up, lo)

    # --- control ----------------------------------------------------------------------------
    def leave(self, code, pc_expr, ind):
        return [ind + "{ xpc = %s; xcode = VuExit::%s; goto epilogue; }" % (pc_expr, code)]

    def jump_to(self, target, from_pc, ind):
        if not self.in_range(target):
            return self.leave("Exited", "0x%04Xu" % target, ind)
        lines = []
        if target <= from_pc:
            held = sorted(self.budget_hold.get(from_pc, ()))
            if held:
                # A deferred flag write is still in flight here: yield at a later back-edge.
                lines.append(ind + "if ((cyc >= budgetEnd || VUA::stopped(vu)) && !(%s))"
                             % " || ".join("pend_%04X" % q for q in held))
            else:
                lines.append(ind + "if (cyc >= budgetEnd || VUA::stopped(vu))")
            lines.extend(self.leave("Budget", "0x%04Xu" % target, ind + "    "))
        lines.append(ind + "goto %s;" % self.label(target))
        return lines

    def emit_pair_unit(self, pc):
        """One pair at its label; branches and E bits take their delay slot with them.
        Returns how many pairs of the linear order were consumed."""
        pair = self.pairs[pc]
        w = self.w
        if pc in self.bails:
            w("    // %s -- the interpreter takes it from here" % self.bails[pc])
            for line in self.leave("Bail", "0x%04Xu" % pc, "    "):
                w(line)
            return 1

        delay = (pc + 8) & PC_MASK
        w("    {")
        for line in self.pair_body(pc):
            w(line)
        if pair.e_bit:
            w(self.comment(delay, "        "))
            for line in self.pair_body(delay):
                w(line)
            for line in self.leave("Ended", "0x%04Xu" % ((pc + 16) & PC_MASK), "        "):
                w(line)
            w("    }")
            return 2
        if pair.is_branch:
            w(self.comment(delay, "        "))
            for line in self.pair_body(delay):
                w(line)
            kind = pair.ctrl
            if kind in ("b", "bal"):
                for line in self.jump_to(pair.target, pc, "        "):
                    w(line)
            elif kind == "bc":
                w("        if (tk_%04X)" % pc)
                w("        {")
                for line in self.jump_to(pair.target, pc, "            "):
                    w(line)
                w("        }")
            else:
                w("        if (cyc >= budgetEnd || VUA::stopped(vu))")
                for line in self.leave("Budget", "jt_%04X" % pc, "            "):
                    w(line)
                w("        pc = jt_%04X;" % pc)
                w("        goto dispatch;")
            w("    }")
            after = (pc + 16) & PC_MASK
            if kind == "bc" and not self.in_range(after):
                for line in self.leave("Exited", "0x%04Xu" % after, "    "):
                    w(line)
            return 2
        w("    }")
        nxt = (pc + 8) & PC_MASK
        if not self.in_range(nxt):
            for line in self.leave("Exited", "0x%04Xu" % nxt, "    "):
                w(line)
        return 1

    def emit(self):
        self.structure()
        self.analyse()
        w = self.w
        name = getattr(self.o, "native_name", None) or "nat_%04X" % self.base
        w("// %s -- VU 0x%04X, %d bytes, %d pairs" % (self.o.name, self.base, self.o.size, len(self.pcs)))
        w("static VuExit %s(VU1Interpreter &vu, uint64_t budgetEnd)" % name)
        w("{")
        # Only overlays that touch VU memory depend on its size; the others (VU0-safe ones) may
        # also run on VU0, whose data memory is 4 KB.
        if self.uses_memory:
            w("    if (VUA::vuDataSize(vu) != 0x4000u || VUA::dataPipesLive(vu))")
        else:
            w("    if (VUA::dataPipesLive(vu))")
        w("        return VuExit::Bail;")
        w("    uint8_t *const mem = VUA::vuData(vu);")
        w("    VU1State &st = VUA::state(vu);")
        for r in self.vf:
            w("    __m128 vf%d = _mm_loadu_ps(st.vf[%d]);" % (r, r))
        for r in self.nf:
            if r in self.entry_live:
                w("    __m128 nf%d = vun::N(vf%d);" % (r, r))
            else:
                w("    __m128 nf%d = _mm_setzero_ps();" % r)
        if self.acc:
            w("    __m128 acc = _mm_loadu_ps(st.acc);")
            w("    __m128 nacc = %s;" % ("vun::N(acc)" if ACC in self.entry_live else "_mm_setzero_ps()"))
        for r in self.vi_regs:
            w("    int32_t vi%d = st.vi[%d];" % (r, r))
        for r in sorted(self.bk_regs):
            w("    int32_t bk%d = 0;" % r)
            w("    bool bkv%d = false;" % r)
        w("    uint32_t fMac, fMacOr, fProdOr, fBase, fClip, fWork;")
        w("    VUN_GET();")
        w("    uint64_t cyc = VUA::cycle(vu);")
        w("    uint32_t pc = st.pc;")
        w("    uint32_t xpc = pc;")
        w("    VuExit xcode = VuExit::Exited;")
        w("    __m128 ur = _mm_setzero_ps(), uw = _mm_setzero_ps();")
        w("    uint32_t um = 0u, upm = 0u, ucj = 0u;")
        for pc in self.pcs:
            if self.pairs[pc].is_branch and pc not in self.bails:
                if self.pairs[pc].ctrl == "bc":
                    w("    bool tk_%04X = false;" % pc)
                elif self.pairs[pc].ctrl in ("jr", "jalr"):
                    w("    uint32_t jt_%04X = 0u;" % pc)
        for p in sorted(self.deferred):
            w("    uint32_t dm_%04X = 0u, dp_%04X = 0u;" % (p, p))
            w("    bool pend_%04X = false;" % p)
        w("    (void)ur; (void)uw; (void)um; (void)upm; (void)ucj; (void)mem;")
        w("dispatch:")
        w("    switch (pc)")
        w("    {")
        for pc in self.entries:
            w("    case 0x%04Xu: goto %s;" % (pc, self.label(pc)))
        w("    default:")
        w("        xpc = pc;")
        w("        xcode = VuExit::Exited;")
        w("        goto epilogue;")
        w("    }")

        index = 0
        while index < len(self.pcs):
            pc = self.pcs[index]
            if pc in self.delay_slots:
                index += 1
                continue
            w("")
            w("%s:" % self.label(pc))
            w(self.comment(pc))
            index += self.emit_pair_unit(pc)

        for pc in self.orphans:
            w("")
            w("%s:" % self.label(pc))
            w(self.comment(pc))
            w("    // reached by a branch as well as by being a delay slot")
            if pc in self.bails or self.pairs[pc].is_branch or self.pairs[pc].e_bit:
                # An orphan that is itself a branch or E pair would need its own delay-slot copy;
                # vu_emit never handled it either. Hand it to the interpreter.
                for line in self.leave("Bail", "0x%04Xu" % pc, "    "):
                    w(line)
                continue
            w("    {")
            for line in self.pair_body(pc):
                w(line)
            w("    }")
            nxt = (pc + 8) & PC_MASK
            if not self.in_range(nxt) or (nxt in self.delay_slots and nxt not in self.orphan_set):
                for line in self.leave("Exited", "0x%04Xu" % nxt, "    "):
                    w(line)
            else:
                for line in self.jump_to(nxt, pc, "    "):
                    w(line)

        w("")
        w("epilogue:")
        # A branching deferral's window may leave (budget check, end, another overlay) exactly
        # between step 3 and step 4 - where its write is due: land it before the flags go back.
        for p in sorted(self.deferred_general):
            w("    " + self.deferred_commit(p, "exit"))
        for r in self.vf_written:
            w("    _mm_storeu_ps(st.vf[%d], vf%d);" % (r, r))
        if self.acc_written:
            w("    _mm_storeu_ps(st.acc, acc);")
        for r in self.vi_written:
            w("    st.vi[%d] = vi%d;" % (r, r))
        w("    VUN_PUT();")
        w("    VUA::syncTo(vu, cyc);")
        w("    st.pc = xpc;")
        w("    if (xcode == VuExit::Ended)")
        w("        VUA::drain(vu);")
        w("    return xcode;")
        w("}")
        w("")
        self.name = name


HEADER = """// GENERATED by Amplitude/tools/vu_native.py -- do not edit by hand.
//
// One function per VU1 microcode overlay, with the instruction semantics compiled to SSE. See
// ps2_vu1_native.h for the rules each construct below follows and why it equals the interpreter.
//
// generated from: %s

#include "../ps2_vu1_native.h"

using VUA = VU1RecompAccess;

#if defined(_MSC_VER)
#pragma warning(disable : 4102) // unreferenced label
#pragma warning(disable : 4189) // local variable initialized but not referenced
#endif

// Debug switches (vu_native.py --debug N): 1 = every FMAC takes the exact path (tests fmacSlow on
// every value), 2 = every operand is normalised where it is read (tests the shadow liveness).
#ifndef VUN_DEBUG
#define VUN_DEBUG %d
#endif
#if VUN_DEBUG == 1
#define VUN_FAST(test) ((void)(test), false)
#else
#define VUN_FAST(test) (test)
#endif
#if VUN_DEBUG == 2
#define VUN_NF(shadow, raw) vun::N(raw)
#else
#define VUN_NF(shadow, raw) (shadow)
#endif

#define VUN_PUT() vun::putFlags(vu, fMac, fMacOr, fProdOr, fBase, fClip, fWork)
#define VUN_GET() vun::getFlags(vu, fMac, fMacOr, fProdOr, fBase, fClip, fWork)
// Session 33 tried these out of line (a call per sync, the flags marshalled through memory): 40 percent less
// VU code, no gain in the attract benchmark, and TWICE the VIF1 worker's CPU in gameplay songs - the
// lighting program (0x0360/0x0B60) queues its flag writes and syncs on nearly every pair. Inline.
#define VUN_SYNC() do { VUN_PUT(); VUA::syncTo(vu, cyc); VUN_GET(); } while (0)
#define VUN_SYNC_THEN(stmt) do { VUN_PUT(); VUA::syncTo(vu, cyc); stmt; VUN_GET(); } while (0)
// Q lands `lat` cycles after the issuing pair: the same entry queueQ writes after a sync, written
// directly (an older entry still due by now commits first). VUN_COMMIT_Q lands a due entry when it
// is the only thing live - commitReadyPipelines' Q and D/I update, applied to the status locals.
#define VUN_QUEUE_Q(value, lat, di) do { if (VUA::fdivDue(vu, cyc)) VUN_SYNC(); VUA::setFdiv(vu, vun::Ns(value), cyc + (lat), (di)); } while (0)
#define VUN_COMMIT_Q() do { const uint32_t di_ = VUA::commitFdiv(vu); fBase = (fBase & 0xFCFu) | di_ | (di_ << 6); } while (0)

"""


def check(lines):
    import collections
    import re
    text = chr(10).join(lines)
    problems = []
    for chunk in re.split(r"\nstatic VuExit ", text)[1:]:
        name = chunk.split("(")[0]
        defined = re.findall(r"^(L_[0-9A-F]{4}):", chunk, re.M)
        labels = set(defined)
        gotos = set(re.findall(r"goto (L_[0-9A-F]{4});", chunk))
        cases = {m[1] for m in re.findall(r"case 0x([0-9A-F]{4})u: goto (L_[0-9A-F]{4});", chunk)}
        for missing in sorted(gotos - labels):
            problems.append("%s: goto %s has no label" % (name, missing))
        for label, count in sorted(collections.Counter(defined).items()):
            if count > 1:
                problems.append("%s: label %s defined %d times" % (name, label, count))
    return problems


def merged_overlays(overlays):
    """Adjacent overlays that branch into each other, compiled once more as ONE function.

    Session 18: the clipper in 0x31F0 jumps (JR VI06) to per-plane handlers that live in the next
    overlay, 0x39F0, and each handler branches straight back - so every clipped edge left one
    native function and entered the other twice, each time loading and normalising ~27 VF
    registers and storing them back. That entry/exit was ~27% of nat_31F0's samples. A merged
    function turns those crossings into local gotos.

    The merged overlay is an ordinary table entry over the concatenated bytes: the runtime's hash
    check only matches it while every part is resident at its own address, and it comes after the
    single overlays in the table, so it takes their pairs over exactly then (rebuild() lets later
    entries win). Otherwise the single overlays run as before. Static branches decide which
    neighbours to merge; the dynamic jumps (JR) between them come along for free.
    """
    def crosses(a, b):
        for o, other in ((a, b), (b, a)):
            pairs = vu_isa.decode_image(o.blob, o.vu_address, PC_MASK)
            for pair in pairs.values():
                target = getattr(pair, "target", None)
                if target is not None and other.vu_address <= target < other.end:
                    return True
        return False

    # Overlays overlap in VU address space (0x0AB0 sits inside 0x0360), so "next" means "starts
    # where this one ends", not "next in address order". Chains follow those links.
    link = {}
    for a in overlays:
        for b in overlays:
            if b is not a and a.end == b.vu_address and crosses(a, b):
                link.setdefault(id(a), []).append(b)
    linked_to = set(id(b) for bs in link.values() for b in bs)
    merged = []

    def walk(chain):
        nexts = link.get(id(chain[-1]), [])
        if not nexts:
            if len(chain) > 1:
                merged.append(chain)
            return
        for b in nexts:
            walk(chain + [b])

    for a in overlays:
        if id(a) not in linked_to:
            walk([a])

    result = []
    for parts in merged:
        first = parts[0]
        overlay = Overlay(first.vu_address, sum(p.size for p in parts),
                          " + ".join(p.name for p in parts), b"".join(p.blob for p in parts))
        overlay.native_name = "nat_" + "_".join("%04X" % p.vu_address for p in parts)
        result.append(overlay)
    return result


def mac_elision_allowed(images):
    """Session 33: may FMACs skip the MAC flags nothing reads (NativeEmitter.mac_liveness)? The
    elision is exact for the current flags wherever they can be read, but it stops accumulating the
    MAC-derived STICKY status bits (ZS SS US OS, 0x3C0). So only if, in ALL the microcode, the flags are
    read solely through FSAND with a mask inside the current Z/S/U/O bits (0x00F): no FMEQ/FMAND/FMOR
    (the MAC register), no FSEQ/FSOR (the whole status, sticky bits included), no FSSET.
    Amplitude: 76 FSAND, every one 0x002 (the S bit)."""
    for pairs in images:
        for pair in pairs.values():
            if pair.i_bit:
                continue
            op_hi = (pair.lower >> 25) & 0x7F
            if op_hi in (0x14, 0x15, 0x17, 0x18, 0x1A, 0x1B):  # FSEQ FSSET FSOR FMEQ FMAND FMOR
                return False
            if op_hi == 0x16:  # FSAND
                imm12 = (((pair.lower >> 21) & 1) << 11) | (pair.lower & 0x7FF)
                if imm12 & ~0x00F:
                    return False
    return True


def emit(path, elf_path, debug=0, old_schedule=False, old_sync=False, defer=True, defer_poison=False,
         merge=True, general_defer=True, poison_branching=False):
    overlays = load_overlays(elf_path)
    if merge:
        overlays = overlays + merged_overlays(overlays)
    out = [HEADER % (os.path.basename(__file__), debug)]
    report = []
    elide = mac_elision_allowed([vu_isa.decode_image(o.blob, o.vu_address, PC_MASK) for o in overlays])
    for overlay in overlays:
        pairs = vu_isa.decode_image(overlay.blob, overlay.vu_address, PC_MASK)
        if old_schedule:
            imm = vu_recomp.flag_schedule(pairs, set(pairs))
            schedule = {pc: (pairs[pc].uu.writes_flags, pairs[pc].uu.writes_clip or pairs[pc].lu.writes_clip)
                        for pc in pairs if not imm.get(pc, True)}
        else:
            schedule = native_flag_schedule(pairs, set(pairs))
        emitter = NativeEmitter(overlay, pairs, schedule, out, debug, old_sync, defer, defer_poison,
                                general_defer)
        emitter.poison_branching = poison_branching
        emitter.mac_elide_allowed = elide
        emitter.emit()
        queued = sum(1 for pc in pairs if any(schedule.get(pc, (False, False))))
        report.append((overlay, len(pairs), queued, emitter))

    out.append("const VuOverlay g_vuNativeOverlays[] = {")
    for overlay, _, _, e in report:
        pairs = vu_isa.decode_image(overlay.blob, overlay.vu_address, PC_MASK)
        stop_bits = any(p.d_bit or p.t_bit for p in pairs.values())
        traits = [t for t, on in (("VuOverlay::kHasStopBits", stop_bits), ("VuOverlay::kVu0Safe", e.vu0_safe)) if on]
        out.append('    { 0x%04Xu, %du, 0x%016XULL, %s, &%s, "%s" },'
                   % (overlay.vu_address, overlay.size, fnv1a64(overlay.blob),
                      " | ".join(traits) or "0u", e.name, e.name))
    out.append("};")
    out.append("const unsigned g_vuNativeOverlayCount = %d;" % len(report))
    out.append("// Session 33: status bits the MAC-flag elision leaves stale (the MAC-derived sticky bits, which")
    out.append("// nothing in this microcode reads - mac_elision_allowed); the recompiler's verify ignores them.")
    out.append("const uint32_t g_vuNativeStatusIgnore = 0x%03Xu;" % (0x3C0 if elide else 0))
    out.append("")

    problems = check(out)
    if problems:
        for problem in problems:
            print("  ERROR: %s" % problem)
        raise SystemExit("generated code is inconsistent; nothing written")
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)  # vu/generated is not in git
    with open(path, "w", newline="\n") as handle:
        handle.write("\n".join(out))
    print("wrote %s (%d lines)" % (path, len(out)))
    print("MAC-flag elision: %s" % ("on (sticky status bits 0x3C0 not kept)" if elide else "off"))
    for overlay, count, queued, e in report:
        print("  %-14s %4d pairs  %3d flag-queued (%3d deferred, %3d across branches)  %2d bail  vf=%d nf=%d(entry %d) vi=%d backups=%d%s"
              % (e.name, count, queued, len(e.deferred), len(e.deferred_general), len(e.bails), len(e.vf), len(e.nf),
                 len([r for r in e.nf if r in e.entry_live]), len(e.vi_regs), len(e.bk_regs),
                 ("  VU0-safe" if e.vu0_safe else "") + ("  mac-elided %d" % e.mac_elided if e.mac_elide else "")))
        for pc, why in sorted(e.bails.items()):
            if why not in ("empty",):
                print("      bail 0x%04X: %s" % (pc, why))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--elf", default=DEFAULT_ELF)
    parser.add_argument("--emit", default=DEFAULT_OUT)
    parser.add_argument("--debug", type=int, default=0)
    parser.add_argument("--old-schedule", action="store_true")
    parser.add_argument("--old-sync", action="store_true",
                        help="session 16's store/Q syncs (A/B against the store guard and inline Q)")
    parser.add_argument("--no-defer", action="store_true",
                        help="queue near-reader FMAC flag writes on the interpreter (no static delay)")
    parser.add_argument("--defer-poison", action="store_true",
                        help="positive control: land deferred flag writes one pair early")
    parser.add_argument("--defer-poison-branching", action="store_true",
                        help="positive control: land only the branching deferrals one pair early")
    parser.add_argument("--straight-defer", action="store_true",
                        help="defer only fall-through flag windows (session 18; the A/B for session 20)")
    parser.add_argument("--no-merge", action="store_true",
                        help="no merged functions for adjacent overlays that branch into each other")
    args = parser.parse_args()
    emit(args.emit, args.elf, args.debug, args.old_schedule, args.old_sync,
         not args.no_defer, args.defer_poison, not args.no_merge, not args.straight_defer,
         args.defer_poison_branching)


if __name__ == "__main__":
    main()
