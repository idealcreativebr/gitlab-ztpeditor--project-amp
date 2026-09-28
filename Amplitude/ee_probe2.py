import idaapi, idautils, idc, ida_funcs, ida_name, ida_bytes
idaapi.auto_wait()
OUT="G:\Coding\PS2Recomp\Amplitude\ee_rpc2.txt"
L=[]
def p(s=""): L.append(str(s))
import ida_hexrays
ida_hexrays.init_hexrays_plugin()

for sid_ea,label in []:
    p("=== xrefs to 0x%08X (%s) ===" % (sid_ea,label))
    fns=set()
    for x in idautils.XrefsTo(sid_ea):
        f=ida_funcs.get_func(x.frm)
        nm = ida_funcs.get_func_name(f.start_ea) if f else "?"
        p("  0x%08X  %-44s in %s" % (x.frm, idc.generate_disasm_line(x.frm,0), nm))
        if f: fns.add(f.start_ea)
    if not fns:
        p("  (no direct xrefs - scanning for address materialisation)")
        hi = (sid_ea >> 16) & 0xFFFF
        lo = sid_ea & 0xFFFF
        for f in idautils.Functions():
            prev=None
            for ea in idautils.FuncItems(f):
                m=idc.print_insn_mnem(ea).lower()
                if m=="lui" and idc.get_operand_value(ea,1) in (hi, hi+1): prev=ea
                elif prev and m in ("lw","addiu","ld"):
                    v=idc.get_operand_value(ea,1)
                    if v in (lo, lo-0x10000):
                        p("  0x%08X  %s (via lui 0x%08X)" % (ea, idc.generate_disasm_line(ea,0), prev))
                        fns.add(f); prev=None
    for f in sorted(fns):
        p("")
        p("--- decompiled 0x%08X ---" % f)
        try: p(str(ida_hexrays.decompile(f)))
        except Exception as e: p("  failed: %s" % e)
    p("")
open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)

L2=[]
def q(s=""): L2.append(str(s))
for t in (0x319A80, 0x24D7F8):
    q("=== sub_%X ===" % t)
    try: q(str(ida_hexrays.decompile(t)))
    except Exception as e: q("  failed: %s" % e)
    q("")
# xrefs to the RPC wrapper = every command site
import ida_funcs as _f
cnt={}
for x in idautils.XrefsTo(0x319A80):
    fn=_f.get_func(x.frm)
    if fn: cnt[fn.start_ea]=cnt.get(fn.start_ea,0)+1
q("=== callers of sub_319A80: %d distinct functions, %d call sites ===" % (len(cnt), sum(cnt.values())))
for f,c in sorted(cnt.items()):
    q("  0x%08X  calls=%d" % (f,c))
open("G:\Coding\PS2Recomp\Amplitude\ee_rpc3.txt","w",encoding="utf-8",errors="replace").write("\n".join(L2))
