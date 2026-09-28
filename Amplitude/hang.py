import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_name
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
for ea,label in ((0x29a0d8,"HANG PC"),(0x29ac84,"RETURN ADDR (caller)")):
    f=ida_funcs.get_func(ea)
    p("=== %s 0x%08X -> function %s (0x%08X - 0x%08X) ===" % (
        label, ea, ida_funcs.get_func_name(f.start_ea) if f else "?",
        f.start_ea if f else 0, f.end_ea if f else 0))
    if f:
        p("--- disassembly around the target ---")
        for h in idautils.Heads(max(f.start_ea, ea-0x40), min(f.end_ea, ea+0x40)):
            mark = "  <== PC" if h==ea else ""
            p("  0x%08X  %s%s" % (h, idc.generate_disasm_line(h,0), mark))
        p("--- decompiled ---")
        try: p(str(ida_hexrays.decompile(f.start_ea)))
        except Exception as e: p("  failed: %s" % e)
    p("")
open(r"G:\Coding\PS2Recomp\Amplitude\hang.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
