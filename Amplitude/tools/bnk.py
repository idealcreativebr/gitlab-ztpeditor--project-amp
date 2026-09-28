#!/usr/bin/env python3
r"""Read Amplitude's Harmonix sample banks (.bnk) and their ADPCM blobs (.nse).

The layout was recovered from SYNTH_S.IRX, not guessed: the EE reads a .bnk and forwards
each chunk body verbatim to the IOP synth RPC (sid 0x75433178) as one command letter, so the
on-disk chunk *is* the wire format.

    chunk            command  IRX parser              meaning
    BANK  13 bytes   'j'      sub_48F8 / sub_3C       bank id, master volume, instrument count
    INST  n*16       'k'      sub_4954 / sub_8CC      instruments (MIDI programs)
    SDES  n*33       'l'      sub_4A18 / sub_1844     sound descriptions = keymap zones
    SAMP  n*22       'm'      sub_4ADC / sub_152C     samples: rate + offset into the .nse
    SANM/INNM/SDNM/BKNM/SAFN  (names, EE side only - never sent to the IOP)

Every chunk is `char tag[4]; u32 sizeBytes;` followed by records of
`u32 recordBytes; u32 version; u8 body[]`, all little endian. `recordBytes` counts the version
word and the body but not itself, so it is also the stride minus four - which is what makes the
records self-describing across versions (SDES v2 records are 0x1C, v3 records 0x1D).

The SDES field names are the module's own - it printf()s them in sub_1CD4 as
`iSd->mLowKeymap`, `iSd->mBaseKey`, `iSd->mAttackRate` and so on.

A sample's `offset` is a byte offset into the matching .nse file, which is a raw SPU2 ADPCM
blob of 16-byte blocks (no VAG header). Each sample begins with an all-zero block and ends at
the block whose flag byte has bit 0 set.

Usage:
    python bnk.py dump <file.bnk>            - chunks, instruments, zones, samples
    python bnk.py zones <file.bnk>           - one line per zone, with its sample
    python bnk.py samples <file.bnk> [.nse]  - sample table, with measured lengths
"""
import os
import struct
import sys

# --- record layouts -------------------------------------------------------------------------

# SDES version 1 and version 3 both write the same in-memory struct; they differ only in how
# many trailing fields the file carries. The order below is the order sub_1844 copies them in,
# which is NOT the struct order - the parser scatters the u16 fields to their aligned homes.
SDES_ORDER = [
    "lowKeymap", "highKeymap", "baseKey", "transpose", "fineTranspose",
    "attackMode_lo", "attackMode_hi", "susMode_lo", "susMode_hi",
    "releaseMode_lo", "releaseMode_hi",
    "attackRate", "decayRate", "susLevel", "susRate", "releaseRate",
    "volume", "pan",
    "sampleIndex_lo", "sampleIndex_hi",
    "bus_lo", "bus_hi", "busMode_lo", "busMode_hi", "surround",
]
# version 1 stops after sampleIndex, version 2 adds bus/busMode, version 3 adds surround.
SDES_FIELD_COUNT = {1: 20, 2: 24, 3: 25}


def _u16(lo, hi):
    return lo | (hi << 8)


def _s8(v):
    return v - 256 if v >= 128 else v


def parse_chunks(data):
    chunks = {}
    order = []
    off = 0
    while off + 8 <= len(data):
        tag = data[off:off + 4].decode("latin1")
        size = struct.unpack_from("<I", data, off + 4)[0]
        if off + 8 + size > len(data):
            raise ValueError("chunk %s at 0x%X overruns the file" % (tag, off))
        chunks[tag] = data[off + 8:off + 8 + size]
        order.append((tag, off, size))
        off += 8 + size
    return chunks, order


def parse_names(blob):
    """SANM/INNM/SDNM/BKNM/SAFN: u32 version, then length-prefixed strings."""
    if len(blob) < 4:
        return []
    names = []
    off = 4
    while off + 4 <= len(blob):
        length = struct.unpack_from("<I", blob, off)[0]
        off += 4
        if length > len(blob) - off:
            break
        names.append(blob[off:off + length].decode("latin1"))
        off += length
    return names


