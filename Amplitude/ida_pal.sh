#!/bin/sh
# Like ida_vtab.sh, on the retail PAL executable (SCES_517.06, session 23): ida_pal.sh "refs 0x4B5B20" "dec 0x..."
SP="G:/Coding/PS2Recomp/Amplitude"
AMP="G:/Coding/PS2Recomp/Amplitude"
: > "$SP/vtab_in.txt"
: > "$SP/vtab_out.txt"
for a in "$@"; do echo "$a" >> "$SP/vtab_in.txt"; done
cp "$AMP/ida_scratch/pal_ee.i64.bak" "$AMP/ida_scratch/palq.i64" || exit 1
powershell.exe -NoProfile -Command '& "C:\Program Files\IDA Professional 9.4\idat.exe" -A -L"G:\Coding\PS2Recomp\Amplitude\ida_scratch\palq.log" -S"G:\Coding\PS2Recomp\Amplitude\ida_vtab.py" "G:\Coding\PS2Recomp\Amplitude\ida_scratch\palq.i64"' > /dev/null
rm -f "$AMP"/ida_scratch/palq.i64 "$AMP"/ida_scratch/palq.id0 "$AMP"/ida_scratch/palq.id1 "$AMP"/ida_scratch/palq.id2 "$AMP"/ida_scratch/palq.nam "$AMP"/ida_scratch/palq.til
cat "$SP/vtab_out.txt"
