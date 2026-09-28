# Headless: list the functions in [START, END) with their size and callers (session 18, used to
# map the libnetb / msifrpc client in the EE ELF). Range from ida_funcs_range.txt: "0xSTART 0xEND".
import idaapi, idautils, idc, ida_funcs
idaapi.auto_wait()
BASE = r"G:\Coding\PS2Recomp\Amplitude"
start, end = [int(x, 16) for x in open(BASE + r"\ida_funcs_range.txt").read().split()[:2]]
out = []
for ea in idautils.Functions(start, end):
    f = ida_funcs.get_func(ea)
    callers = sorted(set(ida_funcs.get_func(x).start_ea for x in idautils.CodeRefsTo(ea, 0) if ida_funcs.get_func(x)))
    out.append("0x%X size=0x%X %s callers=%d %s" % (ea, f.end_ea - f.start_ea, ida_funcs.get_func_name(ea),
               len(callers), " ".join("0x%X" % c for c in callers[:12])))
open(BASE + r"\ida_funcs_range_out.txt", "w").write("\n".join(out))
idc.qexit(0)
