import idaapi, idautils, idc, ida_funcs
idaapi.auto_wait()
L=[]
for h in idautils.Heads(0x29A0BC, 0x29A150):
    L.append("  0x%08X  %s" % (h, idc.generate_disasm_line(h,0)))
open(r"G:\Coding\PS2Recomp\Amplitude\loop.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
