#!/bin/sh
# Usage: ida_vtab.sh "find 0x3A1378 16" "dec 0x39A5B0" ...
SP="G:/Coding/PS2Recomp/Amplitude"
AMP="G:/Coding/PS2Recomp/Amplitude"
: > "$SP/vtab_in.txt"
: > "$SP/vtab_out.txt"
for a in "$@"; do echo "$a" >> "$SP/vtab_in.txt"; done
cp "$AMP/ida_scratch/amp_ee.elf.validated.i64.bak" "$AMP/ida_scratch/vtab.i64" || exit 1
powershell.exe -NoProfile -Command '& "C:\Program Files\IDA Professional 9.4\idat.exe" -A -L"G:\Coding\PS2Recomp\Amplitude\ida_scratch\vtab.log" -S"G:\Coding\PS2Recomp\Amplitude\ida_vtab.py" "G:\Coding\PS2Recomp\Amplitude\ida_scratch\vtab.i64"' > /dev/null
rm -f "$AMP"/ida_scratch/vtab.i64 "$AMP"/ida_scratch/vtab.id0 "$AMP"/ida_scratch/vtab.id1 "$AMP"/ida_scratch/vtab.id2 "$AMP"/ida_scratch/vtab.nam "$AMP"/ida_scratch/vtab.til
cat "$SP/vtab_out.txt"
