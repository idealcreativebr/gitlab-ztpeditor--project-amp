import idaapi, idautils, idc, ida_funcs, ida_bytes
idaapi.auto_wait()
added=[int(x,16) for x in open(r"G:\Coding\PS2Recomp\Amplitude\added_functions.txt").read().split()]
R=[]
for t in added:
    f=ida_funcs.get_func(t)
    if f is not None and f.start_ea<=t<f.end_ea:
        continue
    R.append("=== 0x%X ===" % t)
    for a in range(t-16, t+16, 4):
        fl=ida_bytes.get_flags(a)
        R.append("  0x%08X  %-40s%s" % (a, idc.generate_disasm_line(a,0) if ida_bytes.is_code(fl) else "dd 0x%08X" % idc.get_wide_dword(a), "  <==" if a==t else ""))
open(r"G:\Coding\PS2Recomp\Amplitude\dump50.txt","w",encoding="utf-8").write("\n".join(R))
idc.qexit(0)
