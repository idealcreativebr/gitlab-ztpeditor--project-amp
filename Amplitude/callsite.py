import idaapi, idautils, idc, ida_funcs, ida_bytes
idaapi.auto_wait()
R=[]
f=ida_funcs.get_func(0x28CB38)
for h in idautils.Heads(f.start_ea, f.end_ea):
    if idc.print_insn_mnem(h)=="jal" and idc.get_operand_value(h,0)==0x289128:
        R.append("call at 0x%X:" % h)
        for a in idautils.Heads(h-0x30, h+0x10):
            R.append("  0x%08X  %s" % (a, idc.generate_disasm_line(a,0)))
R.append("--- refs to 0x41B848 ---")
for x in idautils.XrefsTo(0x41B848,0):
    g=ida_funcs.get_func(x.frm); R.append("  0x%X in %s: %s" % (x.frm, ida_funcs.get_func_name(g.start_ea) if g else "-", idc.generate_disasm_line(x.frm,0)))
R.append("--- refs to 0x47FDD8 (cleaned name) ---")
for x in idautils.XrefsTo(0x47FDD8,0):
    g=ida_funcs.get_func(x.frm); R.append("  0x%X in %s: %s" % (x.frm, ida_funcs.get_func_name(g.start_ea) if g else "-", idc.generate_disasm_line(x.frm,0)))
R.append("--- segment of 0x41B848: %s ; item: %s" % (idc.get_segm_name(0x41B848), idc.generate_disasm_line(0x41B848,0)))
open(r"G:\Coding\PS2Recomp\Amplitude\callsite.txt","w",encoding="utf-8").write("\n".join(R))
idc.qexit(0)
