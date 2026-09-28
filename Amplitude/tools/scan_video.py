#!/usr/bin/env python3
"""Score EVERY frame of a video with the green-wash metric, streaming from ffmpeg.

The first PCSX2 comparison sampled the 60 fps capture at 6 fps - one frame in ten - which cannot
see a one- or two-frame flash. That matters here: our runner is at ~11 fps, so an event lasting one
frame on console occupies 5.5x more wall time for us and reads as a persistent wash rather than a
blip. Before calling the wash ours, every frame of the reference has to be looked at.

Usage: scan_video.py <file.mkv> [width height]
"""
import subprocess
import sys
import numpy as np

path = sys.argv[1]
w = int(sys.argv[2]) if len(sys.argv) > 3 else 640
h = int(sys.argv[3]) if len(sys.argv) > 3 else 448

cmd = ["ffmpeg", "-v", "error", "-i", path, "-vf", "scale=%d:%d" % (w, h),
       "-f", "rawvideo", "-pix_fmt", "rgb24", "-"]
proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, bufsize=10 ** 8)

frame_bytes = w * h * 3
scores = []
n = 0
while True:
    buf = proc.stdout.read(frame_bytes)
    if len(buf) < frame_bytes:
        break
    a = np.frombuffer(buf, dtype=np.uint8).reshape(h, w, 3).astype(np.int16)
    top = a[: h // 2]
    r, g, b = top[..., 0], top[..., 1], top[..., 2]
    mask = (g > 110) & (g > r + 40) & (g > b + 40)
    scores.append(float(mask.mean()))
    n += 1
proc.stdout.close()
proc.wait()

s = np.array(scores)
print("%s: %d frames" % (path, n))
print("greenFrac  mean=%.4f median=%.4f p99=%.4f p999=%.4f max=%.4f"
      % (s.mean(), np.median(s), np.percentile(s, 99), np.percentile(s, 99.9), s.max()))
for thr in (0.5, 0.6, 0.7, 0.8):
    print("  frames over %.1f: %d (%.3f%%)" % (thr, int((s > thr).sum()), 100.0 * (s > thr).mean()))
top_idx = np.argsort(s)[::-1][:15]
print("  worst frames (index: score):", ", ".join("%d:%.3f" % (i, s[i]) for i in top_idx))
