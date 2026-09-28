#!/usr/bin/env python3
"""Work out what a Harmonix `.str` actually contains, before anyone writes a decoder.

The trap this exists to avoid: the EE submits `.str` payloads with command `'i'`, and on the
SYNTH service `'i'` means "SPU2 ADPCM upload" (AMPLITUDE_RECOMP.md 4 #81). It is therefore very
easy to assume `.str` is ADPCM too, the way `.nse` is. It is also 16-byte aligned, which is the
SPU2 ADPCM block size, so the file size argues for ADPCM as well.

So the two readings are tested against each other on evidence rather than on the file extension:

  * lag-1 autocorrelation. Speech sampled at 22-48 kHz is very smooth sample to sample, so read
    the RIGHT way it scores > 0.9. Read the WRONG way (compressed nibbles read as int16, or PCM
    read as ADPCM) neighbouring values are near-independent and it collapses toward 0.
  * the SPU2 ADPCM flag byte. In a real ADPCM stream byte 1 of every 16-byte block is a small
    flag (0-7). If that byte is uniformly distributed - and especially if 0xFF is common - the
    data is not ADPCM, it is the high byte of small negative 16-bit samples.
  * even/odd correlation, to tell interleaved stereo from mono.

Usage:  python str_probe.py <file.str> [--rate 22050] [--wav out.wav]
"""
import struct
import sys
import wave


def lag1(values):
    n = len(values)
    if n < 3:
        return 0.0
    mean = sum(values) / n
    num = 0.0
    den = 0.0
    prev = values[0] - mean
    for i in range(1, n):
        cur = values[i] - mean
        num += prev * cur
        den += prev * prev
        prev = cur
    den += prev * prev
    return (num / den) if den else 0.0


def decode_adpcm(data, blocks):
    """SPU2 ADPCM: 16-byte blocks, byte0 = shift|filter<<4, byte1 = flags, 28 nibbles."""
    f0 = [0.0, 60.0 / 64, 115.0 / 64, 98.0 / 64, 122.0 / 64]
    f1 = [0.0, 0.0, -52.0 / 64, -55.0 / 64, -60.0 / 64]
    out = []
    hist1 = hist2 = 0.0
    for b in range(blocks):
        off = b * 16
        if off + 16 > len(data):
            break
        shift = data[off] & 0x0F
        filt = (data[off] >> 4) & 0x0F
        if filt > 4:
            filt = 0
        for i in range(14):
            byte = data[off + 2 + i]
            for nib in (byte & 0x0F, (byte >> 4) & 0x0F):
                s = nib - 16 if nib > 7 else nib
                sample = float(s << (12 - shift)) if shift <= 12 else 0.0
                sample += hist1 * f0[filt] + hist2 * f1[filt]
                hist2 = hist1
                hist1 = sample
                out.append(max(-32768.0, min(32767.0, sample)))
    return out


def main():
    args = sys.argv[1:]
    rate = 22050
    wav_path = None
    if "--rate" in args:
        i = args.index("--rate")
        rate = int(args[i + 1])
        del args[i:i + 2]
    if "--wav" in args:
        i = args.index("--wav")
        wav_path = args[i + 1]
        del args[i:i + 2]
    path = args[0]

    data = open(path, "rb").read()
    lead = 0
    while lead < len(data) and data[lead] == 0:
        lead += 1
    print("file            %s" % path)
    print("size            %d bytes (%d 16-byte blocks, remainder %d)"
          % (len(data), len(data) // 16, len(data) % 16))
    print("leading zeros   %d bytes (%.3f s at %d Hz mono 16-bit)"
          % (lead, lead / 2.0 / rate, rate))

    body = data[lead & ~15:]
    sample_bytes = body[:400000]

    # --- reading A: little-endian 16-bit PCM
    pcm = list(struct.unpack_from("<%dh" % (len(sample_bytes) // 2), sample_bytes))
    r_pcm = lag1(pcm[:100000])
    peak = max(abs(v) for v in pcm[:100000]) if pcm else 0

    # --- reading B: SPU2 ADPCM
    adpcm = decode_adpcm(sample_bytes, 3000)
    r_adpcm = lag1(adpcm)

    # --- the ADPCM flag byte, which should be tiny if this really is ADPCM
    flags = {}
    for b in range(len(sample_bytes) // 16):
        f = sample_bytes[b * 16 + 1]
        flags[f] = flags.get(f, 0) + 1
    top = sorted(flags.items(), key=lambda kv: -kv[1])[:6]
    small = sum(c for f, c in flags.items() if f <= 7)
    total = sum(flags.values())

    print()
    print("READING A - little-endian 16-bit PCM")
    print("   lag-1 autocorrelation  %.4f      (> 0.9 = smooth audio, this reading is right)" % r_pcm)
    print("   peak magnitude         %d" % peak)
    print("READING B - SPU2 ADPCM (as `.nse` uses)")
    print("   lag-1 autocorrelation  %.4f" % r_adpcm)
    print("   block flag byte, top:  %s" % ", ".join("0x%02X:%d" % (f, c) for f, c in top))
    print("   flags <= 7:            %.1f%%  (a real ADPCM stream is ~100%%)"
          % (100.0 * small / total if total else 0.0))

    # --- mono or interleaved stereo?
    ev = pcm[0:100000:2]
    od = pcm[1:100000:2]
    print()
    print("CHANNELS")
    print("   lag-1 of even samples  %.4f" % lag1(ev))
    print("   lag-1 of odd samples   %.4f" % lag1(od))
    print("   (both high AND clearly above the interleaved lag-1 => 2 interleaved channels)")

    for r in (11025, 22050, 24000, 32000, 44100, 48000):
        print("   %5d Hz -> mono %6.1f s   stereo %6.1f s"
              % (r, len(data) / 2.0 / r, len(data) / 4.0 / r))

    if wav_path:
        with wave.open(wav_path, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(sample_bytes[:len(sample_bytes) & ~1])
        print("\nwrote %s (raw PCM reading, %d Hz mono) - listen to settle it" % (wav_path, rate))


if __name__ == "__main__":
    main()