def _records(blob, what):
    """Walk `u32 recordBytes; u32 version; u8 body[]` records."""
    off = 0
    while off + 8 <= len(blob):
        length, version = struct.unpack_from("<II", blob, off)
        if length < 4 or off + 4 + length > len(blob):
            raise ValueError("%s record at 0x%X claims %d bytes" % (what, off, length))
        yield version, blob[off + 8:off + 4 + length]
        off += 4 + length


def parse_bank(blob):
    version, body = next(_records(blob, "BANK"))
    if version != 1:
        raise ValueError("BANK version %d" % version)
    return {
        "id": _u16(body[0], body[1]),
        "volume": body[2],
        "instrumentCount": _u16(body[3], body[4]),
    }


def parse_instruments(blob):
    out = []
    for version, b in _records(blob, "INST"):
        if version != 1:
            raise ValueError("INST version %d" % version)
        out.append({
            "program": _u16(b[0], b[1]),
            "pan": b[2],
            "volume": b[3],
            "field4": b[4],
            "field5": b[5],
            "zoneCount": _u16(b[6], b[7]),
        })
    return out


def parse_sdes(blob):
    out = []
    for version, b in _records(blob, "SDES"):
        count = SDES_FIELD_COUNT.get(version)
        if count is None:
            raise ValueError("SDES version %d" % version)
        if len(b) < count:
            raise ValueError("SDES v%d record holds %d of %d fields" % (version, len(b), count))
        f = dict(zip(SDES_ORDER, b))
        out.append({
            "version": version,
            "lowKeymap": f["lowKeymap"],
            "highKeymap": f["highKeymap"],
            "baseKey": f["baseKey"],
            "transpose": _s8(f["transpose"]),
            "fineTranspose": _s8(f["fineTranspose"]),
            "attackRate": f["attackRate"],
            "attackMode": _u16(f["attackMode_lo"], f["attackMode_hi"]),
            "decayRate": f["decayRate"],
            "susLevel": f["susLevel"],
            "susRate": f["susRate"],
            "susMode": _u16(f["susMode_lo"], f["susMode_hi"]),
            "releaseRate": f["releaseRate"],
            "releaseMode": _u16(f["releaseMode_lo"], f["releaseMode_hi"]),
            "volume": f["volume"],
            "pan": f["pan"],
            "sampleIndex": _u16(f["sampleIndex_lo"], f["sampleIndex_hi"]),
            "bus": _u16(f.get("bus_lo", 0), f.get("bus_hi", 0)),
            "busMode": _u16(f.get("busMode_lo", 0), f.get("busMode_hi", 0)),
            "surround": _s8(f.get("surround", 0)),
        })
    return out


def parse_samples(blob):
    out = []
    for version, b in _records(blob, "SAMP"):
        if version != 1:
            raise ValueError("SAMP version %d" % version)
        if len(b) < 14:
            raise ValueError("SAMP record holds %d of 14 bytes" % len(b))
        out.append({
            "sampleRate": _u16(b[0], b[1]),
            "word1": struct.unpack_from("<I", b, 2)[0],
            "word2": struct.unpack_from("<I", b, 6)[0],
            "offset": struct.unpack_from("<I", b, 10)[0],
        })
    return out


def load(path):
    chunks, order = parse_chunks(open(path, "rb").read())
    bank = {
        "order": order,
        "bank": parse_bank(chunks["BANK"]) if "BANK" in chunks else None,
        "instruments": parse_instruments(chunks.get("INST", b"")),
        "zones": parse_sdes(chunks.get("SDES", b"")),
        "samples": parse_samples(chunks.get("SAMP", b"")),
        "bankName": parse_names(chunks.get("BKNM", b"")),
        "instrumentNames": parse_names(chunks.get("INNM", b"")),
        "zoneNames": parse_names(chunks.get("SDNM", b"")),
        "sampleNames": parse_names(chunks.get("SANM", b"")),
        "sampleFiles": parse_names(chunks.get("SAFN", b"")),
    }
    # Zones are stored flat and handed out to instruments in order (IRX sub_1F94).
    start = 0
    for inst in bank["instruments"]:
        inst["firstZone"] = start
        start += inst["zoneCount"]
    bank["zonesUsed"] = start
    return bank


