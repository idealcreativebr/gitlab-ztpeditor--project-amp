import idaapi, idautils, idc, ida_funcs, ida_hexrays
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
R=[]
def p(s=""): R.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ("%s[0x%X-0x%X]" % (ida_funcs.get_func_name(f.start_ea), f.start_ea, f.end_ea)) if f else "NONE"
for ea in (0x126658, 0x1267A8):
    p("0x%X in %s" % (ea, fn(ea)))
p("--- disasm around 0x126658 ---")
for h in idautils.Heads(0x126600, 0x126680): p("  0x%08X  %s" % (h, idc.generate_disasm_line(h,0)))
f=ida_funcs.get_func(0x126658)
if f:
    try: p(str(ida_hexrays.decompile(f.start_ea)))
    except Exception as e: p("decompile failed: %s" % e)
    p("callers/refs of %s:" % fn(f.start_ea))
    for x in idautils.XrefsTo(f.start_ea, 0): p("  0x%X in %s type %d" % (x.frm, fn(x.frm), x.type))
f2=ida_funcs.get_func(0x1267A8)
if f2 and (not f or f2.start_ea != f.start_ea):
    try: p(str(ida_hexrays.decompile(f2.start_ea)))
    except Exception as e: p("decompile failed: %s" % e)
open(r"G:\Coding\PS2Recomp\Amplitude\nullcall.txt","w",encoding="utf-8").write("\n".join(R))
idc.qexit(0)
