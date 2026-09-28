# Second pass over add_missing_funcs.py: drops added "functions" that are really labels inside
# another function, recovers the true start instead, then re-exports the function map.
import idaapi, idautils, idc, ida_funcs, ida_segment, ida_bytes, ida_auto
idaapi.auto_wait()
R = []
def p(s=""): R.append(str(s))

JR_RA = 0x03E00008
text = ida_segment.get_segm_by_name(".text")
TS, TE = text.start_ea, text.end_ea

def w(ea): return idc.get_wide_dword(ea) & 0xFFFFFFFF
def is_frame_setup(ea): return (w(ea) & 0xFFFF8000) == 0x27BD8000          # addiu $sp,$sp,-N
def ends_before(ea):
    # Functions are 8-byte aligned, so a return + delay slot may be followed by one nop of padding.
    for back in (8, 12):
        if back == 12 and w(ea - 4) != 0:
            continue
        prev = w(ea - back)
        if prev == JR_RA or (prev >> 26) == 0x02:                             # jr $ra / j (tail jump)
            return True
    if w(ea - 4) == 0 and w(ea - 8) == 0:                                     # padding run
        return True
    if ea % 8 == 0 and w(ea - 4) == 0 and "jumptable" not in idc.generate_disasm_line(ea, 0):
        return True                                                           # aligned start after a padding nop
    for back in (4, 8):
        f = ida_funcs.get_func(ea - back)
        if f is not None and f.start_ea != ea and (f.end_ea == ea or (f.end_ea == ea - 4 and w(ea - 4) == 0)):
            return True
    return False

def looks_like_entry(ea): return is_frame_setup(ea) or ends_before(ea)

def find_real_start(ea, limit=0x4000):
    a = ea - 4
    while a >= TS and ea - a <= limit:
        if ends_before(a):
            return a if (is_frame_setup(a) or a == ea) else None
        a -= 4
    return None

added = [int(x, 16) for x in open(r"G:\Coding\PS2Recomp\Amplitude\added_functions.txt").read().split()]
failed = [0x111C90, 0x124D40, 0x13A958, 0x2BB0D0]

bad = [t for t in added if not looks_like_entry(t)]
p("added: %d  entry-shaped: %d  suspicious (deleted): %d" % (len(added), len(added) - len(bad), len(bad)))
for t in bad:
    ida_funcs.del_func(t)

recovered, unrecovered = [], []
for t in bad:
    real = find_real_start(t)
    if real is None:
        unrecovered.append(t); continue
    f = ida_funcs.get_func(real)
    if f is not None and f.start_ea == real:
        recovered.append((t, real, "exists")); continue
    if ida_funcs.add_func(real):
        recovered.append((t, real, "added"))
    else:
        unrecovered.append(t)

fixed_failed = []
for t in failed:
    f = ida_funcs.get_func(t)
    if f is not None and f.start_ea == t:
        fixed_failed.append((t, "exists")); continue
    if ida_funcs.add_func(t):
        fixed_failed.append((t, "added")); continue
    nxt = ida_funcs.get_next_func(t)
    limit = nxt.start_ea if nxt else TE
    end = None
    a = t
    while a < limit:
        if w(a) == JR_RA:
            end = a + 8; break
        a += 4
    if end is not None and ida_funcs.add_func(t, end):
        fixed_failed.append((t, "added with explicit end 0x%X" % end))
    else:
        fixed_failed.append((t, "STILL FAILED"))
ida_auto.auto_wait()

p("suspicious recovered to a real start: %d" % len(recovered))
for t, real, how in recovered[:40]:
    p("  label 0x%08X -> function 0x%08X (%s)" % (t, real, how))
p("suspicious left without a function (kept as labels only): %d  %s" % (len(unrecovered), ", ".join("0x%X" % t for t in unrecovered[:20])))
p("previously failed:")
for t, how in fixed_failed:
    f = ida_funcs.get_func(t)
    p("  0x%08X %s  -> %s" % (t, how, ("[0x%X-0x%X]" % (f.start_ea, f.end_ea)) if f else "none"))
for probe in (0x37C858, 0x13A958, 0x2BB0D0):
    f = ida_funcs.get_func(probe)
    p("check 0x%X: function %s" % (probe, ("[0x%X-0x%X]" % (f.start_ea, f.end_ea)) if f else "NONE"))
p("text functions now: %d" % sum(1 for _ in idautils.Functions(TS, TE)))
open(r"G:\Coding\PS2Recomp\Amplitude\validate_added_funcs.txt", "w", encoding="utf-8").write("\n".join(R))

src = open(r"G:\Coding\PS2Recomp\Amplitude\ida_export.py", encoding="utf-8").read()
src = src.replace('"amp_ida.csv"', '"amp_ida2.csv"').replace('"amp_jumptables.toml"', '"amp_jumptables2.toml"').replace('"ida_export.log"', '"ida_export2.log"')
exec(compile(src, "ida_export2", "exec"))