def adpcm_length(nse, offset):
    """Blocks from `offset` up to and including the one whose flag byte sets bit 0."""
    blocks = 0
    at = offset
    while at + 16 <= len(nse):
        blocks += 1
        if nse[at + 1] & 0x01:
            break
        at += 16
    return blocks


def cmd_dump(path):
    bank = load(path)
    print("== %s" % path)
    for tag, off, size in bank["order"]:
        print("  chunk 0x%06X %-4s %d bytes" % (off, tag, size))
    b = bank["bank"]
    name = bank["bankName"][0] if bank["bankName"] else ""
    print("  BANK id=%d volume=%d instruments=%d  %r" % (b["id"], b["volume"], b["instrumentCount"], name))
    if b["instrumentCount"] != len(bank["instruments"]):
        print("  !! BANK says %d instruments, INST holds %d" % (b["instrumentCount"], len(bank["instruments"])))
    if bank["zonesUsed"] != len(bank["zones"]):
        print("  !! instruments claim %d zones, SDES holds %d" % (bank["zonesUsed"], len(bank["zones"])))
    for i, inst in enumerate(bank["instruments"]):
        nm = bank["instrumentNames"][i] if i < len(bank["instrumentNames"]) else ""
        print("  inst[%d] program=%d vol=%d pan=%d zones=%d..%d  %r"
              % (i, inst["program"], inst["volume"], inst["pan"],
                 inst["firstZone"], inst["firstZone"] + inst["zoneCount"] - 1, nm))
    print("  %d zones, %d samples" % (len(bank["zones"]), len(bank["samples"])))


def cmd_zones(path):
    bank = load(path)
    for i, z in enumerate(bank["zones"]):
        nm = bank["zoneNames"][i] if i < len(bank["zoneNames"]) else ""
        s = bank["samples"][z["sampleIndex"]] if z["sampleIndex"] < len(bank["samples"]) else None
        print("zone[%3d] v%d key %3d-%3d base=%3d tr=%+d/%+d  adsr a=%d/%d d=%d sl=%d sr=%d/%d r=%d/%d"
              "  vol=%3d pan=%3d bus=%d/%d sur=%d  sample=%d%s  %r"
              % (i, z["version"], z["lowKeymap"], z["highKeymap"], z["baseKey"],
                 z["transpose"], z["fineTranspose"],
                 z["attackRate"], z["attackMode"], z["decayRate"], z["susLevel"],
                 z["susRate"], z["susMode"], z["releaseRate"], z["releaseMode"],
                 z["volume"], z["pan"], z["bus"], z["busMode"], z["surround"],
                 z["sampleIndex"],
                 (" @%d %dHz" % (s["offset"], s["sampleRate"])) if s else " (MISSING)",
                 nm))


def cmd_samples(path, nsePath=None):
    bank = load(path)
    if nsePath is None:
        guess = os.path.splitext(path)[0] + ".nse"
        nsePath = guess if os.path.exists(guess) else None
    nse = open(nsePath, "rb").read() if nsePath else None
    for i, s in enumerate(bank["samples"]):
        nm = bank["sampleNames"][i] if i < len(bank["sampleNames"]) else ""
        extra = ""
        if nse is not None:
            blocks = adpcm_length(nse, s["offset"])
            lead = "zerolead" if nse[s["offset"]:s["offset"] + 16] == b"\0" * 16 else "NO-ZERO-LEAD"
            extra = "  %d blocks = %d pcm frames (%s)" % (blocks, blocks * 28, lead)
        print("sample[%3d] %5d Hz  offset=%8d  w1=%d w2=%d%s  %r"
              % (i, s["sampleRate"], s["offset"], s["word1"], s["word2"], extra, nm))
    if nse is not None:
        print("nse %s: %d bytes" % (nsePath, len(nse)))


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    command, path = sys.argv[1], sys.argv[2]
    if command == "dump":
        cmd_dump(path)
    elif command == "zones":
        cmd_zones(path)
    elif command == "samples":
        cmd_samples(path, sys.argv[3] if len(sys.argv) > 3 else None)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
