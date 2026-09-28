import idaapi, idautils, idc, ida_funcs, ida_ua
idaapi.auto_wait()
out = []
for lo, hi in [(0x5540, 0x5730)]:
    out.append("---- 0x%X-0x%X" % (lo, hi))
    ea = lo
    while ea < hi:
        ida_ua.create_insn(ea)
        f = ida_funcs.get_func(ea)
        out.append("  0x%08X  %-60s %s" % (ea, idc.generate_disasm_line(ea, 0), ida_funcs.get_func_name(f.start_ea) if f else ""))
        ea += 4
open(r"G:\Coding\PS2Recomp\Amplitude\iop\scratch\gap_disasm.txt", "w", encoding="utf-8").write("\n".join(out))
idc.qexit(0)
