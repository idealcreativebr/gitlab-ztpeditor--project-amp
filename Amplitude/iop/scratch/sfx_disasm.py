import idaapi, idautils, idc, ida_funcs, ida_ua
idaapi.auto_wait()
out = []
for lo, hi in [(0x291C, 0x2A58), (0x11C8, 0x1300), (0x860, 0x8F0)]:
    out.append("---- 0x%X-0x%X" % (lo, hi))
    ea = lo
    while ea < hi:
        ida_ua.create_insn(ea)
        out.append("  0x%08X  %s" % (ea, idc.generate_disasm_line(ea, 0)))
        ea += 4
open(r"G:\Coding\PS2Recomp\Amplitude\iop\scratch\sfx_disasm.txt", "w", encoding="utf-8").write("\n".join(out))
idc.qexit(0)
