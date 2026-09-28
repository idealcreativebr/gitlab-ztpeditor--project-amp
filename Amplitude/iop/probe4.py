import idaapi, idautils, idc, ida_funcs, ida_name, ida_segment, ida_nalt, ida_bytes
import os
idaapi.auto_wait()
OUT = os.path.splitext(ida_nalt.get_input_file_path())[0] + ".sfx3.txt"
L=[]
def p(s=""): L.append(str(s))
import ida_hexrays
ida_hexrays.init_hexrays_plugin()

# re-resolve and rename import stubs (fresh db each run)
text=None
for s in idautils.Segments():
    seg=ida_segment.getseg(s)
    if ida_segment.get_segm_name(seg)==".text": text=(seg.start_ea,seg.end_ea)
ea=text[0]
while ea < text[1]-4:
    if ida_bytes.get_dword(ea)==0x41E00000:
        lib=ida_bytes.get_bytes(ea+12,8).split(b'\0')[0].decode('ascii','replace')
        s_ea=ea+20
        while s_ea<text[1]-8 and ida_bytes.get_dword(s_ea)==0x03E00008:
            ida_funcs.add_func(s_ea,s_ea+8)
            ida_name.set_name(s_ea,"%s_%d"%(lib,ida_bytes.get_dword(s_ea+4)&0xFFFF),
                              ida_name.SN_NOCHECK|ida_name.SN_FORCE)
            s_ea+=8
        ea=s_ea
    else: ea+=4

for target in (0x1F4,):
    p("=== sub_%X ===" % target)
    try: p(str(ida_hexrays.decompile(target)))
    except Exception as e: p("  failed: %s" % e)
    p("")

open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
