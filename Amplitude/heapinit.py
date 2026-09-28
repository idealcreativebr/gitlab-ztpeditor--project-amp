import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_segment, ida_bytes
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
L=[]
def p(s=""): L.append(str(s))
def fname(ea):
    f=ida_funcs.get_func(ea); return ("%s@0x%X" % (ida_funcs.get_func_name(f.start_ea), f.start_ea)) if f else "?"
def decomp(ea, title):
    f=ida_funcs.get_func(ea)
    p("=== %s: %s (0x%08X-0x%08X) ===" % (title, fname(ea), f.start_ea if f else 0, f.end_ea if f else 0))
    try: p(str(ida_hexrays.decompile(ea)))
    except Exception as e: p("  decompile failed: %s" % e)
    p("")
# segments containing the globals
for ea in (0x515340, 0x5154C0, 0x3B23A0, 0x3B23A4, 0x3B23AC, 0x3B23B4):
    s=ida_segment.getseg(ea)
    p("0x%08X in seg %s [0x%X-0x%X] type=%s" % (ea, ida_segment.get_segm_name(s) if s else "?", s.start_ea if s else 0, s.end_ea if s else 0, s.type if s else -1))
p("")
# xrefs to heap table and state vars
for ea,label in ((0x515340,"heap table unk_515340"),(0x5154C0,"dword_5154C0 (heap index stack)"),(0x3B23A0,"dword_3B23A0 (init flag)"),(0x3B23A4,"dword_3B23A4 (stack depth)")):
    p("--- xrefs to %s ---" % label)
    seen=set()
    for x in idautils.XrefsTo(ea, 0):
        p("  0x%08X in %s" % (x.frm, fname(x.frm))); seen.add(ida_funcs.get_func(x.frm).start_ea if ida_funcs.get_func(x.frm) else None)
    p("")
# also scan for lui 0x52 / addiu 0x5340 style refs IDA may not xref: search immediate operands
p("--- instructions with operand value 0x515340 or 0x5154C0 ---")
funcs=set()
for seg_ea in idautils.Segments():
    s=ida_segment.getseg(seg_ea)
    if s.type != ida_segment.SEG_CODE: continue
    for h in idautils.Heads(s.start_ea, s.end_ea):
        for i in range(3):
            v=idc.get_operand_value(h,i)
            if v in (0x515340,0x5154C0,0x3B23A0,0x3B23A4):
                f=ida_funcs.get_func(h)
                if f: funcs.add(f.start_ea)
                p("  0x%08X %-40s %s" % (h, fname(h), idc.generate_disasm_line(h,0)))
p("")
for fea in [0x29A768, 0x299F40, 0x299F60, 0x29AB68]:
    decomp(fea, "listed")
for fea in sorted(funcs):
    if fea not in (0x29A768, 0x299F40, 0x299F60, 0x29AB68, 0x29A070):
        decomp(fea, "references heap globals")
open(r"G:\Coding\PS2Recomp\Amplitude\heapinit.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
