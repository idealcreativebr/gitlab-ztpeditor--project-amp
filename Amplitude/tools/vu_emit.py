#!/usr/bin/env python3
"""C++ emitter for the VU1 recompiler. Driven by `vu_recomp.py --emit`.

One C++ function per `.DVP.overlay`, because an overlay is the unit the VIF uploads and the unit a
runtime hash can check. Inside a function every pair gets a label and falls through to the next, so
straight-line microcode costs nothing but the work itself; branches become `goto`, and the indirect
jumps (`JR` / `JALR`, which this microcode uses to reach per-mesh routines through a pointer in the
vertex stream) re-enter the function's dispatch switch. A PC that leaves the overlay returns
`Exited` and the driver re-dispatches; anything not covered returns `Bail` and the interpreter
takes over from that PC.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu_isa
import vudis

PC_MASK = 0x3FFF
# VU_EMIT_TRACE=1: snapshot VU1State after every pair for PS2X_VU_TRACE_DIFF (session 16 debugging).
TRACE = os.environ.get("VU_EMIT_TRACE") == "1"


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for byte in data:
        h ^= byte
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


class Overlay(object):
    def __init__(self, vu_address, size, name, blob):
        self.vu_address = vu_address
        self.size = size
        self.name = name
        self.blob = blob            # the overlay's own bytes, from .vutext

    @property
    def end(self):
        return self.vu_address + self.size

    @property
    def fn(self):
        return "ovl_%04X" % self.vu_address


def load_overlays(elf_path):
    """Every `.DVP.overlay`, with the VU address `.DVP.ovlytab` assigns it and its own bytes.

    The bytes have to come from `.vutext` rather than from a snapshot of VU memory: three of these
    overlays overlap in VU address space (0x0AB0, 0x0B60 and 0x0DD0 all land inside 0x0360's
    2 KB), so a snapshot only ever shows whichever was uploaded last. The hash in the generated
    table is over the canonical bytes, which is what makes "is this overlay resident right now?"
    a question the runtime can answer.
    """
    from rtti_map import load_sections
    data, sections = load_sections(elf_path)
    tab_off, _, tab_size = sections[".DVP.ovlytab"]
    str_off, _, _ = sections[".DVP.ovlystrtab"]
    vut_off, vut_addr, _vut_size = sections[".vutext"]
    overlays = []
    for i in range(0, tab_size, 12):
        name_off, ee, vu = struct.unpack_from("<III", data, tab_off + i)
        end = data.index(b"\0", str_off + name_off)
        name = data[str_off + name_off:end].decode("ascii")
        size = sections[name][2]
        start = vut_off + (ee - vut_addr)
        overlays.append(Overlay(vu, size, name, data[start:start + size]))
    overlays.sort(key=lambda o: o.vu_address)
    return overlays


# ---------------------------------------------------------------------------------------------


def pair_is_zero(pair):
    return pair.lower == 0 and pair.upper == 0


def lower_vi_dest(pair):
    """The VI register the lower word writes, taken from the raw field rather than the usage mask.

    `decodeLowerUsage` drops writes to VI0 because they are discarded, but `execLower` still stores
    to `vi[0]` for some opcodes and the interpreter's loop zeroes it afterwards. This is what tells
    the generator when that fixup is needed.
    """
    if pair.i_bit or pair.lower_is_nop:
        return None
    op_hi = (pair.lower >> 25) & 0x7F
    vi_t = (pair.lower >> 16) & 0xF
    vi_d = (pair.lower >> 6) & 0xF
    if op_hi in (0x04, 0x08, 0x09, 0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B, 0x1C, 0x21, 0x25):
        return vi_t
    if op_hi in (0x10, 0x12, 0x13):
        return 1
    if op_hi != 0x40:
        return None
    direct = pair.lower & 0x3F
    if direct in (0x30, 0x31, 0x34, 0x35):
        return vi_d
    if direct == 0x32:
        return vi_t
    special = (pair.lower & 3) | ((pair.lower >> 4) & 0x7C)
    if special in (0x34, 0x36):
        return (pair.lower >> 11) & 0xF     # LQI/LQD bump the base register
    if special in (0x35, 0x37, 0x3C, 0x3E, 0x68, 0x69):
        return vi_t
    return None


class Emitter(object):
    def __init__(self, overlay, pairs, flag_immediate, out):
        self.o = overlay
        self.pairs = pairs
        self.flag_immediate = flag_immediate
        self.out = out
        self.notes = []
        self.any_arms = any(self.arms_backup(pc) is not None for pc in pairs)

    def w(self, text=""):
        self.out.append(text)

    def in_range(self, pc):
        return self.o.vu_address <= pc < self.o.end

    def label(self, pc):
        return "L_%04X" % pc

    def arms_backup(self, pc):
        """The VI register this pair has to hand to a branch in the next pair, if any.

        The interpreter clears `m_viBranchBackupValid` after every pair and re-arms it when the
        pair just executed wrote a VI through an op that delays the next branch's read. So the
        backup is live for exactly one pair, and only a branch ever looks at it.
        """
        pair = self.pairs.get(pc)
        if pair is None or not pair.lu.delays_next_branch_read or not pair.lu.vi_write:
            return None
        follower = self.pairs.get((pc + 8) & PC_MASK)
        if follower is None or not follower.is_branch or follower.i_bit:
            return None
        mask = pair.lu.vi_write
        return (mask & -mask).bit_length() - 1

    # --- one pair -----------------------------------------------------------------------
    def pair_body(self, pc, indent="    "):
        """The statements for one pair, without the label and without the tick."""
        pair = self.pairs[pc]
        lines = []
        backup_reg = self.arms_backup(pc)
        if backup_reg is not None:
            lines.append("const int32_t backup = VUA::viValue(vu, %du);" % backup_reg)
        if pair.is_branch:
            lines.append("VUA::setPc(vu, 0x%04Xu);" % pc)

        queued = not self.flag_immediate.get(pc, True)
        if queued:
            lines.append("VUA::immediateFlags(vu, false);")

        if pair.shadow_reg:
            lines.append("VUA::pairShadow(vu, 0x%08Xu, 0x%08Xu, %du);"
                         % (pair.upper, pair.lower, pair.shadow_reg))
        else:
            if not pair.upper_is_nop:
                lines.append("VUA::upper(vu, 0x%08Xu);" % pair.upper)
            if pair.i_bit:
                lines.append("VUA::setI(vu, 0x%08Xu);" % pair.lower)
            elif not pair.lower_is_nop:
                lines.append("VUA::lower(vu, 0x%08Xu, 0x%08Xu);" % (pair.lower, pair.upper))

        if queued:
            lines.append("VUA::immediateFlags(vu, true);")

        # The interpreter clears the backup right after every pair, so it is live for exactly one.
        # A branch is its only consumer, so clearing after each branch is enough - and it has to be
        # every branch, not just the one that follows an arming pair: a taken branch can carry an
        # armed backup off to a label whose own predecessor armed nothing.
        if pair.is_branch and self.any_arms:
            lines.append("VUA::clearBranchBackup(vu);")

        if (pair.uu.vf_write_lanes and pair.uu.vf_write_reg == 0) or \
           (pair.lu.vf_write_lanes and pair.lu.vf_write_reg == 0):
            lines.append("VUA::fixVf0(vu);")
        if lower_vi_dest(pair) == 0:
            lines.append("VUA::fixVi0(vu);")

        if backup_reg is not None:
            lines.append("VUA::armBranchBackup(vu, %du, backup);" % backup_reg)
        lines.append("VUA::tick(vu);")
        if TRACE:
            lines.append("VUA::traceOld(vu, 0x%04Xu); // TEMP debug (VU_EMIT_TRACE)" % pc)
        return [indent + line for line in lines]

    def comment(self, pc):
        pair = self.pairs[pc]
        up = vudis.upper(pair.upper, pc)
        if pair.i_bit:
            lo = "[I] %g" % struct.unpack("<f", struct.pack("<I", pair.lower))[0]
        else:
            lo = vudis.lower(pair.lower, pc)
        return "    // %04X  %-40s | %s" % (pc, up, lo)

    def exit_to(self, pc, indent="    "):
        """Leave the overlay at `pc`."""
        return [indent + "VUA::setPc(vu, 0x%04Xu);" % pc,
                indent + "return VuExit::Exited;"]

    def jump_to(self, target, from_pc, indent="    "):
        """A static branch inside the overlay, with a budget check on every backward edge."""
        lines = []
        if not self.in_range(target):
            return self.exit_to(target, indent)
        if target <= from_pc:
            lines.append(indent + "if (VUA::cycle(vu) >= budgetEnd || VUA::stopped(vu))")
            lines.append(indent + "{ VUA::setPc(vu, 0x%04Xu); return VuExit::Budget; }" % target)
        lines.append(indent + "goto %s;" % self.label(target))
        return lines

    # --- the whole overlay --------------------------------------------------------------
    def emit(self):
        base, end = self.o.vu_address, self.o.end
        pcs = list(range(base, end, 8))
        delay_slots = set()
        targets = set()
        for pc in pcs:
            pair = self.pairs[pc]
            if pair.is_branch or pair.e_bit:
                delay_slots.add((pc + 8) & PC_MASK)
            if pair.target is not None and self.in_range(pair.target):
                targets.add(pair.target)

        # A pair can be a branch's delay slot on one path and a branch target on another - this
        # microcode does it at 0x29E8. Its body is emitted inside the branch that owns it, so
        # entering it directly needs a second copy, kept out of line at the end of the function so
        # the not-taken path of that branch does not run it twice.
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
        self.orphans = orphans
        self.orphan_set = set(orphans)
        self.delay_slots = delay_slots

        self.w("// %s -- VU 0x%04X, %d bytes, %d pairs" % (self.o.name, base, self.o.size, len(pcs)))
        self.w("static VuExit %s(VU1Interpreter &vu, uint64_t budgetEnd)" % self.o.fn)
        self.w("{")
        self.w("    (void)budgetEnd;")
        self.w("dispatch:")
        self.w("    VUA::immediateFlags(vu, true);")
        self.w("    switch (VUA::pc(vu))")
        self.w("    {")
        for pc in pcs:
            if pc in delay_slots and pc not in self.orphan_set:
                continue
            self.w("    case 0x%04Xu: goto %s;" % (pc, self.label(pc)))
        self.w("    default: return VuExit::Exited;")
        self.w("    }")

        index = 0
        while index < len(pcs):
            pc = pcs[index]
            pair = self.pairs[pc]
            if pc in delay_slots:
                index += 1
                continue
            self.w("")
            self.w("%s:" % self.label(pc))
            self.w(self.comment(pc))

            if pair.uu.reserved or pair.lu.reserved or pair_is_zero(pair):
                reason = "reserved" if (pair.uu.reserved or pair.lu.reserved) else "empty"
                self.w("    // %s -- hand back to the interpreter" % reason)
                self.w("    VUA::setPc(vu, 0x%04Xu);" % pc)
                self.w("    return VuExit::Bail;")
                index += 1
                continue

            delay_pc = (pc + 8) & PC_MASK
            if pair.e_bit or pair.is_branch:
                if not self.in_range(delay_pc):
                    self.notes.append("0x%04X: delay slot outside the overlay" % pc)
                    self.w("    VUA::setPc(vu, 0x%04Xu);" % pc)
                    self.w("    return VuExit::Bail;")
                    index += 1
                    continue
                delay_pair = self.pairs[delay_pc]
                if delay_pair.is_branch or delay_pair.e_bit or delay_pair.uu.reserved \
                        or delay_pair.lu.reserved:
                    self.notes.append("0x%04X: branch/E bit in the delay slot" % pc)
                    self.w("    VUA::setPc(vu, 0x%04Xu);" % pc)
                    self.w("    return VuExit::Bail;")
                    index += 1
                    continue

            self.w("    {")
            for line in self.pair_body(pc, "        "):
                self.w(line)

            if pair.e_bit:
                self.w(self.comment(delay_pc).replace("    //", "        //"))
                for line in self.pair_body(delay_pc, "        "):
                    self.w(line)
                self.w("        VUA::setPc(vu, 0x%04Xu);" % ((pc + 16) & PC_MASK))
                self.w("        return VuExit::Ended;")
                self.w("    }")
                index += 2
                continue

            if pair.is_branch:
                kind = pair.ctrl
                if kind in ("b", "bal"):
                    self.w("        VUA::branchTaken(vu);")
                    self.w(self.comment(delay_pc).replace("    //", "        //"))
                    for line in self.pair_body(delay_pc, "        "):
                        self.w(line)
                    for line in self.jump_to(pair.target, pc, "        "):
                        self.w(line)
                elif kind == "bc":
                    self.w("        const bool taken = VUA::branchTaken(vu);")
                    self.w(self.comment(delay_pc).replace("    //", "        //"))
                    for line in self.pair_body(delay_pc, "        "):
                        self.w(line)
                    self.w("        if (taken)")
                    self.w("        {")
                    for line in self.jump_to(pair.target, pc, "            "):
                        self.w(line)
                    self.w("        }")
                else:  # jr / jalr
                    self.w("        const uint32_t target = VUA::branchTarget(vu);")
                    self.w("        VUA::branchTaken(vu);")
                    self.w(self.comment(delay_pc).replace("    //", "        //"))
                    for line in self.pair_body(delay_pc, "        "):
                        self.w(line)
                    self.w("        if (VUA::cycle(vu) >= budgetEnd || VUA::stopped(vu))")
                    self.w("        { VUA::setPc(vu, target); return VuExit::Budget; }")
                    self.w("        VUA::setPc(vu, target);")
                    self.w("        goto dispatch;")
                self.w("    }")
                after = (pc + 16) & PC_MASK
                if kind == "bc" and not self.in_range(after):
                    for line in self.exit_to(after):
                        self.w(line)
                index += 2
                continue

            self.w("    }")
            nxt = (pc + 8) & PC_MASK
            if not self.in_range(nxt):
                for line in self.exit_to(nxt):
                    self.w(line)
            index += 1

        for pc in self.orphans:
            self.w("")
            self.w("%s:" % self.label(pc))
            self.w(self.comment(pc))
            self.w("    // reached by a branch as well as by being a delay slot")
            self.w("    {")
            for line in self.pair_body(pc, "        "):
                self.w(line)
            self.w("    }")
            nxt = (pc + 8) & PC_MASK
            if not self.in_range(nxt) or (nxt in self.delay_slots and nxt not in self.orphan_set):
                for line in self.exit_to(nxt):
                    self.w(line)
            else:
                for line in self.jump_to(nxt, pc):
                    self.w(line)

        self.w("}")
        self.w("")


HEADER = """// GENERATED by Amplitude/tools/vu_recomp.py -- do not edit by hand.
//
// One function per VU1 microcode overlay. See ps2_vu1_recomp.h for why the generated code is
// allowed to commit VF/VI/ACC writes immediately and what it still has to schedule.
//
// source image: %s
// generated from: %s

