import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_bytes
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
R=[]
def p(s=""): R.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ("%s@0x%X" % (ida_funcs.get_func_name(f.start_ea), f.start_ea)) if f else "NONE"
G=0x3B0CAC
p("initial value of 0x%X: 0x%08X" % (G, idc.get_wide_dword(G)))
writers=set()
for x in idautils.XrefsTo(G, 0):
    line=idc.generate_disasm_line(x.frm,0)
    p("  xref 0x%X %-28s %s" % (x.frm, fn(x.frm), line))
    if line.startswith("sw"): writers.add(ida_funcs.get_func(x.frm).start_ea)
for w in sorted(writers):
    p("=== writer %s ===" % fn(w))
    try: p(str(ida_hexrays.decompile(w))[:2500])
    except Exception as e: p("decompile failed: %s" % e)
    p("  callers: " + ", ".join(fn(x.frm) for x in idautils.XrefsTo(w,0)))
p("=== sub_1266F0 (running callback) ===")
try: p(str(ida_hexrays.decompile(0x1266F0))[:1800])
except Exception as e: p("decompile failed: %s" % e)
p("  refs to sub_1266F0: " + ", ".join("0x%X %s" % (x.frm, fn(x.frm)) for x in idautils.XrefsTo(0x1266F0,0)))
open(r"G:\Coding\PS2Recomp\Amplitude\objwriters.txt","w",encoding="utf-8").write("\n".join(R))
idc.qexit(0)
