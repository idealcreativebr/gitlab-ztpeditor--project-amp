import idaapi, idautils, idc, ida_funcs, ida_hexrays
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ida_funcs.get_func_name(f.start_ea) if f else "?"
for ea in (0x31A1C8, 0x31A218, 0x31A258, 0x319CC8, 0x319E20):
    f=ida_funcs.get_func(ea)
    if not f: p("no func at 0x%X" % ea); continue
    p("=== %s 0x%08X-0x%08X ===" % (fn(ea), f.start_ea, f.end_ea))
    try: p(str(ida_hexrays.decompile(f.start_ea)))
    except Exception as e: p("  decompile failed: %s" % e)
    callers = sorted({ida_funcs.get_func(x.frm).start_ea for x in idautils.XrefsTo(f.start_ea, 0) if ida_funcs.get_func(x.frm)})
    p("  callers: " + ", ".join("%s@0x%X" % (fn(c), c) for c in callers[:12]) + (" ... (%d total)" % len(callers) if len(callers) > 12 else ""))
    p("")
open(r"G:\Coding\PS2Recomp\Amplitude\fssema.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
