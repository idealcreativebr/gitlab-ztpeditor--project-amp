# Instructions whose text contains any of the patterns in disp_in.txt (first line: lo hi range),
# grouped by function. Output disp_out.txt.
import idaapi, idautils, idc, ida_funcs
idaapi.auto_wait()
SP = r"G:\Coding\PS2Recomp\Amplitude"
lines = [l.strip() for l in open(SP + r"\disp_in.txt").read().splitlines() if l.strip()]
lo, hi = [int(x, 16) for x in lines[0].split()]
pats = lines[1:]
R = []
for h in idautils.Heads(lo, hi):
    if not idc.is_code(idc.get_full_flags(h)):
        continue
    t = idc.generate_disasm_line(h, 0)
    for p in pats:
        if p in t:
            f = ida_funcs.get_func(h)
            R.append("%08X %-14s %s" % (h, ("sub_%X" % f.start_ea) if f else "-", t))
            break
open(SP + r"\disp_out.txt", "w").write("\n".join(R))
idc.qexit(0)
