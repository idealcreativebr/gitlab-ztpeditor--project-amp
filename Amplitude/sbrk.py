import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_segment
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ("%s" % ida_funcs.get_func_name(f.start_ea)) if f else "?"
# find syscall stubs: li $v1, N ; syscall
stubs={}
for seg_ea in idautils.Segments():
    s=ida_segment.getseg(seg_ea)
    if s.type != ida_segment.SEG_CODE: continue
    for h in idautils.Heads(s.start_ea, s.end_ea):
        if idc.print_insn_mnem(h)=="syscall":
            prev=idc.prev_head(h)
            if idc.print_insn_mnem(prev)=="li" and idc.print_operand(prev,0)=="$v1":
                n=idc.get_operand_value(prev,1) & 0xFFFFFFFF
                stubs.setdefault(n,[]).append(prev)
for n in sorted(stubs):
    if n in (0x3C,0x3D,0x3E,0x2F,0xFFFFFFC4,0xFFFFFFC3,0xFFFFFFC2):
        for ea in stubs[n]:
            f=ida_funcs.get_func(ea)
            p("syscall 0x%X stub at 0x%08X func %s" % (n, ea, fn(ea)))
            if f:
                for x in idautils.XrefsTo(f.start_ea,0):
                    p("    called from 0x%08X in %s" % (x.frm, fn(x.frm)))
p("")
def dec(ea,title=""):
    f=ida_funcs.get_func(ea)
    if not f: p("no func at 0x%X"%ea); return
    p("=== %s %s 0x%08X-0x%08X ===" % (title, ida_funcs.get_func_name(f.start_ea), f.start_ea, f.end_ea))
    try: p(str(ida_hexrays.decompile(f.start_ea)))
    except Exception as e: p("  failed: %s" % e)
    p("")
def dis(ea, n=60):
    f=ida_funcs.get_func(ea)
    p("=== disasm %s ===" % fn(ea))
    for i,h in enumerate(idautils.Heads(f.start_ea, f.end_ea)):
        if i>=n: break
        p("  0x%08X  %s" % (h, idc.generate_disasm_line(h,0)))
    p("")
# entry / crt0
dec(0x100010,"entry"); dis(0x100010, 80)
# callers of EndOfHeap stub -> likely sbrk
for n in (0x3E,):
    for ea in stubs.get(n,[]):
        f=ida_funcs.get_func(ea)
        for x in idautils.XrefsTo(f.start_ea,0):
            dec(x.frm,"EndOfHeap caller")
open(r"G:\Coding\PS2Recomp\Amplitude\sbrk.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
