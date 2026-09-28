"""Sample-accurate comparison of a recorded intro-movie WAV against AMP.PSS's own PCM (session 20).

Usage: movie_audio_diff.py <recording.wav> [--plot out.png]

movie_audio_check.py aligns 9600-sample windows every 4 s, which proves the right audio plays in
time but not that it plays cleanly. This finds the one global offset (and gain), then walks the
whole movie in 256-sample units (one SPU2 ring unit per channel) and reports every unit whose
residual (recording - gain x reference) is loud relative to the music: clicks, dropped or
repeated samples, tearing inside a unit.
"""
import struct
import sys
import wave

import numpy as np


def reference():
    d = open(r'G:\Coding\PS2Recomp\Amplitude\disc\AMP.PSS', 'rb').read()
    pos = 0
    chunks = []
    while True:
        k = d.find(b'\x00\x00\x01\xbd', pos)
        if k < 0:
            break
        ln = struct.unpack('>H', d[k + 4:k + 6])[0]
        hl = d[k + 8]
        chunks.append(d[k + 9 + hl + 4:k + 6 + ln])
        pos = k + 6 + ln
    s = b''.join(chunks)
    s = s[s.find(b'SSbd') + 8:]
    s = s[:len(s) // 1024 * 1024]
    units = np.frombuffer(s, dtype='<i2').reshape(-1, 512).astype(np.float64)
    left = units[:, :256].reshape(-1)
    right = units[:, 256:].reshape(-1)
    return left, right


def main():
    path = sys.argv[1]
    refL, refR = reference()
    w = wave.open(path)
    rate = w.getframerate()
    ch = w.getnchannels()
    raw = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2').astype(np.float64)
    recL = raw[0::ch]
    recR = raw[1::ch] if ch > 1 else recL
    print('recording %s: %d Hz, %d ch, %.1f s; reference %.1f s' % (path, rate, ch, len(recL) / rate, len(refL) / 48000))
    if rate != 48000:
        print('NOTE: the recording is not 48 kHz; only coarse checks are meaningful')
    # Global offset: FFT cross-correlation of a loud 2 s chunk of the reference against the whole
    # recording.
    seg0 = int(np.argmax(np.abs(refL) > 5000))
    probe = refL[seg0:seg0 + 96000]
    size = 1
    while size < len(recL) + len(probe):
        size *= 2
    corr = np.fft.irfft(np.fft.rfft(recL, size) * np.conj(np.fft.rfft(probe, size)), size)
    best = (0.0, int(np.argmax(corr[:len(recL)])))
    offset = best[1] - seg0  # rec index = ref index + offset
    n = min(len(refL), len(recL) - offset)
    a = refL[:n]
    b = recL[offset:offset + n]
    gain = float(np.dot(a, b) / max(np.dot(a, a), 1.0))
    print('offset %d samples (%.3f s), gain %.4f' % (offset, offset / 48000.0, gain))
    resL = recL[offset:offset + n] - gain * refL[:n]
    resR = recR[offset:offset + n] - gain * refR[:n]
    units = n // 256
    bad = []
    for u in range(units):
        sl = slice(u * 256, (u + 1) * 256)
        sig = np.sqrt(np.mean((gain * refL[sl]) ** 2) + 1.0)
        err = max(np.max(np.abs(resL[sl])), np.max(np.abs(resR[sl])))
        if err > max(64.0, 0.25 * sig):
            bad.append((u, u * 256 / 48000.0, err, sig))
    print('units: %d, bad: %d' % (units, len(bad)))
    total_err = np.sqrt(np.mean(resL ** 2)) / max(np.sqrt(np.mean((gain * refL[:n]) ** 2)), 1.0)
    print('overall residual / signal (rms): %.5f' % total_err)
    for u, t, err, sig in bad[:40]:
        # What does the residual look like: a spike, a step, or a whole wrong unit?
        sl = resL[u * 256:(u + 1) * 256]
        spikes = int(np.sum(np.abs(sl) > 0.5 * err))
        print('  unit %5d  t=%7.3fs  max err %7.0f  signal rms %7.0f  samples near max: %d' % (u, t, err, sig, spikes))
    if '--plot' in sys.argv and bad:
        try:
            import matplotlib
            matplotlib.use('Agg')
            import matplotlib.pyplot as plt
            u = bad[0][0]
            lo, hi = max(0, (u - 2) * 256), (u + 3) * 256
            plt.figure(figsize=(14, 5))
            plt.plot(recL[offset + lo:offset + hi], label='recording')
            plt.plot(gain * refL[lo:hi], label='reference', alpha=0.7)
            plt.plot(resL[lo:hi], label='residual')
            plt.legend()
            plt.savefig(sys.argv[sys.argv.index('--plot') + 1])
        except ImportError:
            pass


if __name__ == '__main__':
    main()
