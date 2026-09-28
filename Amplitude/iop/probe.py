import idaapi, idautils, idc, ida_funcs, ida_name, ida_segment, ida_nalt, ida_xref
import os
idaapi.auto_wait()

OUT = os.path.splitext(ida_nalt.get_input_file_path())[0] + ".probe.txt"
L = []
def p(s=""): L.append(str(s))

p("input     : %s" % ida_nalt.get_input_file_path())
p("processor : %s" % idaapi.inf_get_procname())
p("")

p("=== segments ===")
for s in idautils.Segments():
    seg = ida_segment.getseg(s)
    p("  %-10s 0x%08X - 0x%08X  (%d bytes)" % (ida_segment.get_segm_name(seg), seg.start_ea, seg.end_ea, seg.end_ea-seg.start_ea))
p("")

hx = False
try:
    import ida_hexrays
    hx = ida_hexrays.init_hexrays_plugin()
except Exception as e:
    p("hexrays error: %s" % e)
p("=== decompiler: %s ===" % ("AVAILABLE" if hx else "NOT AVAILABLE"))
p("")

funcs = list(idautils.Functions())
p("=== %d functions ===" % len(funcs))
p("")

# named symbols IDA resolved (IRX import stubs)
p("=== named symbols (import stubs / exports) ===")
named = []
for ea, nm in idautils.Names():
    if not nm.startswith(("sub_","loc_","unk_","byte_","word_","dword_","off_","asc_","jpt_","def_")):
        named.append((ea, nm))
for ea, nm in sorted(named)[:80]:
    p("  0x%08X  %s" % (ea, nm))
p("  (%d named total)" % len(named))
p("")

# locate the SID
TARGET = 0x80020009
p("=== references to SID 0x%08X ===" % TARGET)
owners = []
for f in funcs:
    hi = None
    for ea in idautils.FuncItems(f):
        m = idc.print_insn_mnem(ea).lower()
        if m == "lui" and idc.get_operand_value(ea,1) == (TARGET>>16):
            hi = ea
        elif m in ("ori","addiu") and hi is not None:
            lo = idc.get_operand_value(ea,2)
            if lo == (TARGET & 0xFFFF):
                owners.append((f, ea))
                hi = None
for f, ea in owners:
    p("  built at 0x%08X inside %s (0x%08X)" % (ea, ida_funcs.get_func_name(f), f))
p("")

if hx:
    done = set()
    for f, ea in owners:
        if f in done: continue
        done.add(f)
        p("=== decompiled: %s (0x%08X) ===" % (ida_funcs.get_func_name(f), f))
        try:
            p(str(ida_hexrays.decompile(f)))
        except Exception as e:
            p("  failed: %s" % e)
        p("")

open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
