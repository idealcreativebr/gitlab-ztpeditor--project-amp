import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_segment
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
R=[]
def p(s=""): R.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ("%s@0x%X" % (ida_funcs.get_func_name(f.start_ea), f.start_ea)) if f else "NONE@0x%X" % ea
def refs(ea, depth, seen):
    if depth > 6 or ea in seen: return
    seen.add(ea)
    for x in idautils.XrefsTo(ea, 0):
        seg = ida_segment.getseg(x.frm)
        sname = ida_segment.get_segm_name(seg) if seg else "?"
        f = ida_funcs.get_func(x.frm)
        p("%s%s <- 0x%X in %s [%s]" % ("  " * depth, fn(ea), x.frm, fn(x.frm) if f else "(data)", sname))
        if f: refs(f.start_ea, depth + 1, seen)
p("=== who constructs the singleton (sub_26B088) ===")
refs(0x26B088, 0, set())
p("=== how sub_126400 is reached ===")
refs(0x126400, 0, set())
p("=== sub_26A090 ===")
try: p(str(ida_hexrays.decompile(0x26A090))[:3000])
except Exception as e: p("decompile failed: %s" % e)
open(r"G:\Coding\PS2Recomp\Amplitude\ctorchain.txt","w",encoding="utf-8").write("\n".join(R))
idc.qexit(0)
