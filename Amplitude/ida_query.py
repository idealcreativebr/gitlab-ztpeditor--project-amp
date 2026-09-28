# Reusable headless query: reads addresses from ida_query.txt (one per line, optional "disasm" or
# "refs-only" suffix) and writes decompilation + references to ida_query_out.txt.
import idaapi, idautils, idc, ida_funcs, ida_hexrays, ida_segment
idaapi.auto_wait()
ida_hexrays.init_hexrays_plugin()
BASE = r"G:\Coding\PS2Recomp\Amplitude"
R = []
def p(s=""): R.append(str(s))
def fn(ea):
    f = ida_funcs.get_func(ea)
    return ("%s@0x%X" % (ida_funcs.get_func_name(f.start_ea), f.start_ea)) if f else "none"
for raw in open(BASE + r"\ida_query.txt").read().splitlines():
    parts = raw.split()
    if not parts or parts[0].startswith("#"):
        continue
    ea = int(parts[0], 16)
    mode = parts[1] if len(parts) > 1 else "decomp"
    f = ida_funcs.get_func(ea)
    seg = ida_segment.getseg(ea)
    p("################ 0x%X  (%s, segment %s)" % (ea, fn(ea), ida_segment.get_segm_name(seg) if seg else "?"))
    target = f.start_ea if f else ea
    p("references to 0x%X:" % target)
    for x in idautils.XrefsTo(target, 0):
        s = ida_segment.getseg(x.frm)
        p("  0x%X  %s  [%s]" % (x.frm, fn(x.frm) if ida_funcs.get_func(x.frm) else "(data)", ida_segment.get_segm_name(s) if s else "?"))
    if mode == "refs-only":
        continue
    if mode == "disasm" or not f:
        lo = f.start_ea if f else ea - 0x20
        hi = f.end_ea if f else ea + 0x40
        for h in idautils.Heads(lo, hi):
            p("  0x%08X  %s" % (h, idc.generate_disasm_line(h, 0)))
    else:
        try:
            p(str(ida_hexrays.decompile(f.start_ea)))
        except Exception as e:
            p("decompile failed: %s" % e)
open(BASE + r"\ida_query_out.txt", "w", encoding="utf-8", errors="replace").write("\n".join(R))
idc.qexit(0)
