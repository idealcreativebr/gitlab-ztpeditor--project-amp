import idaapi, idautils, idc
idaapi.auto_wait()
L=[]
for h in idautils.Heads(0x31A1C8, 0x31A258):
    L.append("  0x%08X  %s" % (h, idc.generate_disasm_line(h,0)))
L.append("0x3C487C initial = 0x%08X" % idc.get_wide_dword(0x3C487C))
L.append("0x3C4880 initial = 0x%08X" % idc.get_wide_dword(0x3C4880))
for ea in (0x316F20, 0x316F60, 0x316F40, 0x316F50, 0x316F70):
    prev = ea; 
    L.append("0x%08X: %s | %s" % (ea, idc.generate_disasm_line(ea,0), idc.generate_disasm_line(ea+4,0)))
open(r"G:\Coding\PS2Recomp\Amplitude\fssema2.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
