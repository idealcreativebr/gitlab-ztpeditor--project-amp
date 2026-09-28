# Headless: decompile every function of the loaded database into <db>.all.txt (session 19, USBKB).
# Usage: idat -A -S"dump_all.py" <module copy>
import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_nalt, ida_segment

idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
out = []
out.append("# imports")
for i in range(ida_nalt.get_import_module_qty()):
    mod = ida_nalt.get_import_module_name(i)
    def cb(ea, name, ordinal, mod=mod):
        out.append("  %s  0x%X  %s  ord=%s" % (mod, ea, name, ordinal))
        return True
    ida_nalt.enum_import_names(i, cb)
out.append("# segments")
for s in idautils.Segments():
    seg = ida_segment.getseg(s)
    out.append("  %s 0x%X-0x%X" % (ida_segment.get_segm_name(seg), seg.start_ea, seg.end_ea))
out.append("# strings")
for st in idautils.Strings():
    out.append("  0x%X %r" % (st.ea, str(st)))
for f in idautils.Functions():
    name = ida_funcs.get_func_name(f)
    out.append("")
    out.append("################ %s @ 0x%X" % (name, f))
    refs = ["0x%X" % x.frm for x in idautils.XrefsTo(f, 0)]
    out.append("refs: " + " ".join(refs[:20]))
    try:
        c = ida_hexrays.decompile(f)
        out.append(str(c))
    except Exception as e:
        out.append("(decompile failed: %s)" % e)
        fn = ida_funcs.get_func(f)
        for h in idautils.Heads(fn.start_ea, fn.end_ea):
            out.append("  0x%08X  %s" % (h, idc.generate_disasm_line(h, 0)))
open(idc.get_input_file_path() + ".all.txt", "w", encoding="utf-8").write("\n".join(out))
idc.qexit(0)
