#!/bin/sh
# Usage: ./iop_query.sh 0xADDR[:disasm|:refs-only|:data:N] ...
cd "G:/Coding/PS2Recomp/Amplitude/iop" || exit 1
: > iop_query.txt
: > iop_query_out.txt
for a in "$@"; do echo "$a" | tr ':' ' ' >> iop_query.txt; done
cp synth_test.irx.i64 scratch/query.i64 || exit 1
powershell.exe -NoProfile -Command '$sp="G:\Coding\PS2Recomp\Amplitude\iop\scratch"; & "C:\Program Files\IDA Professional 9.4\idat.exe" -A -L"$sp\ida_query.log" -S"G:\Coding\PS2Recomp\Amplitude\iop\iop_query.py" "$sp\query.i64"' > /dev/null
rm -f scratch/query.i64 scratch/query.id0 scratch/query.id1 scratch/query.id2 scratch/query.nam scratch/query.til
cat iop_query_out.txt