#include "../ps2_vu1_recomp.h"

using VUA = VU1RecompAccess;

"""


def emit(path, source, elf_path):
    import vu_recomp
    overlays = load_overlays(elf_path)

    out = [HEADER % (source, os.path.basename(__file__))]
    notes = []
    stats = []
    for overlay in overlays:
        # Each overlay is decoded from its own bytes, so overlapping overlays never contaminate
        # one another, and the flag schedule is taken over that overlay alone - control that
        # leaves it is treated as "a flag reader might follow", which is the safe answer.
        pairs = vu_isa.decode_image(overlay.blob, overlay.vu_address, PC_MASK)
        flag_immediate = vu_recomp.flag_schedule(pairs, set(pairs))
        emitter = Emitter(overlay, pairs, flag_immediate, out)
        emitter.emit()
        notes.extend("%s %s" % (overlay.fn, note) for note in emitter.notes)
        queued = sum(1 for pc in pairs if not flag_immediate.get(pc, True))
        bails = sum(1 for pc in pairs
                    if pairs[pc].uu.reserved or pairs[pc].lu.reserved or pair_is_zero(pairs[pc]))
        stats.append((overlay, len(pairs), queued, bails))

    out.append("const VuOverlay g_vuOverlays[] = {")
    for overlay in overlays:
        pairs = vu_isa.decode_image(overlay.blob, overlay.vu_address, PC_MASK)
        stop_bits = any(p.d_bit or p.t_bit for p in pairs.values())
        out.append('    { 0x%04Xu, %du, 0x%016XULL, %s, &%s, "%s" },'
                   % (overlay.vu_address, overlay.size, fnv1a64(overlay.blob),
                      "VuOverlay::kHasStopBits" if stop_bits else "0u",
                      overlay.fn, overlay.fn))
    out.append("};")
    out.append("const unsigned g_vuOverlayCount = %d;" % len(overlays))
    out.append("")

    problems = check(out)
    if problems:
        for problem in problems:
            print("  ERROR: %s" % problem)
        raise SystemExit("generated code is inconsistent; nothing written")

    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)  # vu/generated is not in git
    with open(path, "w") as handle:
        handle.write("\n".join(out))
    print("wrote %s (%d lines)" % (path, len(out)))
    for overlay, count, queued, bails in stats:
        print("  %-10s VU 0x%04X  %4d pairs  %2d flag-queued  %3d bail"
              % (overlay.fn, overlay.vu_address, count, queued, bails))
    for note in notes:
        print("  note: %s" % note)


def check(lines):
    """Every goto must have a label, every label must be reachable, none may be defined twice.

    Cheap, and it catches the two mistakes this emitter can actually make: a branch into a pair
    that was folded into someone else's delay slot, and a label emitted twice for a pair that is
    both an orphan and a normal fall-through.
    """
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
        for unused in sorted(labels - gotos - cases):
            problems.append("%s: label %s is unreachable" % (name, unused))
    return problems
