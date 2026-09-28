# Adds functions IDA missed because nothing calls them directly: targets of code pointers
# stored in data (vtables, callback tables) or loaded by code (lui/addiu), that land in gaps
# outside every known function. Then re-exports the PS2Recomp function map to *2 files.
import idaapi, idautils, idc, ida_funcs, ida_segment, ida_bytes, ida_ua, ida_auto
idaapi.auto_wait()
R = []
def p(s=""): R.append(str(s))

text = ida_segment.get_segm_by_name(".text")
TS, TE = text.start_ea, text.end_ea
SKIP_SOURCES = {".gcc_except_table", ".vutext"}

def in_gap(ea):
    return TS <= ea < TE and (ea & 3) == 0 and ida_funcs.get_func(ea) is None

def decodes(ea):
    insn = ida_ua.insn_t()
    return idc.get_wide_dword(ea) != 0 and ida_ua.decode_insn(insn, ea) > 0

before = sum(1 for _ in idautils.Functions(TS, TE))
cands = {}   # target -> first source description
src_counts = {}
for seg_ea in idautils.Segments():
    s = ida_segment.getseg(seg_ea)
    name = ida_segment.get_segm_name(s)
    if name in SKIP_SOURCES:
        continue
    if s.type == ida_segment.SEG_CODE:
        for h in idautils.Heads(s.start_ea, s.end_ea):
            if not ida_bytes.is_code(ida_bytes.get_flags(h)):
                continue
            for t in idautils.DataRefsFrom(h):
                if in_gap(t) and decodes(t) and t not in cands:
                    cands[t] = "code 0x%X" % h
                    src_counts["code-dref"] = src_counts.get("code-dref", 0) + 1
    else:
        ea = s.start_ea
        while ea + 4 <= s.end_ea:
            t = idc.get_wide_dword(ea)
            if in_gap(t) and decodes(t) and t not in cands:
                cands[t] = "%s 0x%X" % (name, ea)
                src_counts[name] = src_counts.get(name, 0) + 1
            ea += 4

p("text functions before: %d" % before)
p("candidate targets: %d  by source: %s" % (len(cands), src_counts))

added, failed = [], []
for t in sorted(cands):
    if ida_funcs.get_func(t) is not None:      # swallowed by a function added earlier in this loop
        continue
    if not ida_bytes.is_code(ida_bytes.get_flags(t)):
        ida_bytes.del_items(t, ida_bytes.DELIT_SIMPLE, 4)
        idc.create_insn(t)
    if ida_funcs.add_func(t):
        added.append(t)
    else:
        failed.append(t)
ida_auto.auto_wait()

after = sum(1 for _ in idautils.Functions(TS, TE))
p("add_func succeeded: %d  failed: %d" % (len(added), len(failed)))
p("text functions after auto-analysis: %d (+%d, includes callees IDA discovered)" % (after, after - before))

sizes = []
for t in added:
    f = ida_funcs.get_func(t)
    if f and f.start_ea == t:
        sizes.append((f.end_ea - f.start_ea, t))
sizes.sort()
if sizes:
    p("added function sizes: min %d, median %d, max %d bytes" % (sizes[0][0], sizes[len(sizes)//2][0], sizes[-1][0]))
    p("largest added: " + ", ".join("0x%X(%d)" % (t, n) for n, t in sizes[-8:]))
p("0x37C858 is now a function start: %s" % (ida_funcs.get_func(0x37C858) is not None and ida_funcs.get_func(0x37C858).start_ea == 0x37C858))
for t in failed[:30]:
    p("  FAILED 0x%08X <- %s : %s" % (t, cands[t], idc.generate_disasm_line(t, 0)))

open(r"G:\Coding\PS2Recomp\Amplitude\add_missing_funcs.txt", "w", encoding="utf-8").write("\n".join(R))
open(r"G:\Coding\PS2Recomp\Amplitude\added_functions.txt", "w").write("\n".join("0x%08X" % t for t in added))

src = open(r"G:\Coding\PS2Recomp\Amplitude\ida_export.py", encoding="utf-8").read()
src = src.replace('"amp_ida.csv"', '"amp_ida2.csv"').replace('"amp_jumptables.toml"', '"amp_jumptables2.toml"').replace('"ida_export.log"', '"ida_export2.log"')
exec(compile(src, "ida_export2", "exec"))
