"""Absolute band levels of our recording against PCSX2's (session 20, #184).

Usage: band_levels.py <pcsx2_loopback.wav> <from_s> <to_s> <pcsx2_factor> <ours.wav> <from_s> <to_s>

pcsx2_factor turns PCSX2's loopback back into its digital level: endpoint volume x PCSX2's session
volume (tools/session_volumes.exe; 0.341 x 0.25 on the user's machine). Ours is the runner's own
PS2X_AUDIO_RECORD (digital). Prints ours - PCSX2 in dB per band, and overall.
"""
import sys
import wave

import numpy as np


def load(path, a, b):
    w = wave.open(path)
    rate = w.getframerate()
    x = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(float).reshape(-1, 2).mean(1)
    return x[int(a * rate):int(b * rate)]


def spectrum(x, n=8192):
    window = np.hanning(n)
    acc = np.zeros(n // 2 + 1)
    count = 0
    for i in range(0, len(x) - n, n // 2):
        acc += np.abs(np.fft.rfft(x[i:i + n] * window)) ** 2
        count += 1
    return acc / max(count, 1)


def main():
    a = sys.argv
    ref = load(a[1], float(a[2]), float(a[3])) / float(a[4])
    ours = load(a[5], float(a[6]), float(a[7]))
    f = np.fft.rfftfreq(8192, 1 / 48000)
    sr, so = spectrum(ref), spectrum(ours)
    edges = [30, 60, 90, 125, 180, 250, 350, 500, 700, 1000, 1400, 2000, 2800, 4000, 5600, 8000, 11000, 16000]
    print('band Hz      ours - PCSX2 (dB)')
    for lo, hi in zip(edges[:-1], edges[1:]):
        m = (f >= lo) & (f < hi)
        print('%5d-%5d  %+6.1f' % (lo, hi, 10 * np.log10(so[m].sum() / sr[m].sum())))
    rr, ro = np.sqrt(np.mean(ref ** 2)), np.sqrt(np.mean(ours ** 2))
    print('overall RMS ours %.0f PCSX2 %.0f -> %+.1f dB' % (ro, rr, 20 * np.log10(ro / rr)))


if __name__ == '__main__':
    main()
