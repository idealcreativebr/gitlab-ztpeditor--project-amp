"""Clipping in PCSX2 vs ours, matched section by section (session 21).

Usage: pcsx2_clip_compare.py <ours.wav> <pcsx2.wav> <pcsx2_gain> <ours_from_s> <pcsx2_from_s> <seconds>

PCSX2's spu2Output (SPU2/spu2.cpp) clamps the SPU2's output to 16 bits, divides by 32767, then runs
a DC blocker, y = x - x[-1] + 0.995 y[-1] (~38 Hz), and hands floats on WITHOUT clamping again - so
clipped flat tops come out as sloped overshoots past full scale. That filter is inverted here
(x = x[-1] + y - 0.995 y[-1]; the integration's drift removed with a slow moving average), which
brings back PCSX2's clamped signal; then both recordings are cut to the same song span (attract_ab.py
gives the offsets) and flat tops are counted: runs of >= 3 samples on one channel within 1 LSB of
each other at >= 99% of full scale. Ours is also passed through PCSX2's DC blocker, to compare the
two exactly as PCSX2 would play them.
"""
import sys

import numpy as np

sys.path.insert(0, __file__.rsplit('\\', 1)[0])
from attract_ab import load  # noqa: E402


def dc_block(x, a=0.995, block=2000):
    """y[n] = x[n] - x[n-1] + a y[n-1], vectorised per block: y[s+j] = a^(j+1) (y[s-1] + sum d[s+k] a^-(k+1))."""
    d = np.diff(x, axis=0, prepend=np.zeros((1, x.shape[1])))
    y = np.empty_like(x)
    state = np.zeros(x.shape[1])
    powers = a ** np.arange(1, block + 1)
    for s in range(0, len(x), block):
        seg = d[s:s + block]
        m = len(seg)
        p = powers[:m, None]
        y[s:s + m] = p * (state + np.cumsum(seg / p, axis=0))
        state = y[s + m - 1]
    return y


def dc_unblock(y):
    d = y.copy()
    d[1:] -= 0.995 * y[:-1]
    x = np.cumsum(d, axis=0)
    # The integration constant (and float32 noise) drifts slowly: take out a 0.5 s moving average
    # (a running sum, so it is linear in the length).
    k = 24000
    c = np.cumsum(np.vstack([np.zeros((1, x.shape[1])), x]), axis=0)
    n = len(x)
    lo = np.clip(np.arange(n) - k // 2, 0, n)
    hi = np.clip(np.arange(n) + k // 2, 0, n)
    avg = (c[hi] - c[lo]) / (hi - lo)[:, None]
    return x - avg


def flat_tops(x, full=32767.0):
    count = 0
    for c in range(x.shape[1]):
        a = x[:, c]
        high = np.abs(a) >= 0.99 * full
        same = np.abs(np.diff(a)) <= 1.0
        run = high[1:] & high[:-1] & same
        # runs of >= 3 samples = two consecutive "same" steps
        count += int((run[1:] & run[:-1]).sum())
    return count


def main():
    rate, ours = load(sys.argv[1])
    _, ref = load(sys.argv[2])
    gain = float(sys.argv[3])
    o0, p0, secs = float(sys.argv[4]), float(sys.argv[5]), float(sys.argv[6])
    n = int(secs * rate)
    ours = ours[int(o0 * rate):int(o0 * rate) + n]
    ref = ref[int(p0 * rate):int(p0 * rate) + n] / gain
    print('span %.0f s; PCSX2 gain %.4f' % (secs, gain))
    pc = dc_unblock(ref)
    ours_dc = dc_block(ours)
    step = 10 * rate
    print('\n   t     ours clip  ours flat  pcsx2 flat | ours>30k(dc)  pcsx2>30k | rms ours  pcsx2')
    to = tp = tfo = 0
    for s in range(0, n, step):
        so, sp = ours[s:s + step], pc[s:s + step]
        sod, spr = ours_dc[s:s + step], ref[s:s + step]
        co = int((np.abs(so) >= 32766).sum())
        fo = flat_tops(so)
        fp = flat_tops(sp, full=float(np.percentile(np.abs(pc), 99.999)) if False else 32767.0)
        ho = int((np.abs(sod) > 30000).sum())
        hp = int((np.abs(spr) > 30000).sum())
        to += fo
        tp += fp
        tfo += co
        print('%5.0f  %9d  %9d  %9d  | %11d  %9d | %7.0f  %6.0f' %
              (s / rate, co, fo, fp, ho, hp, np.sqrt((so ** 2).mean()), np.sqrt((spr ** 2).mean())))
    print('\ntotal: ours %d samples at the clamp (%d in flat runs); PCSX2 %d in flat runs (DC blocker undone)' % (tfo, to, tp))
    print('max |x|: ours %.0f, PCSX2 undone %.0f, PCSX2 as captured %.0f, ours through the DC blocker %.0f' %
          (np.abs(ours).max(), np.abs(pc).max(), np.abs(ref).max(), np.abs(ours_dc).max()))


if __name__ == '__main__':
    main()
