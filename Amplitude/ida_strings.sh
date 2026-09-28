#!/bin/sh
# Usage: ./ida_strings.sh 'regex' ['regex' ...]  - strings in the ELF matching any regex, with the
# functions that use them (session 22). A fresh copy of the validated database, like ida_query.sh.
cd "G:/Coding/PS2Recomp/Amplitude" || exit 1
: > ida_strings.txt
: > ida_strings_out.txt
for r in "$@"; do echo "$r" >> ida_strings.txt; done
cp ida_scratch/amp_ee.elf.validated.i64.bak ida_scratch/strq.i64 || exit 1
powershell.exe -NoProfile -Command '$sp="G:\Coding\PS2Recomp\Amplitude\ida_scratch"; & "C:\Program Files\IDA Professional 9.4\idat.exe" -A -L"$sp\ida_strings.log" -S"G:\Coding\PS2Recomp\Amplitude\ida_strings.py" "$sp\strq.i64"' > /dev/null
rm -f ida_scratch/strq.i64 ida_scratch/strq.id0 ida_scratch/strq.id1 ida_scratch/strq.id2 ida_scratch/strq.nam ida_scratch/strq.til
cat ida_strings_out.txt
