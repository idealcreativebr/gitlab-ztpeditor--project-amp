# Exports a PS2Recomp function map (+ jump tables) from IDA.
# Drop-in replacement for ps2xRecomp/tools/ghidra/ExportPS2Functions.java.
import idaapi, idautils, idc, ida_funcs, ida_name, ida_segment, ida_bytes, ida_nalt, ida_xref
import os

idaapi.auto_wait()
OUTDIR = r"G:\Coding\PS2Recomp\Amplitude"
CSV = os.path.join(OUTDIR, "amp_ida.csv")
JT  = os.path.join(OUTDIR, "amp_jumptables.toml")
LOG = os.path.join(OUTDIR, "ida_export.log")
log = []

def is_exec(ea):
    s = ida_segment.getseg(ea)
    return s is not None and (s.perm & ida_segment.SEGPERM_EXEC) != 0

def seg_end(ea):
    s = ida_segment.getseg(ea)
    return s.end_ea if s else ea + 4

# ---------- 1. real functions ----------
funcs = []          # (start, end_exclusive, name)
starts = set()
for f in idautils.Functions():
    fn = ida_funcs.get_func(f)
    if fn is None or not is_exec(f):
        continue
    nm = ida_funcs.get_func_name(f) or ("sub_%08X" % f)
    funcs.append((f, fn.end_ea, nm.replace(",", "_")))
    starts.add(f)
funcs.sort()
log.append("functions: %d" % len(funcs))

# ---------- 2. synthetic entries: code labels something calls/jumps to ----------
CALLJUMP = {ida_xref.fl_CN, ida_xref.fl_CF, ida_xref.fl_JN, ida_xref.fl_JF}
synth = []
for ea, nm in idautils.Names():
    if ea in starts or not is_exec(ea):
        continue
    if not ida_bytes.is_code(ida_bytes.get_flags(ea)):
        continue
    if not any(x.type in CALLJUMP for x in idautils.XrefsTo(ea)):
        continue
    synth.append((ea, nm.replace(",", "_")))
synth.sort()
log.append("synthetic entries: %d" % len(synth))

# ---------- 3. ends for synthetic entries (mirrors the Ghidra script) ----------
synth_starts = sorted(e for e, _ in synth)
boundaries = sorted(starts | set(synth_starts))
import bisect
rows = []
for ea, nm in synth:
    end = 0
    for fs, fe, _ in funcs:                 # inside an existing function?
        if fs < ea < fe:
            end = fe
            break
    if end == 0:
        end = seg_end(ea)
    i = bisect.bisect_right(boundaries, ea)  # clamp to next boundary
    if i < len(boundaries) and boundaries[i] < end:
        end = boundaries[i]
    if end <= ea:
        end = ea + 4
    rows.append((ea, end, nm))

allrows = [(s, e, n) for s, e, n in funcs] + rows
allrows.sort()
with open(CSV, "w") as f:
    f.write("Name,Start,End,Size\n")
    for s, e, n in allrows:
        f.write("%s,0x%08X,0x%08X,%d\n" % (n, s, e, e - s))
log.append("csv rows: %d -> %s" % (len(allrows), CSV))

# ---------- 4. jump tables from IDA's switch analysis ----------
tables = 0
targets = 0
with open(JT, "w") as f:
    for fstart, fend, _ in funcs:
        for ea in idautils.Heads(fstart, fend):
            si = ida_nalt.get_switch_info(ea)
            if not si:
                continue
            try:
                cases = idaapi.calc_switch_cases(ea, si)
            except Exception:
                continue
            if not cases:
                continue
            seen = []
            try:
                pairs = list(zip(cases.cases, cases.targets))
            except Exception:
                pairs = []
            for cvs, tgt in pairs:
                try:
                    for cv in cvs:
                        seen.append((cv, tgt))
                except TypeError:
                    seen.append((cvs, tgt))
            if not seen:
                continue
            tables += 1
            targets += len(seen)
            f.write("[[jump_tables.table]]\n")
            f.write('address = "0x%08X"\n' % ea)
            f.write("entries = [\n")
            for cv, tgt in seen:
                f.write('  { index = %d, target = "0x%08X" },\n' % (cv & 0xFFFFFFFF, tgt))
            f.write("]\n\n")
log.append("jump tables: %d  targets: %d -> %s" % (tables, targets, JT))

open(LOG, "w").write("\n".join(log))
idc.qexit(0)
