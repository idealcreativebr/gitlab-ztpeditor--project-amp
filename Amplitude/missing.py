import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_segment, ida_bytes
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ("%s@0x%X-0x%X" % (ida_funcs.get_func_name(f.start_ea), f.start_ea, f.end_ea)) if f else "NO FUNCTION"
T=0x37C858
s=ida_segment.getseg(T)
p("target 0x%X: segment %s, containing function: %s, is code: %s" % (T, ida_segment.get_segm_name(s) if s else "?", fn(T), ida_bytes.is_code(ida_bytes.get_flags(T))))
p("name at target: %s" % idc.get_name(T))
p("--- bytes/disasm around target ---")
ea=T-0x20
for i in range(24):
    p("  0x%08X  %s" % (ea, idc.generate_disasm_line(ea,0) if ida_bytes.is_code(ida_bytes.get_flags(ea)) else "db/dd 0x%08X" % idc.get_wide_dword(ea)))
    ea+=4
p("--- data xrefs to target ---")
for x in idautils.XrefsTo(T,0): p("  from 0x%X (%s) type %d" % (x.frm, fn(x.frm), x.type))
p("--- caller site 0x221988 in %s ---" % fn(0x221988))
for h in idautils.Heads(0x221960, 0x2219A0): p("  0x%08X  %s" % (h, idc.generate_disasm_line(h,0)))
try: p(str(ida_hexrays.decompile(0x221988)))
except Exception as e: p("decompile failed: %s" % e)
open(r"G:\Coding\PS2Recomp\Amplitude\missing.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
