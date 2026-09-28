import idaapi, idautils, idc, ida_funcs, ida_hexrays
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ida_funcs.get_func_name(f.start_ea) if f else "?"
def dec(ea, title):
    f=ida_funcs.get_func(ea)
    if not f: p("no func at 0x%X" % ea); return None
    p("=== %s %s 0x%08X-0x%08X ===" % (title, fn(ea), f.start_ea, f.end_ea))
    try: p(str(ida_hexrays.decompile(f.start_ea)))
    except Exception as e: p("  decompile failed: %s" % e)
    p("")
    return f
f=dec(0x2903DC, "sceCdRead caller (ra)")
if f:
    callers = sorted({ida_funcs.get_func(x.frm).start_ea for x in idautils.XrefsTo(f.start_ea, 0) if ida_funcs.get_func(x.frm)})
    p("callers: " + ", ".join("0x%X" % c for c in callers))
    for c in callers[:4]: dec(c, "caller")
dec(0x28E7EC, "stall pc")
dec(0x28E218, "search caller")
open(r"G:\Coding\PS2Recomp\Amplitude\arkread.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
