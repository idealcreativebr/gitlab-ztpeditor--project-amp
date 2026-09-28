# Find data words equal to each target (vtable slots / function pointers), dump the surrounding
# words with names, and decompile listed functions. Input: vtab_in.txt lines:
#   find 0xADDR [count]    - words == ADDR in non-code segments; print `count` words from the hit - 1
#   dec 0xADDR             - decompile the function containing ADDR
#   dis 0xADDR             - disassemble the function containing ADDR
#   words 0xADDR count     - dump words at ADDR
#   refs 0xADDR            - xrefs to ADDR
import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_segment, ida_bytes, ida_name
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
SP = r"G:\Coding\PS2Recomp\Amplitude"
R = []
def p(s=""): R.append(str(s))
def nm(v):
    f = ida_funcs.get_func(v)
    if f:
        n = ida_funcs.get_func_name(f.start_ea)
        return n if f.start_ea == v else "%s+0x%X" % (n, v - f.start_ea)
    n = ida_name.get_name(v)
    return n or ""
def words(ea, count):
    for i in range(count):
        a = ea + 4 * i
        v = ida_bytes.get_dword(a)
        p("    %08X: %08X  %s" % (a, v, nm(v)))
segs = []
for s in idautils.Segments():
    seg = ida_segment.getseg(s)
    segs.append((seg.start_ea, seg.end_ea, ida_segment.get_segm_name(seg)))
for raw in open(SP + r"\vtab_in.txt").read().splitlines():
    parts = raw.split()
    if not parts or parts[0].startswith("#"):
        continue
    cmd = parts[0]
    ea = int(parts[1], 16)
    if cmd == "find":
        count = int(parts[2]) if len(parts) > 2 else 12
        p("######## find %X (%s)" % (ea, nm(ea)))
        pat = ea.to_bytes(4, "little")
        for lo, hi, name in segs:
            if name in (".text",):
                continue
            a = lo
            while a < hi:
                b = ida_bytes.get_bytes(a, min(0x10000, hi - a))
                if not b:
                    break
                i = b.find(pat)
                while i >= 0:
                    hit = a + i
                    if hit % 4 == 0:
                        p("  hit %08X [%s]" % (hit, name))
                        words(hit - 4, count)
                    i = b.find(pat, i + 1)
                a += 0x10000 - 3 if hi - a > 0x10000 else hi - a
    elif cmd == "words":
        p("######## words %X" % ea)
        words(ea, int(parts[2]) if len(parts) > 2 else 16)
    elif cmd == "refs":
        p("######## refs %X (%s)" % (ea, nm(ea)))
        for x in idautils.XrefsTo(ea, 0):
            p("  %X in %s" % (x.frm, nm(x.frm)))
    elif cmd in ("dec", "dis"):
        f = ida_funcs.get_func(ea)
        p("######## %s %X (%s)" % (cmd, ea, nm(ea)))
        if not f:
            p("  no function")
            continue
        p("  callers: " + ", ".join(sorted(set(nm(x.frm) for x in idautils.XrefsTo(f.start_ea, 0)))))
        if cmd == "dis":
            for h in idautils.Heads(f.start_ea, f.end_ea):
                p("  %08X  %s" % (h, idc.generate_disasm_line(h, 0)))
        else:
            try:
                p(str(ida_hexrays.decompile(f.start_ea)))
            except Exception as e:
                p("decompile failed: %s" % e)
open(SP + r"\vtab_out.txt", "w", encoding="utf-8", errors="replace").write("\n".join(R))
idc.qexit(0)
