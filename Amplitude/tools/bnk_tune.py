#!/usr/bin/env python3
r"""Check the synth's pitch mapping against the banks themselves.

The mapping in ps2_harmonix_synth.cpp is

    sounding = native * 2^((note - baseKey + transpose + fine/100) / 12)

where `native` is the sample's own recorded pitch. For a note to sound in tune - which is what a
music game requires - playing MIDI note N must sound at N's frequency, so the sample's recorded
pitch has to satisfy

    native = freq(baseKey - transpose - fine/100)

Every term on the right comes from the bank's metadata and `native` comes from the audio, so
measuring the decoded sample's fundamental and comparing is an independent test of

  * the identification of `baseKey`, `transpose` and `fineTranspose` in the SDES record,
  * the sample-rate field in the SAMP record (a wrong rate scales every fundamental),
  * and the SIGN of both transposes - the one thing `sceSdNote2Pitch`'s unsigned `center_fine`
    parameter makes easy to get backwards.

A systematic offset shows up as a non-zero median error in cents; a sign error on `transpose`
shows up as an error correlated with `transpose`.

Usage:
    python bnk_tune.py <bank.bnk> [<blob.nse>]     - per-zone report plus the summary
    python bnk_tune.py --ark <substring>           - every matching bank straight out of MAIN.ARK
"""
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bnk  # noqa: E402

A4 = 440.0


def note_to_freq(note):
    return A4 * (2.0 ** ((note - 69.0) / 12.0))


def freq_to_note(freq):
    return 69.0 + 12.0 * math.log(freq / A4, 2.0)


