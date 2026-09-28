#!/bin/sh
# Usage: ./ida_query.sh 0xADDR [0xADDR ...]   (append ":disasm" or ":refs-only" to an address)
# Each run queries a fresh copy of ida_scratch/amp_ee.elf.validated.i64.bak (IDA map + vtable-only
# functions, validated). Reusing one working copy failed: after a headless run, the next open
# reported "Database is empty". Never runs on the GUI database Amplitude/amp_ee.elf.i64.
cd "G:/Coding/PS2Recomp/Amplitude" || exit 1
: > ida_query.txt
: > ida_query_out.txt
for a in "$@"; do echo "$a" | tr ':' ' ' >> ida_query.txt; done
cp ida_scratch/amp_ee.elf.validated.i64.bak ida_scratch/query.i64 || exit 1
powershell.exe -NoProfile -Command '$sp="G:\Coding\PS2Recomp\Amplitude\ida_scratch"; & "C:\Program Files\IDA Professional 9.4\idat.exe" -A -L"$sp\ida_query.log" -S"G:\Coding\PS2Recomp\Amplitude\ida_query.py" "$sp\query.i64"' > /dev/null
rm -f ida_scratch/query.i64 ida_scratch/query.id0 ida_scratch/query.id1 ida_scratch/query.id2 ida_scratch/query.nam ida_scratch/query.til
cat ida_query_out.txt
