# Session 22: data references by kind (write/read/offset) to the addresses in ida_xrefw.txt.
import idautils, idc, ida_funcs, ida_auto, ida_xref
ida_auto.auto_wait()
base = "G:/Coding/PS2Recomp/Amplitude/"
out = open(base + "ida_xrefw_out.txt", "w")
kinds = {ida_xref.dr_W: "WRITE", ida_xref.dr_R: "read", ida_xref.dr_O: "offset"}
for line in open(base + "ida_xrefw.txt"):
    ea = int(line.strip(), 16)
    out.write("## %X\n" % ea)
    for x in idautils.XrefsTo(ea):
        f = ida_funcs.get_func(x.frm)
        k = kinds.get(x.type, str(x.type))
        if k != "read":
            out.write("  %-6s %X in %s: %s\n" % (k, x.frm, ("sub_%X" % f.start_ea) if f else "-", idc.GetDisasm(x.frm)))
out.close()
idc.qexit(0)
