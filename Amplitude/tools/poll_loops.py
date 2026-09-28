#!/usr/bin/env python3
"""Find pure spin-wait loops in an R5900 ELF (session 17).

A spin-wait here is a backward branch whose body (target .. branch + delay slot) is straight-line
code containing only loads, integer ALU ops, nops/sync and the branch itself (forward branches that
leave the loop are allowed) - and with NO LOOP-CARRIED REGISTER: every register the body reads
before writing it is never written in the body. So every pass recomputes exactly the same values
from the same inputs, and the loop can only end when something outside it changes memory (an
interrupt handler, DMA, another thread). Those are the loops a wait-loop fast-forward may skip
cycles through. List walks (`p = p->next`) and counters fail the loop-carried test.

Usage: poll_loops.py <elf> [--max-body 16] [--all]
"""
import struct
import sys

LOADS = {0x20, 0x21, 0x23, 0x24, 0x25, 0x27, 0x37, 0x1E}   # lb lh lw lbu lhu lwu ld lq
ALU_I = {0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x18, 0x19}  # addi addiu slti sltiu andi ori xori lui daddi daddiu
BRANCH = {0x04, 0x05, 0x06, 0x07, 0x14, 0x15, 0x16, 0x17}   # beq bne blez bgtz + likely
SHIFT_IMM = {0x00, 0x02, 0x03, 0x38, 0x3A, 0x3B, 0x3C, 0x3E, 0x3F}
SPECIAL_ALU = SHIFT_IMM | {0x04, 0x06, 0x07, 0x0A, 0x0B, 0x0F,         # sllv srlv srav movz movn sync
                           0x10, 0x12, 0x14, 0x16, 0x17,              # mfhi mflo dsllv dsrlv dsrav
                           0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B,
                           0x2C, 0x2D, 0x2E, 0x2F}


def load_elf(path):
    data = open(path, "rb").read()
    phoff = struct.unpack_from("<I", data, 0x1C)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 0x2A)
    segs = []
    for i in range(phnum):
        p_type, p_offset, p_vaddr, _, p_filesz, _, p_flags, _ = struct.unpack_from("<8I", data, phoff + i * phentsize)
        if p_type == 1 and (p_flags & 1):
            segs.append((p_vaddr, data[p_offset:p_offset + p_filesz]))
    return segs


def decode(word):
    """(kind, reads, writes). kind in nop/load/alu/branch/other."""
    op = word >> 26
    rs, rt, rd = (word >> 21) & 31, (word >> 16) & 31, (word >> 11) & 31
    if word == 0:
        return "nop", set(), set()
    if op in LOADS:
        return "load", {rs}, {rt}
    if op in ALU_I:
        return "alu", (set() if op == 0x0F else {rs}), {rt}
    if op in BRANCH:
        return "branch", ({rs, rt} if op in (0x04, 0x05, 0x14, 0x15) else {rs}), set()
    if op == 0x01:
        return ("branch", {rs}, set()) if rt in (0x00, 0x01, 0x02, 0x03) else ("other", set(), set())
    if op == 0x00:
        fn = word & 0x3F
        if fn not in SPECIAL_ALU:
            return "other", set(), set()
        if fn == 0x0F:
            return "nop", set(), set()                       # sync
        if fn in SHIFT_IMM:
            return "alu", {rt}, {rd}
        if fn in (0x10, 0x12):
            return "alu", {"hi" if fn == 0x10 else "lo"}, {rd}
        if fn in (0x0A, 0x0B):
            return "alu", {rs, rt, rd}, {rd}                 # movz/movn keep rd when not taken
        return "alu", {rs, rt}, {rd}
    return "other", set(), set()


def branch_target(index, word):
    off = struct.unpack("<h", struct.pack("<H", word & 0xFFFF))[0]
    return index + 1 + off


def is_spin(words, head, br):
    """head..br is the loop, br+1 its delay slot."""
    body = list(range(head, br + 1)) + [br + 1]
    decoded = [decode(words[k]) for k in body]
    if any(kind == "other" for kind, _, _ in decoded) or not any(kind == "load" for kind, _, _ in decoded):
        return False
    for pos, k in enumerate(body[:-2]):
        if decoded[pos][0] == "branch":
            t = branch_target(k, words[k])
            if head <= t <= br + 1:
                return False                                   # internal control flow
    if decoded[-1][0] == "branch":
        return False                                           # branch in the delay slot
    written_anywhere = set()
    for _, _, writes in decoded:
        written_anywhere |= writes
    written_anywhere.discard(0)
    written = set()
    for kind, reads, writes in decoded:
        for r in reads:
            if r != 0 and r not in written and r in written_anywhere:
                return False                                   # loop-carried
        written |= writes
    return True


def main():
    path = sys.argv[1]
    max_body = int(sys.argv[sys.argv.index("--max-body") + 1]) if "--max-body" in sys.argv else 16
    found = []
    for base, blob in load_elf(path):
        n = len(blob) // 4
        words = struct.unpack_from("<%dI" % n, blob)
        for i, w in enumerate(words):
            if decode(w)[0] != "branch" or i + 1 >= n:
                continue
            t = branch_target(i, w)
            if t > i or t < 0 or i - t + 2 > max_body:
                continue
            if is_spin(words, t, i):
                found.append((base + t * 4, base + i * 4, i - t + 2))
    for head, br, size in found:
        print("0x%06X  branch 0x%06X  body %d" % (head, br, size))
    print("%d spin-wait loops" % len(found))


if __name__ == "__main__":
    main()
