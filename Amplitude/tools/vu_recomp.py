#!/usr/bin/env python3
"""VU1 recompiler: static analysis of Amplitude's microprograms and the C++ generator.

Why this exists (session 9, notes #51-#55): the VU1 interpreter spends ~36% of its time emulating
write latencies that the microcode barely uses - 0.54% of 1.26 billion instruction pairs actually
stalled. The microcode is static and tiny, so every one of those decisions can be made here,
once, instead of on every instruction at run time.

What the generated code is allowed to assume, and why it is exactly equivalent to the interpreter:

  * **VF, VI and ACC writes can commit immediately.** The interpreter *interlocks* them - before a
    pair executes, `calculatePairReadyCycle` advances the clock until every pending write to a lane
    it reads has landed. So a read never observes a stale value and the only effect of the queue is
    on the cycle counter. Write-after-write is resolved by `m_vfLatestWrite` sequence numbers, which
    is program order, which is what immediate commit gives.
  * **The two places where a pair really does read a pre-write value are pair-local**, and the
    interpreter already marks both statically: `upperVfShadowReg` (the lower reads the register the
    upper writes) and `recordViWriteForBranch` (a branch reads the VI value from before the
    previous pair wrote it). Both are emitted explicitly here.
  * **Q, P, the FMAC flags and CLIP are *not* interlocked**, so their latency is kept. They stay on
    the interpreter's own pipelines and `tick()` commits them; that costs nothing while they are
    empty, which is most of the time.
  * **Cycle counts are not observable** outside XGKICK pacing and the 65536-cycle budget - nothing
    reads `VU1State::cycles`. XGKICK still advances one cycle per pair.

Usage:
    python vu_recomp.py --report                 analyse and print what was found
    python vu_recomp.py --emit <out.cpp>         write the generated programs
    python vu_recomp.py --disasm 0x2840          annotated listing of one program
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu_isa
import vudis
from rtti_map import load_sections

HERE = os.path.dirname(os.path.abspath(__file__))
AMPLITUDE = os.path.dirname(HERE)
DEFAULT_ELF = os.path.join(AMPLITUDE, "amp_ee.elf")
DEFAULT_IMAGE = os.path.join(AMPLITUDE, "vudump", "title.code")

VU1_CODE_SIZE = 0x4000
PC_MASK = 0x3FFF

# Entry points observed at run time (PS2X_VU1_DUMP prints them). MSCNT entries - the pair after an
# E-bit terminator - are discovered from these.
SEED_ENTRIES = [0x2840, 0x2890, 0x2D40, 0x31F0]


# ---------------------------------------------------------------------------------------------
# Loading


def load_image(elf_path=DEFAULT_ELF, image_path=None):
    """Return a 16 KB image of VU1 micro memory.

    Preferred source is a runtime dump (`PS2X_VU1_DUMP`), which is what the VIF actually uploaded.
    Falling back to the ELF, each `.DVP.overlay` is placed at the VU address `.DVP.ovlytab` gives
    it; overlays overlap, so the dump is the honest answer about what is resident together.
    """
    if image_path and os.path.exists(image_path):
        with open(image_path, "rb") as handle:
            blob = bytearray(handle.read())
        blob = blob[:VU1_CODE_SIZE].ljust(VU1_CODE_SIZE, b"\0")
        return bytes(blob), "dump:" + image_path

    data, sections = load_sections(elf_path)
    tab_off, _, tab_size = sections[".DVP.ovlytab"]
    vut_off, vut_addr, vut_size = sections[".vutext"]
    image = bytearray(VU1_CODE_SIZE)
    entries = []
    for i in range(0, tab_size, 12):
        name_off, ee, vu = struct.unpack_from("<III", data, tab_off + i)
        entries.append((ee, vu))
    entries.sort()
    for index, (ee, vu) in enumerate(entries):
        end = entries[index + 1][0] - 8 if index + 1 < len(entries) else vut_addr + vut_size
        size = end - ee
        src = vut_off + (ee - vut_addr)
        image[vu:vu + size] = data[src:src + size]
    return bytes(image), "elf:" + elf_path


# ---------------------------------------------------------------------------------------------
# Program discovery


class Program(object):
    def __init__(self, entry):
        self.entries = [entry]        # every PC this program may be entered at
        self.pcs = set()              # every PC reachable
        self.has_indirect = False
        self.terminators = set()      # PCs of E-bit pairs
        self.bail = []                # reasons this program cannot be compiled

    @property
    def start(self):
        return min(self.pcs)

    @property
    def end(self):
        return max(self.pcs) + 8

    @property
    def name(self):
        return "prog_%04X" % self.entries[0]


def walk(pairs, entry, limit=VU1_CODE_SIZE // 8):
    """Reachable set from `entry`, following fall-through, branches and E-bit termination.

    A VU program ends at the pair *after* an E-bit pair (the branch delay slot rule applies to the
    terminator too: the pair following E still executes). Indirect jumps are recorded; their
    targets have to come from somewhere else, and in this microcode they always land inside the
    range already discovered.
    """
    program = Program(entry)
    work = [entry]
    seen = set()
    while work:
        pc = work.pop()
        if pc in seen:
            continue
        if pc not in pairs:
            program.bail.append("pc 0x%04X outside the image" % pc)
            continue
        seen.add(pc)
        program.pcs.add(pc)
        pair = pairs[pc]
        if pair.uu.reserved or pair.lu.reserved:
            program.bail.append("reserved instruction at 0x%04X" % pc)
            continue
        delay = (pc + 8) & PC_MASK
        after = (pc + 16) & PC_MASK
        if pair.e_bit:
            # The delay pair after E still runs, then the program stops. That pair is a leaf: its
            # own fall-through never happens.
            program.terminators.add(pc)
            program.pcs.add(delay)
            seen.add(delay)
            continue
        if pair.is_branch:
            # The delay slot always runs and is never followed by its own fall-through - control
            # goes wherever this branch says.
            program.pcs.add(delay)
            seen.add(delay)
            if delay in pairs and (pairs[delay].is_branch or pairs[delay].e_bit):
                program.bail.append("branch or E bit in the delay slot at 0x%04X" % delay)
            if pair.ctrl in ("b", "bal"):
                work.append(pair.target)
            elif pair.ctrl == "bc":
                work.append(pair.target)
                work.append(after)
            else:
                program.has_indirect = True
        else:
            work.append(delay)
        if len(seen) > limit:
            program.bail.append("runaway walk")
            break
    return program


def discover(pairs, seeds):
    """Group seeds into programs, then add the MSCNT entries each terminator creates."""
    programs = []
    claimed = {}
    pending = list(seeds)
    while pending:
        entry = pending.pop(0)
        if entry in claimed:
            continue
        program = walk(pairs, entry)
        # An entry landing inside an existing program joins it rather than duplicating the code.
        host = None
        for existing in programs:
            if entry in existing.pcs:
                host = existing
                break
        if host is not None:
            if entry not in host.entries:
                host.entries.append(entry)
            claimed[entry] = host
            continue
        programs.append(program)
        for pc in program.pcs:
            claimed.setdefault(pc, program)
        claimed[entry] = program
        # MSCNT resumes at the pair after the terminator's delay slot.
        for pc in program.terminators:
            resume = (pc + 16) & PC_MASK
            if resume in pairs and (pairs[resume].lower or pairs[resume].upper):
                pending.append(resume)
    return programs


# ---------------------------------------------------------------------------------------------
# Analysis


FLAG_READERS = {0x10, 0x12, 0x13, 0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1C}
# FMEQ/FMAND/FMOR read MAC; FSEQ/FSAND/FSOR read status, which carries MAC's sticky bits, so
# the two move together and are elided together. FCEQ/FCAND/FCOR/FCGET read CLIP, which is a
# separate register with separate writers - and is NOT elided.
MAC_STATUS_READERS = {0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B}


def reads_flags(pair):
    """True if the lower word reads MAC, status or CLIP."""
    if pair.i_bit or pair.lower_is_nop:
        return False
    op_hi = (pair.lower >> 25) & 0x7F
    return op_hi in FLAG_READERS


def writes_flags(pair):
    """True if the pair writes MAC/status (any FMAC with a live dest) or CLIP."""
    return pair.uu.writes_flags or pair.uu.writes_clip or pair.lu.writes_clip


def reads_mac_status(pair):
    """True if the lower word reads MAC or status - CLIP readers do not count."""
    if pair.i_bit or pair.lower_is_nop:
        return False
    return ((pair.lower >> 25) & 0x7F) in MAC_STATUS_READERS


def writes_mac_status(pair):
    """True if the pair writes MAC and status, i.e. it is an FMAC with a live destination."""
    return pair.uu.writes_flags


UNKNOWN = "?"


def build_successors(pairs, covered):
    """Successor sets over the resident microcode, independent of any one program.

    A pair's successor is the pair after it, plus - when the pair *before* it is a branch, which
    makes it that branch's delay slot - wherever that branch goes. Taking the union rather than
    choosing a path is deliberate: a pair can be a delay slot on one path and a branch target on
    another, and every consumer of this map wants the conservative answer. An indirect jump
    contributes `UNKNOWN`.
    """
    succ = {}
    for pc in covered:
        out = set()
        prev = (pc - 8) & PC_MASK
        prev_pair = pairs.get(prev) if prev in covered else None
        ends_here = prev_pair is not None and prev_pair.e_bit
        if not ends_here:
            out.add((pc + 8) & PC_MASK)
        if prev_pair is not None and prev_pair.is_branch:
            if prev_pair.ctrl in ("b", "bal"):
                out.discard((pc + 8) & PC_MASK)
                out.add(prev_pair.target)
            elif prev_pair.ctrl == "bc":
                out.add(prev_pair.target)
            else:
                out.add(UNKNOWN)
        succ[pc] = out
    return succ


def flag_live(pairs, covered, succ, start):
    """Does any reachable pair read the flags written at `start` before they are overwritten?

    UNSOUND AS A BASIS FOR ELIDING THE WRITE, and kept only because tools/vu_flag_live.py
    measures with it. VU status bits 6-11 are the sticky Z/S/U/O flags: updateFmacFlags ORs
    into them and only FSSET clears them, so a later FMAC does NOT kill an earlier status
    write the way it kills MAC. Eliding on this answer diverged in 5 of 360,000 programs.
    See AMPLITUDE_RECOMP.md 4 #92.

    The FMAC flag machinery was ~15% of the guest thread's working time, and a static recompiler
    can answer this question that an emulator cannot: it has the whole resident microcode. A write
    nobody reads need not be computed, which is dead-code elimination rather than an approximation.

    Conservative in every direction that matters - all of these answer "live":
      * an indirect jump, because control could go anywhere;
      * leaving the resident microcode;
      * the end of a program, because VU state survives an MSCAL and the next program could read
        the flags.
    """
    stack = list(succ.get(start, ()))
    if not stack:
        return True
    seen = set()
    while stack:
        pc = stack.pop()
        if pc == UNKNOWN:
            return True
        if pc in seen:
            continue
        seen.add(pc)
        if pc not in covered:
            return True
        pair = pairs.get(pc)
        if pair is None or not succ.get(pc):
            return True
        if reads_mac_status(pair):
            return True
        if writes_mac_status(pair):
            continue  # overwritten before any read on this path
        stack.extend(succ.get(pc, ()))
    return False


def flag_schedule(pairs, covered):
    """Decide, per pair, whether its MAC/status/CLIP write can be committed immediately.

    MAC, status and CLIP are the only architectural state the VU does *not* interlock: a read
    within four cycles of the write sees the older value. So a write is immediate unless

      * a flag reader can run within the next three pairs (pair distance is a lower bound on cycle
        distance - stalls only push the reader further away - so counting pairs is safe), or
      * control could reach an indirect jump in that window, where the reader is unknowable, or
      * the same pair carries an FSSET/FCSET, which in the interpreter cancels the FMAC's own
        status write for that cycle - immediate commit cannot express that, and
      * once a write is queued, any flag write in the three pairs behind it has to be queued as
        well, or the older value would land last and overwrite the newer one.
    """
    succ = build_successors(pairs, covered)
    depth = vu_isa.FMAC_LATENCY - 1

    def reader_within(pc):
        frontier = {pc}
        for _ in range(depth):
            nxt = set()
            for p in frontier:
                for s in succ.get(p, ()):
                    if s is UNKNOWN:
                        return True
                    if s not in covered:
                        return True       # control leaves the analysed code; assume a reader
                    if reads_flags(pairs[s]):
                        return True
                    nxt.add(s)
            frontier = nxt
            if not frontier:
                break
        return False

    immediate = {}
    for pc in covered:
        pair = pairs[pc]
        if not writes_flags(pair):
            immediate[pc] = True
            continue
        op_hi = 0 if pair.i_bit else (pair.lower >> 25) & 0x7F
        conflicts = op_hi in (0x11, 0x15) and pair.uu.writes_flags
        immediate[pc] = not (conflicts or reader_within(pc))

    changed = True
    while changed:
        changed = False
        for pc in covered:
            if immediate[pc]:
                continue
            frontier = {pc}
            for _ in range(depth):
                nxt = set()
                for p in frontier:
                    for s in succ.get(p, ()):
                        if s is UNKNOWN or s not in covered:
                            continue
                        if writes_flags(pairs[s]) and immediate[s]:
                            immediate[s] = False
                            changed = True
                        nxt.add(s)
                frontier = nxt
    return immediate


def analyse(pairs, program, immediate=None):
    """Per-pair decisions the generator needs, for reporting purposes."""
    info = {}
    if immediate is None:
        immediate = flag_schedule(pairs, set(program.pcs))
    for pc in sorted(program.pcs):
        pair = pairs[pc]
        nxt = (pc + 8) & PC_MASK
        entry = {
            "flag_immediate": immediate.get(pc, True),
            "vi_branch_backup": 0,
            "needs_pc": pair.is_branch,
            "fix_vf0": ((pair.uu.vf_write_reg == 0 and pair.uu.vf_write_lanes != 0)
                        or (pair.lu.vf_write_reg == 0 and pair.lu.vf_write_lanes != 0)),
        }
        # A branch in the next pair reads the VI value from before this pair wrote it.
        if pair.lu.delays_next_branch_read and pair.lu.vi_write:
            follower = pairs.get(nxt)
            if follower is not None and follower.is_branch and not follower.i_bit:
                mask = pair.lu.vi_write
                entry["vi_branch_backup"] = (mask & -mask).bit_length() - 1
        info[pc] = entry
    info["_any_flag_reader"] = any(reads_flags(pairs[pc]) for pc in program.pcs)
    return info


# ---------------------------------------------------------------------------------------------
# Reporting


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for byte in data:
        h ^= byte
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def report(image, pairs, programs, source):
    print("source: %s" % source)
    total = 0
    for program in programs:
        info = analyse(pairs, program)
        n = len(program.pcs)
        total += n
        nop_upper = sum(1 for pc in program.pcs if pairs[pc].upper_is_nop)
        nop_lower = sum(1 for pc in program.pcs if pairs[pc].lower_is_nop)
        shadow = sum(1 for pc in program.pcs if pairs[pc].shadow_reg)
        queued = sum(1 for pc in program.pcs if not info[pc]["flag_immediate"])
        backup = sum(1 for pc in program.pcs if info[pc]["vi_branch_backup"])
        branches = sum(1 for pc in program.pcs if pairs[pc].is_branch)
        blob = image[program.start:program.end]
        print("")
        print("%-12s entries=%s  0x%04X..0x%04X  %d pairs  hash=0x%016X"
              % (program.name, ",".join("0x%04X" % e for e in sorted(program.entries)),
                 program.start, program.end, n, fnv1a64(blob)))
        print("    upper NOP %d (%.0f%%)   lower NOP %d (%.0f%%)   branches %d   indirect %s"
              % (nop_upper, 100.0 * nop_upper / n, nop_lower, 100.0 * nop_lower / n,
                 branches, program.has_indirect))
        print("    shadow pairs %d   flag-queued pairs %d (flag readers: %s)   VI branch backups %d"
              % (shadow, queued, info["_any_flag_reader"], backup))
        if program.bail:
            print("    BAIL: %s" % "; ".join(program.bail))
        ops = {}
        for pc in program.pcs:
            text = vudis.lower(pairs[pc].lower, pc) if not pairs[pc].i_bit else "[I]"
            head = text.split()[0].split(".")[0]
            ops[head] = ops.get(head, 0) + 1
        print("    lower: %s" % ", ".join("%s=%d" % kv for kv in sorted(ops.items(), key=lambda kv: -kv[1])))
    print("")
    print("%d programs, %d pairs total" % (len(programs), total))


def disasm(pairs, programs, want):
    for program in programs:
        if want not in program.entries and want not in program.pcs:
            continue
        info = analyse(pairs, program)
        print("=== %s  entries %s ===" % (program.name, [hex(e) for e in program.entries]))
        for pc in sorted(program.pcs):
            pair = pairs[pc]
            marks = []
            if pair.e_bit:
                marks.append("E")
            if pair.i_bit:
                marks.append("I")
            if pair.shadow_reg:
                marks.append("shadow VF%02d" % pair.shadow_reg)
            if not info[pc]["flag_immediate"]:
                marks.append("flags queued")
            if info[pc]["vi_branch_backup"]:
                marks.append("VI%d backup" % info[pc]["vi_branch_backup"])
            u = vudis.upper(pair.upper, pc)
            lo = "[I] %g" % struct.unpack("<f", struct.pack("<I", pair.lower))[0] if pair.i_bit \
                else vudis.lower(pair.lower, pc)
            print("%04X  %-44s | %-34s %s" % (pc, u, lo, " ".join(marks)))
        return
    print("no program contains 0x%04X" % want)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--elf", default=DEFAULT_ELF)
    parser.add_argument("--image", default=DEFAULT_IMAGE)
    parser.add_argument("--report", action="store_true")
    parser.add_argument("--disasm")
    parser.add_argument("--emit")
    parser.add_argument("--entries", default="")
    args = parser.parse_args()

    image, source = load_image(args.elf, args.image)
    pairs = vu_isa.decode_image(image, 0, PC_MASK)
    seeds = [int(x, 0) for x in args.entries.split(",") if x.strip()] or SEED_ENTRIES
    programs = discover(pairs, seeds)

    if args.disasm:
        disasm(pairs, programs, int(args.disasm, 0))
        return
    if args.emit:
        import vu_emit
        vu_emit.emit(args.emit, source, args.elf)
        return
    report(image, pairs, programs, source)


if __name__ == "__main__":
    main()
