import idaapi, idautils, idc, ida_funcs, ida_bytes
idaapi.auto_wait()
R=[]
def p(s=""): R.append(str(s))
def fn(ea):
    f=ida_funcs.get_func(ea); return ("%s[0x%X-0x%X]" % (ida_funcs.get_func_name(f.start_ea), f.start_ea, f.end_ea)) if f else "-"
for t in (0x111C90, 0x124D40, 0x13A958, 0x2BB0D0):
    nxt = ida_funcs.get_next_func(t)
    prv = ida_funcs.get_prev_func(t)
    p("=== 0x%X  prev=%s next=%s ===" % (t, fn(prv.start_ea) if prv else "-", fn(nxt.start_ea) if nxt else "-"))
    ea=t; n=0
    while n < 400:
        flags=ida_bytes.get_flags(ea)
        owner=ida_funcs.get_func(ea)
        line=idc.generate_disasm_line(ea,0) if ida_bytes.is_code(flags) else "data 0x%08X" % idc.get_wide_dword(ea)
        mark = "" if owner is None else "   [in %s]" % fn(ea)
        if n < 6 or "jr      $ra" in line or owner is not None:
            p("  0x%08X  %s%s" % (ea, line, mark))
        if owner is not None or "jr      $ra" in line:
            if "jr      $ra" in line:
                p("  0x%08X  %s (delay slot)" % (ea+4, idc.generate_disasm_line(ea+4,0)))
            break
        ea+=4; n+=1
open(r"G:\Coding\PS2Recomp\Amplitude\failed4.txt","w",encoding="utf-8").write("\n".join(R))
idc.qexit(0)
