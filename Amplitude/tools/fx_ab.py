"""Which of our mixes sounds like PCSX2? (session 20, #182)

Usage: fx_ab.py [--from SECONDS] <reference.wav> <ours_a.wav> [<ours_b.wav> ...]
  --from: where the music starts in the reference (PCSX2's capture opens with the FMV's tail).

The reference is PCSX2's title-screen music recorded off the audio device (pcsx2_title_audio.ps1);
ours are the runner's PS2X_AUDIO_RECORD of the same screen, e.g. with PS2X_SPU2_FX=1 and =0.

Waveforms cannot be compared between two emulators - PCSX2 interpolates voices (gaussian) and
starts notes on the sample, we step samples and start notes on the 10 ms callback, and either
scrambles the phase of polyphonic music. Echoes and reverb live in the spectral ENVELOPE, so this
compares log band energies: 32 log-spaced bands 60 Hz - 16 kHz, 10 ms frames. Each file is aligned
to the reference by cross-correlating onset strength, then scored by the correlation of every
band's log-energy track with the reference's over the overlap (1.0 = the same envelope in every
band). Also prints the mean log level difference per band group, to show where the mixes differ.
"""
import sys
import wave

import numpy as np

HOP = 480      # 10 ms at 48 kHz
FFT = 2048
BANDS = 32


def load(path):
    w = wave.open(path)
    rate = w.getframerate()
    ch = w.getnchannels()
    raw = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float64)
    data = raw.reshape(-1, ch).mean(1) if ch > 1 else raw
    return rate, data


def bands(x, rate):
    frames = (len(x) - FFT) // HOP
    window = np.hanning(FFT)
    edges = np.geomspace(60.0, 16000.0, BANDS + 1)
    bins = np.fft.rfftfreq(FFT, 1.0 / rate)
    idx = [np.where((bins >= edges[b]) & (bins < edges[b + 1]))[0] for b in range(BANDS)]
    out = np.zeros((frames, BANDS))
    for f in range(frames):
        spec = np.abs(np.fft.rfft(x[f * HOP:f * HOP + FFT] * window)) ** 2
        out[f] = [spec[i].sum() if len(i) else 0.0 for i in idx]
    return np.log10(out + 1.0)


def onset(b):
    d = np.diff(b, axis=0)
    return np.concatenate([[0.0], np.maximum(d, 0).sum(1)])


def main():
    args = sys.argv[1:]
    start_s = 0.0
    if args and args[0] == '--from':
        start_s = float(args[1])
        args = args[2:]
    rate, ref = load(args[0])
    rb = bands(ref, rate)
    first = int(start_s * rate / HOP)
    ro = onset(rb)[first:]
    print('reference %s: %.1f s, compared from %.1f s' % (args[0], len(ref) / rate, first * HOP / rate))
    for path in args[1:]:
        _, ours = load(path)
        ob = bands(ours, rate)
        oo = onset(ob)
        size = 1
        while size < len(ro) + len(oo):
            size *= 2
        c = np.fft.irfft(np.fft.rfft(oo - oo.mean(), size) * np.conj(np.fft.rfft(ro - ro.mean(), size)), size)
        # The music may loop, so several lags correlate; score the best few and keep the best
        # (the same best-case treatment for every file).
        cand = []
        order = np.argsort(c)[::-1]
        for k in order:
            lag = int(k) if k < size // 2 else int(k) - size
            if lag < 0 or any(abs(lag - q) < 50 for q in cand):
                continue
            cand.append(lag)
            if len(cand) >= 6:
                break
        best = None
        for lag in cand:
            n = min(len(rb) - first, len(ob) - lag)
            if n < 200:
                continue
            A = rb[first:first + n]
            B = ob[lag:lag + n]
            per_band = []
            for b in range(BANDS):
                x = A[:, b] - A[:, b].mean()
                y = B[:, b] - B[:, b].mean()
                den = np.sqrt(np.dot(x, x) * np.dot(y, y))
                per_band.append(np.dot(x, y) / den if den > 0 else 0.0)
            per_band = np.array(per_band)
            if best is None or per_band.mean() > best[0].mean():
                best = (per_band, lag, n, A, B)
        if best is None:
            print('%-40s alignment failed' % path)
            continue
        per_band, lag, n, A, B = best
        lag -= first  # report: ours frame = ref frame + lag
        # Level shape: our band levels minus the reference's, relative to the median band.
        diff = (B.mean(0) - A.mean(0))
        diff -= np.median(diff)
        groups = [(0, 8, 'low'), (8, 16, 'low-mid'), (16, 24, 'high-mid'), (24, 32, 'high')]
        print('%-40s lag %+.2f s over %.1f s: envelope correlation %.3f (bands: %s) | level vs ref dB: %s' % (
            path, lag * HOP / rate, n * HOP / rate, per_band.mean(),
            ' '.join('%.2f' % per_band[g0:g1].mean() for g0, g1, _ in groups),
            ' '.join('%s %+.1f' % (name, 10 * diff[g0:g1].mean()) for g0, g1, name in groups)))


if __name__ == '__main__':
    main()
