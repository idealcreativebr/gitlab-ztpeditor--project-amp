"""Local alignment of recorded movie audio against AMP.PSS PCM, plus where the silent gaps fall."""
import array
import struct
import sys
import wave

import numpy as np

rec = sys.argv[1]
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
units = np.frombuffer(s, dtype='<i2').reshape(-1, 512)
ref = units[:, :256].reshape(-1).astype(np.float64)

w = wave.open(rec)
r = w.getframerate()
L = np.frombuffer(w.readframes(w.getnframes()), dtype='<i2')[0::2].astype(np.float64)
start = int(np.argmax(np.abs(L) > 200))

res = []
for sec in range(2, 64, 4):
    x = ref[sec * 48000:sec * 48000 + 9600]
    lo = start + sec * 48000 - 96000
    hi = start + sec * 48000 + 96000
    y = L[max(lo, 0):hi + 9600]
    if len(y) < 9600 + 1000:
        break
    c = np.correlate(y, x, mode='valid')
    norms = np.sqrt(np.convolve(y * y, np.ones(9600), mode='valid'))
    cn = c / (norms * np.sqrt((x * x).sum()) + 1e-9)
    i = int(np.argmax(cn))
    res.append('%ds: r=%.2f lag=%+.2fs' % (sec, cn[i], (max(lo, 0) + i - (start + sec * 48000)) / r))
print('\n'.join(res))

blk = np.abs(L[start:start + 66 * 48000]).reshape(-1, 256).max(axis=1) if len(L) >= start + 66 * 48000 else None
if blk is not None:
    silent = np.where(blk < 8)[0]
    runs = []
    for b in silent:
        if runs and b == runs[-1][1] + 1:
            runs[-1][1] = b
        else:
            runs.append([b, b])
    print('silent runs (start s, length ms):', [('%.2f' % (a * 256 / r), int((b - a + 1) * 256 / r * 1000)) for a, b in runs[:30]], len(runs))
