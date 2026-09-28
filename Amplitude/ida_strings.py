# Session 22: headless string search. Reads regexes from ida_strings.txt (one per line), writes
# every matching string with the functions that reference it to ida_strings_out.txt.
# Run via ida_strings.sh (a fresh copy of the validated database, like ida_query.sh).
import re
import idautils
import idc
import ida_funcs
import ida_auto

ida_auto.auto_wait()
base = "G:/Coding/PS2Recomp/Amplitude/"
patterns = [re.compile(l.strip()) for l in open(base + "ida_strings.txt", encoding="utf-8") if l.strip()]
out = open(base + "ida_strings_out.txt", "w", encoding="utf-8")
for s in idautils.Strings():
    text = str(s)
    if not any(p.search(text) for p in patterns):
        continue
    users = []
    for x in idautils.XrefsTo(s.ea):
        f = ida_funcs.get_func(x.frm)
        users.append("sub_%X" % f.start_ea if f else "%X" % x.frm)
    out.write("%08X  %-60r  <- %s\n" % (s.ea, text[:60], ", ".join(sorted(set(users))) or "-"))
out.close()
idc.qexit(0)
