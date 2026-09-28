import idaapi, idautils, idc, ida_funcs, ida_segment, ida_bytes, ida_ua
idaapi.auto_wait()
L=[]
def p(s=""): L.append(str(s))
text=ida_segment.get_segm_by_name(".text")
TS,TE=text.start_ea,text.end_ea
starts=set(idautils.Functions(TS,TE))
# (a) pointers stored in non-code segments that point into .text
ptr_targets={}
for seg_ea in idautils.Segments():
    s=ida_segment.getseg(seg_ea)
    if s.type==ida_segment.SEG_CODE or ida_segment.get_segm_name(s) in (".vutext",): continue
    name=ida_segment.get_segm_name(s)
    ea=s.start_ea
    while ea+4<=s.end_ea:
        v=idc.get_wide_dword(ea)
        if TS<=v<TE and (v&3)==0:
            ptr_targets.setdefault(v,[]).append((name,ea))
        ea+=4
in_gap=[t for t in ptr_targets if t not in starts and ida_funcs.get_func(t) is None]
mid_func=[t for t in ptr_targets if t not in starts and ida_funcs.get_func(t) is not None]
p("data pointers into .text: %d distinct targets" % len(ptr_targets))
p("  at known function starts: %d" % sum(1 for t in ptr_targets if t in starts))
p("  inside an existing function (labels/jump tables, likely fine): %d" % len(mid_func))
p("  in gaps outside any function (CANDIDATE missing functions): %d" % len(in_gap))
# (b) gaps in .text between functions containing non-zero words
gaps=[]
prev_end=TS
for f in sorted(starts):
    fobj=ida_funcs.get_func(f)
    if f>prev_end:
        nz=sum(1 for a in range(prev_end,f,4) if idc.get_wide_dword(a)!=0)
        if nz>0: gaps.append((prev_end,f,nz))
    prev_end=max(prev_end,fobj.end_ea)
p("code gaps between functions with non-zero bytes: %d (total %d words)" % (len(gaps), sum(g[2] for g in gaps)))
# how many candidate gap targets decode as plausible code (first insn valid, not nop-only)
def plausible(ea):
    insn=ida_ua.insn_t()
    return ida_ua.decode_insn(insn, ea)>0 and idc.get_wide_dword(ea)!=0
cand=sorted(t for t in in_gap if plausible(t))
p("  candidates that decode as instructions: %d" % len(cand))
p("sample candidates (target: first pointer location):")
for t in cand[:25]:
    p("  0x%08X  <- %s 0x%X   %s" % (t, ptr_targets[t][0][0], ptr_targets[t][0][1], idc.generate_disasm_line(t,0)))
p("is 0x37C858 among them: %s" % (0x37C858 in cand))
open(r"G:\Coding\PS2Recomp\Amplitude\vtscan.txt","w",encoding="utf-8",errors="replace").write("\n".join(L))
open(r"G:\Coding\PS2Recomp\Amplitude\vtscan_candidates.txt","w").write("\n".join("0x%08X" % t for t in cand))
idc.qexit(0)
