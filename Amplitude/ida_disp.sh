#!/bin/sh
# Usage: ida_disp.sh "lo hi" "pattern" ["pattern" ...]
SP="G:/Coding/PS2Recomp/Amplitude"
AMP="G:/Coding/PS2Recomp/Amplitude"
: > "$SP/disp_in.txt"
: > "$SP/disp_out.txt"
for a in "$@"; do echo "$a" >> "$SP/disp_in.txt"; done
cp "$AMP/ida_scratch/amp_ee.elf.validated.i64.bak" "$AMP/ida_scratch/disp.i64" || exit 1
powershell.exe -NoProfile -Command '& "C:\Program Files\IDA Professional 9.4\idat.exe" -A -L"G:\Coding\PS2Recomp\Amplitude\ida_scratch\disp.log" -S"G:\Coding\PS2Recomp\Amplitude\ida_disp.py" "G:\Coding\PS2Recomp\Amplitude\ida_scratch\disp.i64"' > /dev/null
rm -f "$AMP"/ida_scratch/disp.i64 "$AMP"/ida_scratch/disp.id0 "$AMP"/ida_scratch/disp.id1 "$AMP"/ida_scratch/disp.id2 "$AMP"/ida_scratch/disp.nam "$AMP"/ida_scratch/disp.til
cat "$SP/disp_out.txt"
