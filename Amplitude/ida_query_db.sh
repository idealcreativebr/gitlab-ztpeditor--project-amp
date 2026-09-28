#!/bin/sh
# Usage: ./ida_query_db.sh <database-or-binary> 0xADDR[:disasm|:refs-only] ...
# Same output as ida_query.sh (ida_query_out.txt) but against any IDA database, e.g. an IOP module copy.
cd "G:/Coding/PS2Recomp/Amplitude" || exit 1
db="$1"; shift
: > ida_query.txt
for a in "$@"; do echo "$a" | tr ':' ' ' >> ida_query.txt; done
dbw=$(cygpath -w "$db" 2>/dev/null || echo "$db")
powershell.exe -NoProfile -Command "& 'C:\Program Files\IDA Professional 9.4\idat.exe' -A -L'$dbw.query.log' -S'G:\Coding\PS2Recomp\Amplitude\ida_query.py' '$dbw'" > /dev/null
cat ida_query_out.txt
