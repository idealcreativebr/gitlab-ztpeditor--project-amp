#!/usr/bin/env python3
"""Compares performance captures (session 32) over the seconds spent IN A SONG (screen 'blank' with
a song ticking): frame rate shown / drawn by the game, hitches, frame-time percentiles, VBlank
lateness, our CPU, GPU use and each hot thread's CPU.

    python capture_compare.py <capture folder or zip> [...] [--song NAME] [--skip SECONDS]

--skip drops the first seconds of each song stretch (the song's load hitch).
"""
import argparse
import collections
import csv
import io
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from capture_report import open_capture  # noqa: E402


def rows(files, name):
    text = files.get(name)
    return list(csv.DictReader(io.StringIO(text))) if text else []


def f(row, key):
    try:
        return float(row[key])
    except (KeyError, TypeError, ValueError):
        return -1.0


def pct(values, q):
    if not values:
        return -1.0
    v = sorted(values)
    return v[min(len(v) - 1, int(q * len(v)))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('captures', nargs='+')
    ap.add_argument('--song', default='')
    ap.add_argument('--skip', type=float, default=5.0)
    args = ap.parse_args()
    threads_of_interest = ['GameThread', 'Vif1Worker', 'MainThread', 'GifWorker', 'VBlankPacer']
    header = ('%-34s %5s %7s %7s %7s %7s %7s %7s %6s %6s %6s ' % ('capture', 'secs', 'shown/s', 'game/s', 'hitch%', 'p99ms',
                                                                    'vbl8/s', 'cores', 'sys%', 'gpu%', 'core%') +
              ' '.join('%6s' % t[:6] for t in threads_of_interest))
    print(header)
    for path in args.captures:
        files = open_capture(path)
        samples = rows(files, 'samples.csv')
        frames = rows(files, 'frames.csv')
        threads = rows(files, 'threads.csv')
        song_secs = []
        start = None
        for s in samples:
            in_song = s.get('screen') == 'blank' and s.get('song') and (not args.song or s['song'] == args.song)
            if in_song:
                if start is None:
                    start = f(s, 't_s')
                if f(s, 't_s') - start >= args.skip:
                    song_secs.append(s)
            else:
                start = None
        if not song_secs:
            print('%-34s (no song seconds)' % os.path.basename(path.rstrip('/\\')))
            continue
        t_set = {round(f(s, 't_s'), 1) for s in song_secs}
        sec_ints = {int(f(s, 't_s')) for s in song_secs}
        win = [fr for fr in frames if fr.get('skipped') == '0' and int(f(fr, 't_ms') / 1000.0) + 1 in sec_ints]
        iv = [f(fr, 'interval_ms') for fr in win if f(fr, 'interval_ms') > 0]
        n = len(song_secs)
        shown = sum(f(s, 'fps_shown') for s in song_secs) / n
        game = sum(f(s, 'fps_game') for s in song_secs) / n
        vbl8 = sum(f(s, 'vblanks_late8') for s in song_secs) / n
        cores = statistics.median(f(s, 'cpu_proc_cores') for s in song_secs)
        sysp = statistics.median(f(s, 'cpu_sys_pct') for s in song_secs)
        corep = statistics.median(f(s, 'core_max_pct') for s in song_secs)
        gpus = [f(s, 'gpu3d_ours_pct') for s in song_secs if 0 <= f(s, 'gpu3d_ours_pct') <= 400]
        gpu = statistics.median(gpus) if gpus else -1
        hitch = 100.0 * sum(1 for x in iv if x > 25.0) / max(1, len(iv))
        tc = collections.defaultdict(float)
        for r in threads:
            if round(f(r, 't_s'), 1) in t_set:
                tc[r['thread']] += f(r, 'cpu_pct_of_one_core')
        print('%-34.34s %5d %7.1f %7.1f %7.2f %7.1f %7.2f %7.2f %6.1f %6.1f %6.1f ' % (
            os.path.basename(path.rstrip('/\\')), n, shown, game, hitch, pct(iv, .99), vbl8, cores, sysp, gpu, corep) +
              ' '.join('%6.1f' % (tc[t] / n) for t in threads_of_interest))


if __name__ == '__main__':
    main()
