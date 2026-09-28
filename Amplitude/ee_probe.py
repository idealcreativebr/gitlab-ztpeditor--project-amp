import idaapi, idautils, idc, ida_funcs, ida_name, ida_nalt, ida_bytes, ida_segment
import os
idaapi.auto_wait()
OUT = "G:\Coding\PS2Recomp\Amplitude\ee_rpc.txt"
L=[]
def p(s=""): L.append(str(s))
import ida_hexrays
hx = ida_hexrays.init_hexrays_plugin()
p("processor  : %s" % idaapi.inf_get_procname())
p("decompiler : %s" % ("yes" if hx else "no"))
p("functions  : %d" % len(list(idautils.Functions())))
p("")

SIDS = {0x75433178:"synth", 0x75433776:"softFX"}
owners={}
for f in idautils.Functions():
    for ea in idautils.FuncItems(f):
        for n in range(4):
            try: v = idc.get_operand_value(ea, n)
            except Exception: break
            if v in SIDS:
                owners.setdefault((v,f), []).append(ea)
p("=== SID references in EE code ===")
for (sid,f),eas in sorted(owners.items()):
    p("  SID 0x%08X (%s) in %s (0x%08X)" % (sid, SIDS[sid], ida_funcs.get_func_name(f), f))
    for ea in eas:
        p("      0x%08X  %s" % (ea, idc.generate_disasm_line(ea,0)))
p("")
if hx:
    for (sid,f) in sorted(owners.keys()):
        p("=== decompiled 0x%08X (SID %s) ===" % (f, SIDS[sid]))
        try: p(str(ida_hexrays.decompile(f)))
        except Exception as e: p("  failed: %s" % e)
        p("")
open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
