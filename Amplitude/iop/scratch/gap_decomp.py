# Headless: create functions in the gap after sub_5388 (up to sub_5730) and decompile them.
import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_ua, ida_bytes
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
out = []
ea = ida_funcs.get_func(0x5388).end_ea
out.append("sub_5388 ends at 0x%X" % ea)
while ea < 0x5730:
    # skip padding (nop / zero words)
    while ea < 0x5730 and ida_bytes.get_dword(ea) == 0:
        ea += 4
    if ea >= 0x5730:
        break
    ida_ua.create_insn(ea)
    ok = ida_funcs.add_func(ea)
    f = ida_funcs.get_func(ea)
    if not f:
        out.append("could not create a function at 0x%X" % ea)
        ea += 4
        continue
    idaapi.auto_wait()
    f = ida_funcs.get_func(ea)
    out.append("")
    out.append("################ 0x%X-0x%X" % (f.start_ea, f.end_ea))
    out.append("refs: " + " ".join("0x%X" % x.frm for x in idautils.XrefsTo(f.start_ea, 0)))
    try:
        out.append(str(ida_hexrays.decompile(f.start_ea)))
    except Exception as e:
        out.append("(decompile failed: %s)" % e)
        for h in idautils.Heads(f.start_ea, f.end_ea):
            out.append("  0x%08X  %s" % (h, idc.generate_disasm_line(h, 0)))
    ea = f.end_ea
open(r"G:\Coding\PS2Recomp\Amplitude\iop\scratch\gap_decomp.txt", "w", encoding="utf-8").write("\n".join(out))
idc.qexit(0)
