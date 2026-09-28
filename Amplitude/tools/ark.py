#!/usr/bin/env python3
"""Read Amplitude's MAIN.ARK (Harmonix ark, version 2).

Format, from the GameArchives reference implementation in
G:\\Coding\\PS2Recomp\\ARK_FORMAT\\GameArchives-master\\Library\\Ark\\ArkPackage.cs:

    u32 version (2)
    u32 numRecords
    numRecords * 20 bytes of file records   <- at offset 8
    u32 fileNameTableSize                   <- at 8 + numRecords*20
    fileNameTableSize bytes of NUL-terminated names
    u32 numFileNames
    numFileNames * i32 offsets into the name blob

and each 20-byte record is

    u32 offset, i32 nameId, i32 dirId, u32 size, u32 zero   (zero != 0 means "skip")

Data lives in the same file, at `offset`.

Usage:
    python ark.py list [substring]        - list entries (optionally filtered)
    python ark.py extract <path> [out]    - write one entry out
    python ark.py cat <path>              - print one entry as text
"""
import io
import os
import struct
import sys

DEFAULT_ARK = r"G:\Coding\PS2Recomp\Amplitude\disc\GEN\MAIN.ARK"


def _cstr(blob, off):
    end = blob.find(b"\0", off)
    return blob[off:end if end >= 0 else len(blob)].decode("latin1")


def read_index(path=DEFAULT_ARK):
    f = io.open(path, "rb")
    version, num_records = struct.unpack("<II", f.read(8))
    if version != 2:
        raise NotImplementedError("only ark version 2 is implemented (got %d)" % version)

    records_at = 8
    f.seek(records_at + num_records * 20)
    name_table_size, = struct.unpack("<I", f.read(4))
    name_table_at = f.tell()
    names_blob = f.read(name_table_size)
    num_names, = struct.unpack("<I", f.read(4))
    offsets = struct.unpack("<%di" % num_names, f.read(4 * num_names))
    names = [(_cstr(names_blob, o) if o else None) for o in offsets]

    f.seek(records_at)
    raw = f.read(num_records * 20)
    entries = []
    for i in range(num_records):
        offset, name_id, dir_id, size, zero = struct.unpack_from("<IiiII", raw, i * 20)
        if zero != 0:
            continue
        name = names[name_id] if 0 <= name_id < len(names) else None
        folder = names[dir_id] if 0 < dir_id < len(names) else ""
        if not name:
            continue
        full = (folder + "/" + name) if folder else name
        entries.append({"path": full, "offset": offset, "size": size})
    return f, entries


def main():
    args = sys.argv[1:]
    cmd = args[0] if args else "list"
    f, entries = read_index()

    if cmd == "list":
        needle = args[1].lower() if len(args) > 1 else None
        shown = 0
        for e in entries:
            if needle and needle not in e["path"].lower():
                continue
            print("%10d  %s" % (e["size"], e["path"]))
            shown += 1
        print("\n%d of %d entries" % (shown, len(entries)))
    elif cmd in ("extract", "cat"):
        if len(args) < 2:
            print("need a path"); return
        target = args[1].lower()
        hit = next((e for e in entries if e["path"].lower() == target), None)
        if hit is None:
            hit = next((e for e in entries if target in e["path"].lower()), None)
        if hit is None:
            print("not found:", args[1]); return
        f.seek(hit["offset"])
        data = f.read(hit["size"])
        if cmd == "cat":
            sys.stdout.write(data.decode("latin1", "replace"))
        else:
            out = args[2] if len(args) > 2 else os.path.basename(hit["path"])
            io.open(out, "wb").write(data)
            print("wrote %s (%d bytes) from %s" % (out, len(data), hit["path"]))
    else:
        print(__doc__)


if __name__ == "__main__":
    main()
