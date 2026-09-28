import idaapi, idautils, idc, ida_funcs, ida_hexrays
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
def dis(ea):
    f=ida_funcs.get_func(ea)
    p("=== disasm %s 0x%08X-0x%08X ===" % (ida_funcs.get_func_name(f.start_ea), f.start_ea, f.end_ea))
    for h in idautils.Heads(f.start_ea, f.end_ea):
        p("  0x%08X  %s" % (h, idc.generate_disasm_line(h,0)))
    p("")
def dec(ea):
    f=ida_funcs.get_func(ea)
    p("=== decomp %s 0x%08X-0x%08X ===" % (ida_funcs.get_func_name(f.start_ea), f.start_ea, f.end_ea))
    try: p(str(ida_hexrays.decompile(ea)))
    except Exception as e: p("  failed: %s" % e)
    p("")
for ea in (0x299E38, 0x299FB8, 0x316E10):
    dec(ea); dis(ea)
# callees of 0x299E38 one level down
f=ida_funcs.get_func(0x299E38)
callees=set()
for h in idautils.Heads(f.start_ea, f.end_ea):
    for x in idautils.XrefsFrom(h, 0):
        if x.type in (idaapi.fl_CN, idaapi.fl_CF):
            g=ida_funcs.get_func(x.to)
            if g and g.start_ea not in (0x299E38,): callees.add(g.start_ea)
for c in sorted(callees):
    dec(c); dis(c)
p("--- initial .data values ---")
for ea in (0x3B2398, 0x3B239C, 0x3B23A0, 0x3B23A4, 0x3B23A8, 0x3B23AC, 0x3B23B0, 0x3B23B4):
    p("  0x%08X = 0x%08X" % (ea, idc.get_wide_dword(ea)))
open(r"G:\Coding\PS2Recomp\Amplitude\heapinit2.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
