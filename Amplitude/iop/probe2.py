import idaapi, idautils, idc, ida_funcs, ida_name, ida_segment, ida_nalt, ida_bytes
import os
idaapi.auto_wait()
OUT = os.path.splitext(ida_nalt.get_input_file_path())[0] + ".probe2.txt"
L=[]
def p(s=""): L.append(str(s))

import ida_hexrays
hx = ida_hexrays.init_hexrays_plugin()

# ---- all strings ----
p("=== strings ===")
for s in idautils.Strings():
    t = str(s).strip()
    if len(t) > 2:
        p("  0x%08X  %s" % (s.ea, t))
p("")

# ---- every operand equal to the SID, any encoding ----
TARGET = 0x80020009
p("=== SID 0x%08X operand hits ===" % TARGET)
owners=set()
for f in idautils.Functions():
    for ea in idautils.FuncItems(f):
        for n in range(4):
            try: v = idc.get_operand_value(ea, n)
            except Exception: break
            if v == TARGET:
                p("  0x%08X  %-40s  in %s" % (ea, idc.generate_disasm_line(ea,0), ida_funcs.get_func_name(f)))
                owners.add(f)
p("")

# ---- raw byte search for the constant in data ----
p("=== SID as data word ===")
for seg in idautils.Segments():
    s = ida_segment.getseg(seg)
    ea = s.start_ea
    while ea < s.end_ea - 4:
        if ida_bytes.get_dword(ea) == TARGET:
            p("  0x%08X in %s" % (ea, ida_segment.get_segm_name(s)))
        ea += 4
p("")

# ---- call graph: which functions are reached from start ----
p("=== functions by size (top 20) ===")
fl = [(ida_funcs.get_func(f).size(), f) for f in idautils.Functions()]
for sz, f in sorted(fl, reverse=True)[:20]:
    p("  0x%08X  %-24s %d bytes" % (f, ida_funcs.get_func_name(f), sz))
p("")

if hx and owners:
    for f in sorted(owners):
        p("=== decompiled %s (0x%08X) ===" % (ida_funcs.get_func_name(f), f))
        try: p(str(ida_hexrays.decompile(f)))
        except Exception as e: p("  failed: %s" % e)
        p("")

open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
