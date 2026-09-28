import idaapi, idautils, idc, ida_funcs, ida_name, ida_segment, ida_nalt, ida_bytes, ida_xref
import os, struct
idaapi.auto_wait()
OUT = os.path.splitext(ida_nalt.get_input_file_path())[0] + ".sfx.txt"
L=[]
def p(s=""): L.append(str(s))
import ida_hexrays
hx = ida_hexrays.init_hexrays_plugin()

# ---- parse IRX import tables directly from the .text segment ----
# header: magic(4) ver(4) flags(4) name(8) then 8-byte stubs: jr $ra ; addiu $zero,$zero,ordinal
text = None
for s in idautils.Segments():
    seg = ida_segment.getseg(s)
    if ida_segment.get_segm_name(seg) == ".text":
        text = (seg.start_ea, seg.end_ea)
assert text
stub_map = {}   # ea -> (lib, ordinal)
ea = text[0]
p("=== IRX import tables ===")
while ea < text[1]-4:
    if ida_bytes.get_dword(ea) == 0x41E00000:
        lib = ida_bytes.get_bytes(ea+12, 8).split(b'\0')[0].decode('ascii','replace')
        p("  lib '%s' table @0x%08X" % (lib, ea))
        s_ea = ea+20
        while s_ea < text[1]-8:
            w0 = ida_bytes.get_dword(s_ea)
            w1 = ida_bytes.get_dword(s_ea+4)
            if w0 != 0x03E00008: break
            ordi = w1 & 0xFFFF
            stub_map[s_ea] = (lib, ordi)
            s_ea += 8
        p("     %d stubs" % ((s_ea-(ea+20))//8))
        ea = s_ea
    else:
        ea += 4
p("")

# ---- rename stubs so the decompiler shows them ----
for sea,(lib,ordi) in stub_map.items():
    ida_funcs.add_func(sea, sea+8)
    ida_name.set_name(sea, "%s_%d" % (lib, ordi), ida_name.SN_NOCHECK|ida_name.SN_FORCE)

p("=== import stub usage (callers) ===")
rows=[]
for sea,(lib,ordi) in sorted(stub_map.items()):
    callers=set()
    for x in idautils.XrefsTo(sea):
        f = ida_funcs.get_func(x.frm)
        if f: callers.add(f.start_ea)
    if callers:
        rows.append((lib, ordi, sea, sorted(callers)))
for lib,ordi,sea,callers in rows:
    p("  %-9s ord=%-4d stub=0x%08X  called from: %s" % (lib, ordi, sea, ", ".join("0x%X"%c for c in callers[:6])))
p("")

# ---- entry point chain ----
p("=== entry (start) decompiled ===")
st = ida_name.get_name_ea(idaapi.BADADDR, "start")
if st == idaapi.BADADDR: st = 0x230
try: p(str(ida_hexrays.decompile(st)))
except Exception as e: p("  failed: %s" % e)
p("")

open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
