#!/usr/bin/env python3
r"""Measure the continuity of a mixer recording (PS2X_AUDIO_RECORD).

A rhythm game's music should be continuous once it starts. Two failure modes show up here:
  * silence gaps  - the synth ran out of scheduled notes because the guest could not supply the
                    next MIDI batch in real time,
  * clipping      - too much gain for the number of overlapping voices.

Reports, per file: where signal starts, how much of the run after that is silent, the longest
gap, the RMS level and the clipped-sample count. Comparing two files (for example
PS2X_SYNTH_IMMEDIATE on and off) is the point - the absolute numbers mean less than the delta.

Usage: python wav_gaps.py <file.wav> [<file.wav> ...]
"""
import array
import math
import struct
import sys


def read_pcm(path):
    data = open(path, "rb").read()
    if len(data) < 44 or data[:4] != b"RIFF":
        raise ValueError("%s is not a RIFF file" % path)
    rate = struct.unpack_from("<I", data, 24)[0]
    channels = struct.unpack_from("<H", data, 22)[0]
    # The recorder refreshes the header about once a second, but a run killed mid-second can still
    # leave it short; trust the file length instead.
    body = len(data) - 44
    body -= body % (2 * max(1, channels))
    samples = array.array("h")
    samples.frombytes(data[44:44 + body])
    return samples, rate, channels


def analyse(path, window_ms=100.0, silence_rms=40.0):
    samples, rate, channels = read_pcm(path)
    left = samples[0::channels] if channels > 1 else samples
    total = len(left)
    if total == 0:
        print("%s: empty" % path)
        return
    window = max(1, int(rate * window_ms / 1000.0))
    blocks = []
    for start in range(0, total - window, window):
        chunk = left[start:start + window]
        acc = 0.0
        for v in chunk:
            acc += float(v) * v
        blocks.append(math.sqrt(acc / len(chunk)))

    first = next((i for i, r in enumerate(blocks) if r > silence_rms), None)
    if first is None:
        print("%s: %.1f s, no signal anywhere" % (path, total / rate))
        return

    after = blocks[first:]
    silent = [i for i, r in enumerate(after) if r <= silence_rms]
    longest = run = 0
    for i, r in enumerate(after):
        run = run + 1 if r <= silence_rms else 0
        longest = max(longest, run)
    peak = max(abs(v) for v in left)
    clipped = sum(1 for v in left if abs(v) >= 32767)
    loud = [r for r in after if r > silence_rms]
    print("%s" % path)
    print("  %.1f s total, signal from %.1f s" % (total / rate, first * window_ms / 1000.0))
    print("  silence after that: %.1f%% of %.1f s | longest gap %.0f ms"
          % (100.0 * len(silent) / len(after), len(after) * window_ms / 1000.0,
             longest * window_ms))
    print("  mean RMS while sounding %.0f | peak %d | samples at full scale %d"
          % (sum(loud) / len(loud), peak, clipped))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    for path in sys.argv[1:]:
        analyse(path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
