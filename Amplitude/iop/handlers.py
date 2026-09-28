import idaapi, idautils, idc, ida_funcs, ida_name, ida_segment, ida_nalt, ida_bytes
import os
idaapi.auto_wait()
OUT = os.path.splitext(ida_nalt.get_input_file_path())[0] + ".tick.txt"
L=[]
def p(s=""): L.append(str(s))
import ida_hexrays
ida_hexrays.init_hexrays_plugin()

# --- resolve + name IRX import stubs ---
LIBSD = {4:"sceSdInit",5:"sceSdSetParam",6:"sceSdGetParam",7:"sceSdSetSwitch",
 8:"sceSdGetSwitch",9:"sceSdSetAddr",10:"sceSdGetAddr",11:"sceSdSetCoreAttr",
 12:"sceSdGetCoreAttr",13:"sceSdNote2Pitch",14:"sceSdPitch2Note",15:"sceSdProcBatch",
 16:"sceSdProcBatchEx",17:"sceSdVoiceTrans",18:"sceSdBlockTrans",19:"sceSdVoiceTransStatus",
 20:"sceSdBlockTransStatus",21:"sceSdSetTransCallback",22:"sceSdSetTransIntrHandler",
 23:"sceSdSetIRQCallback",24:"sceSdSetEffectAttr",25:"sceSdGetEffectAttr"}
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
            o=ida_bytes.get_dword(s_ea+4)&0xFFFF
            nm = LIBSD.get(o,"%s_%d"%(lib,o)) if lib=="libsd" else "%s_%d"%(lib,o)
            ida_funcs.add_func(s_ea,s_ea+8)
            ida_name.set_name(s_ea,nm,ida_name.SN_NOCHECK|ida_name.SN_FORCE)
            s_ea+=8
        ea=s_ea
    else: ea+=4

# --- locate TickCallbackFunc users ---
p("=== xrefs to debug strings ===")
for s in idautils.Strings():
    t=str(s)
    if "Tick" in t or "Concat" in t:
        for x in idautils.XrefsTo(s.ea):
            f=ida_funcs.get_func(x.frm)
            p("  '%s' referenced at 0x%08X in %s" % (t, x.frm, ida_funcs.get_func_name(f.start_ea) if f else "?"))
p("")

TARGETS = [0x704, 0xD7C, 0x59B8, 0x3D38]
for t in TARGETS:
    p("=== sub_%X ===" % t)
    try: p(str(ida_hexrays.decompile(t)))
    except Exception as e: p("  failed: %s" % e)
    p("")

open(OUT,"w",encoding="utf-8",errors="replace").write("\n".join(L))
idc.qexit(0)