def decode_adpcm(blob, offset, max_frames=200000):
    """Same SPU2 ADPCM as ps2_audio_vag.cpp, stopping at the end-flagged block."""
    coefficients = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]
    out = []
    s1 = s2 = 0
    at = offset
    while at + 16 <= len(blob) and len(out) < max_frames:
        header = blob[at]
        shift = header & 0x0F
        if shift > 12:
            shift = 9
        filt = (header >> 4) & 0x07
        if filt > 4:
            filt = 0
        flags = blob[at + 1]
        f0, f1 = coefficients[filt]
        for i in range(28):
            byte = blob[at + 2 + i // 2]
            nibble = (byte >> 4) if (i & 1) else (byte & 0x0F)
            if nibble & 8:
                nibble -= 16
            value = (nibble << (12 - shift)) + (f0 * s1 + f1 * s2 + 32) // 64
            value = max(-32768, min(32767, value))
            s2, s1 = s1, value
            out.append(value)
        at += 16
        if flags & 0x01:
            break
    return out


def fundamental(pcm, rate, low_hz=40.0, high_hz=2000.0):
    """Autocorrelation pitch estimate over the sample's loudest window.

    Returns (frequency, confidence). Confidence is the normalised autocorrelation peak; below
    about 0.6 the sample is noise or percussion and the estimate means nothing.
    """
    if len(pcm) < 2048:
        return None, 0.0
    window = min(16384, len(pcm))
    # Pick the loudest window: attacks and tails are the worst places to measure.
    best_at, best_energy = 0, -1.0
    step = max(1, (len(pcm) - window) // 16) if len(pcm) > window else 1
    for start in range(0, max(1, len(pcm) - window), step):
        energy = sum(float(v) * v for v in pcm[start:start + window:16])
        if energy > best_energy:
            best_energy, best_at = energy, start
    chunk = [float(v) for v in pcm[best_at:best_at + window]]
    mean = sum(chunk) / len(chunk)
    chunk = [v - mean for v in chunk]
    energy0 = sum(v * v for v in chunk)
    if energy0 <= 0.0:
        return None, 0.0

    min_lag = max(2, int(rate / high_hz))
    max_lag = min(len(chunk) - 1, int(rate / low_hz))
    if max_lag <= min_lag:
        return None, 0.0
    best_lag, best_score = 0, 0.0
    for lag in range(min_lag, max_lag):
        acc = 0.0
        for i in range(0, len(chunk) - lag, 4):
            acc += chunk[i] * chunk[i + lag]
        norm = 0.0
        for i in range(0, len(chunk) - lag, 4):
            norm += chunk[i + lag] * chunk[i + lag]
        if norm <= 0.0:
            continue
        score = acc / math.sqrt(norm * (energy0 / 4.0))
        if score > best_score:
            best_score, best_lag = score, lag
    if best_lag == 0:
        return None, 0.0
    return rate / best_lag, best_score


def analyse(bank, blob, label, confidence_floor=0.75, verbose=True):
    rows = []
    for index, inst in enumerate(bank["instruments"]):
        for z in range(inst["firstZone"], inst["firstZone"] + inst["zoneCount"]):
            if z >= len(bank["zones"]):
                break
            zone = bank["zones"][z]
            sample = bank["samples"][zone["sampleIndex"]]
            pcm = decode_adpcm(blob, sample["offset"])
            if not pcm:
                continue
            freq, confidence = fundamental(pcm, sample["sampleRate"])
            if freq is None or confidence < confidence_floor:
                continue
            predicted = zone["baseKey"] - zone["transpose"] - zone["fineTranspose"] / 100.0
            measured = freq_to_note(freq)
            cents = (measured - predicted) * 100.0
            rows.append((z, index, zone, sample, freq, confidence, cents))
    if verbose:
        for z, index, zone, sample, freq, confidence, cents in rows:
            name = bank["zoneNames"][z] if z < len(bank["zoneNames"]) else ""
            print("  zone[%3d] inst %d base=%3d tr=%+d/%+d rate=%5d  measured %7.2f Hz "
                  "(conf %.2f)  error %+7.1f cents  %r"
                  % (z, index, zone["baseKey"], zone["transpose"], zone["fineTranspose"],
                     sample["sampleRate"], freq, confidence, cents, name))
    return rows


def summarise(rows, label):
    if not rows:
        print("%s: no zone gave a confident pitch estimate" % label)
        return
    cents = sorted(r[6] for r in rows)
    median = cents[len(cents) // 2]
    # Octave errors are the autocorrelation's own failure mode, not the synth's; report them
    # separately rather than letting them move the median.
    near = [c for c in cents if abs(c) < 50.0]
    octave = [c for c in cents if abs(abs(c) - 1200.0) < 50.0]
    print("%s: %d pitched zones | median error %+.1f cents | within 50 cents: %d (%.0f%%) | "
          "octave off: %d" % (label, len(cents), median, len(near),
                              100.0 * len(near) / len(cents), len(octave)))
    with_transpose = [r[6] for r in rows if r[2]["transpose"] != 0]
    if with_transpose:
        w = sorted(with_transpose)
        print("    zones with a non-zero transpose: %d, median error %+.1f cents "
              "(a sign error here would show as a large split)" % (len(w), w[len(w) // 2]))
    with_fine = [r[6] for r in rows if r[2]["fineTranspose"] != 0]
    if with_fine:
        w = sorted(with_fine)
        print("    zones with a non-zero fineTranspose: %d, median error %+.1f cents"
              % (len(w), w[len(w) // 2]))


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 2
    if args[0] == "--ark":
        import ark
        needle = args[1].lower() if len(args) > 1 else ".bnk"
        handle, entries = ark.read_index()
        blobs = {e["path"]: e for e in entries}
        total = []
        for e in entries:
            if not e["path"].endswith(".bnk") or needle not in e["path"].lower():
                continue
            nse = e["path"][:-4] + ".nse"
            if nse not in blobs:
                continue
            handle.seek(e["offset"])
            chunks, _ = bnk.parse_chunks(handle.read(e["size"]))
            bank = {
                "instruments": bnk.parse_instruments(chunks.get("INST", b"")),
                "zones": bnk.parse_sdes(chunks.get("SDES", b"")),
                "samples": bnk.parse_samples(chunks.get("SAMP", b"")),
                "zoneNames": bnk.parse_names(chunks.get("SDNM", b"")),
            }
            start = 0
            for inst in bank["instruments"]:
                inst["firstZone"] = start
                start += inst["zoneCount"]
            handle.seek(blobs[nse]["offset"])
            blob = handle.read(blobs[nse]["size"])
            rows = analyse(bank, blob, e["path"], verbose=False)
            summarise(rows, e["path"])
            total.extend(rows)
        summarise(total, "ALL")
        return 0

    bank = bnk.load(args[0])
    nse = args[1] if len(args) > 1 else os.path.splitext(args[0])[0] + ".nse"
    blob = open(nse, "rb").read()
    rows = analyse(bank, blob, args[0])
    summarise(rows, args[0])
    return 0


if __name__ == "__main__":
    sys.exit(main())
