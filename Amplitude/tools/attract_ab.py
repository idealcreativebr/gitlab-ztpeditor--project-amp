"""Matched gameplay-music A/B against PCSX2 (session 21): alignment, level, clipping.

Usage: attract_ab.py <ours.wav> <pcsx2.wav> [pcsx2_gain]

ours.wav  - the runner's PS2X_AUDIO_RECORD (the SPU2's digital output, int16).
pcsx2.wav - PCSX2's output (tools/process_loopback.exe or wasapi_loopback.exe ... float), any
            gain: pcsx2_gain (e.g. 0.25 = its Windows session volume) turns it back into the SPU2's
            digital level; without it the level is inferred from its flat tops, if it clipped.

Both are the same attract song (PS2X_ATTRACT_SONG / pcsx2_attract_audio.ps1 -Song). Waveforms are
never compared across emulators: 20 ms RMS envelopes are aligned by cross-correlation, then per
section: level difference, and clipped samples - ours at the 16-bit clamp, PCSX2's as runs of
samples sitting exactly at its own maximum magnitude.
"""
import struct
import sys

import numpy as np


def load(path):
    """16-bit PCM or 32-bit float WAV (the wave module reads only PCM) -> (rate, [n, 2] in int16 units)."""
    d = open(path, 'rb').read()
    pos = 12
    fmt = None
    data = None
    while pos + 8 <= len(d):
        cid = d[pos:pos + 4]
        size = struct.unpack_from('<I', d, pos + 4)[0]
        body = d[pos + 8:pos + 8 + size]
        if cid == b'fmt ':
            fmt = struct.unpack_from('<HHIIHH', body, 0)
        elif cid == b'data':
            data = body
        pos += 8 + size + (size & 1)
    tag, channels, rate, _, _, bits = fmt
    if tag == 3 or bits == 32:
        x = np.frombuffer(data[:len(data) // 4 * 4], dtype='<f4').astype(np.float64) * 32768.0
    else:
        x = np.frombuffer(data[:len(data) // 2 * 2], dtype='<i2').astype(np.float64)
    x = x[:len(x) // channels * channels]
    return rate, x.reshape(-1, channels)[:, :2]


def envelope(x, rate, hop):
    n = len(x) // hop
    m = (x[:n * hop] ** 2).mean(axis=1).reshape(n, hop).mean(axis=1)
    return 10.0 * np.log10(m + 1e-3)


def main():
    rate_o, ours = load(sys.argv[1])
    rate_p, ref = load(sys.argv[2])
    gain = float(sys.argv[3]) if len(sys.argv) > 3 and float(sys.argv[3]) > 0 else None
    assert rate_o == rate_p == 48000, (rate_o, rate_p)
    # Optional crops (seconds): where each recording's song region starts, so the alignment cannot
    # latch on to something else (PCSX2's capture opens with the intro movie).
    if len(sys.argv) > 5:
        ours = ours[int(float(sys.argv[4]) * rate_o):]
        ref = ref[int(float(sys.argv[5]) * rate_p):]
        print('cropped: ours from %.1f s, PCSX2 from %.1f s (times below are ours after the crop)' %
              (float(sys.argv[4]), float(sys.argv[5])))
    hop = 960  # 20 ms
    eo, ep = envelope(ours, rate_o, hop), envelope(ref, rate_p, hop)
    # Align on the music's shape: envelopes floored 50 dB under their peaks, mean removed.
    a = np.maximum(eo, eo.max() - 50.0)
    b = np.maximum(ep, ep.max() - 50.0)
    a = a - a.mean()
    b = b - b.mean()
    n = 1
    while n < len(a) + len(b):
        n *= 2
    corr = np.fft.irfft(np.fft.rfft(a, n) * np.conj(np.fft.rfft(b, n)), n)
    lag = int(np.argmax(corr))
    if lag > n // 2:
        lag -= n
    # ours[i] ~ ref[i - lag]
    print('alignment: ours = pcsx2 %+.2f s (correlation peak %.3g)' % (lag * hop / rate_o, corr.max() / (np.linalg.norm(a) * np.linalg.norm(b))))

    # Clip detection.
    peak_o = np.abs(ours).max()
    clip_o = np.abs(ours) >= 32766.0  # clamp(out1) x MVOL 0x3FFF = 32766
    peak_p = np.abs(ref).max()
    at_max = np.abs(np.abs(ref) - peak_p) <= peak_p * 1e-6
    # A flat top: two or more consecutive samples on the same channel at the maximum.
    runs_p = at_max[1:] & at_max[:-1]
    print('ours : peak %.0f, %d samples at the 16-bit clamp' % (peak_o, clip_o.sum()))
    print('PCSX2: peak %.1f (x%.4f of 32767), %d samples at its peak, %d in flat-top pairs' %
          (peak_p, peak_p / 32767.0, at_max.sum(), runs_p.sum()))
    if gain is None and runs_p.sum() >= 8:
        gain = peak_p / 32767.0
        print('PCSX2 clipped: its gain inferred from the flat tops = %.4f' % gain)
    if gain is not None:
        ref = ref / gain
        ep = ep - 20.0 * np.log10(gain)

    # Sections of 10 s on ours' timeline, where both have signal.
    sec = int(10.0 * rate_o / hop)
    print('\n  ours t    ours dB  pcsx2 dB   diff   ours clip  pcsx2 clip')
    total_o = total_p = 0
    diffs = []
    for s in range(0, len(eo), sec):
        i0, i1 = s, min(s + sec, len(eo))
        j0, j1 = i0 - lag, i1 - lag
        if j0 < 0 or j1 > len(ep):
            continue
        so = ours[i0 * hop:i1 * hop]
        sp = ref[j0 * hop:j1 * hop]
        ro = np.sqrt((so ** 2).mean())
        rp = np.sqrt((sp ** 2).mean())
        if ro < 30 and rp < 30:
            continue
        co = int((np.abs(so) >= 32766.0).sum())
        cp = int((np.abs(np.abs(sp) - (peak_p / gain if gain else peak_p)) <= (peak_p / gain if gain else peak_p) * 1e-6).sum())
        total_o += co
        total_p += cp
        d = 20 * np.log10((ro + 1e-9) / (rp + 1e-9))
        if ro > 300 and rp > 300:
            diffs.append(d)
        print('%8.1f  %8.1f  %8.1f  %+6.2f  %9d  %10d' % (i0 * hop / rate_o, 20 * np.log10(ro + 1e-9), 20 * np.log10(rp + 1e-9), d, co, cp))
    if diffs:
        print('\nlevel ours - PCSX2: median %+.2f dB, spread [%+.2f, %+.2f]' % (np.median(diffs), np.percentile(diffs, 10), np.percentile(diffs, 90)))
    print('clipped samples in the compared span: ours %d, PCSX2 %d' % (total_o, total_p))


if __name__ == '__main__':
    main()
