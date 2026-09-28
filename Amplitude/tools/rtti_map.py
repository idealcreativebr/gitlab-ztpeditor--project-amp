#!/usr/bin/env python3
"""Decode Amplitude's GCC 2.x RTTI registrations out of the ELF.

The game registers every polymorphic class at first use through one of two helpers:

    sub_100D70(descriptor, name)                  - no base classes
    sub_100D28(descriptor, name, bases, count)    - `count` base classes

each wrapped in a one-time-init accessor, e.g.

    sub_343A68:
        lw    $v1, dword_539148          ; guard
        bnez  $v1, done
        jal   sub_100D70                 ; base: "16TaskDoneNotifier"
        li    $a1, "17TutorialGameLogic"
        li    $a2, off_3DF5F0            ; base table
        jal   sub_100D28
        li    $a3, 2

So a backward scan from each `jal` recovers the class name, the .bss global that
holds its descriptor, and its base list - i.e. the whole class hierarchy, without
running the game. Descriptors are built at runtime, which is why nothing in .data
points at the name strings and a purely static pointer search finds nothing.

Usage:  python rtti_map.py [elf] [--json out.json]
"""
import io
import json
import re
import struct
import sys

DEFAULT_ELF = r"G:\Coding\PS2Recomp\Amplitude\amp_ee.elf"
REG_WITH_BASES = 0x100D28   # (descriptor, name, bases, count) - multiple inheritance
REG_ONE_BASE = 0x100D50     # (descriptor, name, base)          - the common case, 664 calls
REG_NO_BASES = 0x100D70     # (descriptor, name)                - a root class


def load_sections(path):
    d = io.open(path, "rb").read()
    shoff, = struct.unpack_from("<I", d, 0x20)
    shentsize, = struct.unpack_from("<H", d, 0x2E)
    shnum, = struct.unpack_from("<H", d, 0x30)
    shstrndx, = struct.unpack_from("<H", d, 0x32)
    o = shoff + shstrndx * shentsize
    stro, = struct.unpack_from("<I", d, o + 0x10)
    strs, = struct.unpack_from("<I", d, o + 0x14)
    names = d[stro:stro + strs]
    out = {}
    for i in range(shnum):
        o = shoff + i * shentsize
        nm, = struct.unpack_from("<I", d, o)
        end = names.find(b"\0", nm)
        addr, off, size = struct.unpack_from("<III", d, o + 0x0C)
        out[names[nm:end].decode("latin1")] = (off, addr, size)
    return d, out


def reader(d, secs):
    def read(addr, n=4):
        for off, base, size in secs.values():
            if base and base <= addr < base + size:
                return d[off + (addr - base): off + (addr - base) + n]
        return None
    return read


def cstr(read, addr, limit=128):
    b = read(addr, limit)
    if not b:
        return None
    end = b.find(b"\0")
    return b[:end if end >= 0 else limit].decode("latin1", "replace")


def scan(path):
    d, secs = load_sections(path)
    read = reader(d, secs)
    toff, tbase, tsize = secs[".text"]
    words = struct.unpack_from("<%dI" % (tsize // 4), d, toff)

    def target_of(w):
        return ((w >> 26) == 0x03) and ((w & 0x03FFFFFF) << 2) or None

    classes = []
    for i, w in enumerate(words):
        if (w >> 26) != 0x03:
            continue
        tgt = (w & 0x03FFFFFF) << 2
        if tgt not in (REG_WITH_BASES, REG_ONE_BASE, REG_NO_BASES):
            continue

        # Resolve $a0..$a3 by walking forward from the start of the enclosing function,
        # so a descriptor loaded early and moved into $a0 late still resolves. The scan
        # starts at the nearest preceding `addiu $sp, -N`, which is how every one of these
        # accessors begins.
        start = max(0, i - 400)
        for j in range(i, start, -1):
            v = words[j]
            if (v >> 26) == 0x09 and ((v >> 21) & 31) == 29 and ((v >> 16) & 31) == 29                and (v & 0x8000):
                start = j
                break
        regs = {}
        hi = {}
        for j in range(start, i):
            v = words[j]
            op = v >> 26
            if op == 0x0F:                      # lui rt, imm
                hi[(v >> 16) & 31] = v & 0xFFFF
            elif op in (0x09, 0x0D):            # addiu / ori rt, rs, imm
                rs = (v >> 21) & 31
                rt = (v >> 16) & 31
                lo = v & 0xFFFF
                if rs in hi:
                    val = (hi[rs] << 16) + ((lo - 0x10000) if (op == 0x09 and lo & 0x8000) else lo)
                    regs[rt] = val
                elif rs == 0:
                    regs[rt] = lo
            elif op == 0x00 and (v & 0x3F) in (0x21, 0x2D, 0x25):   # addu/daddu/or (move)
                rs = (v >> 21) & 31
                rt = (v >> 16) & 31
                rd = (v >> 11) & 31
                src = rs if rt == 0 else (rt if rs == 0 else None)
                if src is not None and src in regs:
                    regs[rd] = regs[src]
                elif src is not None:
                    regs.pop(rd, None)
        delay = words[i + 1] if i + 1 < len(words) else 0
        if (delay >> 26) == 0x09 and ((delay >> 21) & 31) == 0:
            regs[(delay >> 16) & 31] = delay & 0xFFFF

        name = cstr(read, regs[5]) if 5 in regs else None
        if not name or not re.match(r"^[0-9Qt]", name):
            continue
        entry = {
            "name": name,
            "descriptor": regs.get(4),
            "callsite": tbase + i * 4,
            "bases": [],
        }
        if tgt == REG_ONE_BASE and 6 in regs:
            entry["bases"].append({"ptr": regs[6], "flags": 0})
        elif tgt == REG_WITH_BASES and 6 in regs:
            count = regs.get(7, 0)
            entry["base_table"] = regs[6]
            # base table entries are {descriptor accessor or descriptor, flags...}
            for k in range(min(count, 8)):
                w0 = read(regs[6] + k * 8, 8)
                if not w0 or len(w0) < 8:
                    break
                p, flags = struct.unpack("<II", w0)
                entry["bases"].append({"ptr": p, "flags": flags})
        classes.append(entry)
    return classes


def demangle(n):
    """Just enough of the GCC 2.x scheme to read a leading <len><name>."""
    m = re.match(r"^(\d+)(.+)$", n)
    if m and len(m.group(2)) >= int(m.group(1)):
        return m.group(2)[:int(m.group(1))]
    return n


def main():
    argv = sys.argv[1:]
    out = None
    if "--json" in argv:
        k = argv.index("--json")
        out = argv[k + 1] if k + 1 < len(argv) else "rtti_map.json"
        del argv[k:k + 2]
    args = [a for a in argv if not a.startswith("--")]
    path = args[0] if args else DEFAULT_ELF
    classes = scan(path)
    classes.sort(key=lambda c: demangle(c["name"]))
    print("%d RTTI registrations" % len(classes))
    print()
    print("%-34s %-10s %-10s %s" % ("class", "descriptor", "callsite", "bases"))
    for c in classes:
        print("%-34s 0x%08X 0x%08X %s" % (
            demangle(c["name"])[:34],
            c["descriptor"] or 0,
            c["callsite"],
            ", ".join("0x%X" % b["ptr"] for b in c["bases"]) or "-"))
    if "--json" in sys.argv:
        out = sys.argv[sys.argv.index("--json") + 1]
        io.open(out, "w", encoding="utf-8").write(json.dumps(classes, indent=1))
        print("\nwrote", out)


if __name__ == "__main__":
    main()
