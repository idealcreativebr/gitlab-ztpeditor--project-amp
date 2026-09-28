import idaapi, idautils, idc, ida_funcs
idaapi.auto_wait()
import ida_hexrays
ida_hexrays.init_hexrays_plugin()
L=[]
def q(s=""): L.append(str(s))
for t in (0x319A80, 0x24D7F8):
    q("=== sub_%X ===" % t)
    try: q(str(ida_hexrays.decompile(t)))
    except Exception as e: q("  failed: %s" % e)
    q("")
cnt={}
for x in idautils.XrefsTo(0x319A80):
    fn=ida_funcs.get_func(x.frm)
    if fn: cnt.setdefault(fn.start_ea,[]).append(x.frm)
q("=== callers of sub_319A80: %d functions, %d call sites ===" % (len(cnt), sum(len(v) for v in cnt.values())))
for f,sites in sorted(cnt.items()):
    q("  0x%08X  %d call(s)" % (f,len(sites)))
open("G:\Coding\PS2Recomp\Amplitude\ee_rpc3.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
