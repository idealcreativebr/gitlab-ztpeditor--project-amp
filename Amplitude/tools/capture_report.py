#!/usr/bin/env python3
"""Reads a Project Amp performance capture (session 32: `--capture`, "Capture Performance.bat") and
prints what it says about stutter: the machine, frame times per screen/song, every hitch with the
stage of the present loop it was spent in, what the PC was doing in that second (CPU, clocks, GPU,
VRAM, page faults, disc, other programs) and the log lines around it, the F9 marks, and the threads.

    python capture_report.py <capture folder or .zip> [--hitch-ms 25] [--max-hitches 40] [--log-window 0.25]
"""
import argparse
import collections
import csv
import io
import os
import statistics
import sys
import zipfile


def open_capture(path):
    """{name: text} for every file of the capture (a folder, or a zip with / or \\ names)."""
    files = {}
    if os.path.isdir(path):
        for name in os.listdir(path):
            full = os.path.join(path, name)
            if os.path.isfile(full) and not name.endswith('.dmp'):
                with open(full, encoding='utf-8', errors='replace') as f:
                    files[name] = f.read()
    else:
        with zipfile.ZipFile(path) as z:
            for info in z.infolist():
                name = info.filename.replace('\\', '/').split('/')[-1]
                if name and not name.endswith('.dmp'):
                    files[name] = z.read(info).decode('utf-8', errors='replace')
    return files


def rows(files, name):
    text = files.get(name)
    if not text:
        return []
    return list(csv.DictReader(io.StringIO(text)))


def num(row, key, default=-1.0):
    try:
        return float(row.get(key, default))
    except (TypeError, ValueError):
        return default


STAGES = [
    ('waiting for the game (EE thread / VBlank)', lambda r: max(0.0, num(r, 'wait_ms', 0) - num(r, 'pump_ms', 0))),
    ('GS work on the main thread', lambda r: num(r, 'pump_ms', 0)),
    ('waiting for the game to flip', lambda r: num(r, 'flipwait_ms', 0)),
    ('presenting the frame', lambda r: num(r, 'upload_ms', 0)),
    ('drawing the window', lambda r: num(r, 'draw_ms', 0)),
    ('waiting for the GPU (frame fence)', lambda r: num(r, 'fence_ms', 0)),
    ('driver swap', lambda r: num(r, 'swap_ms', 0)),
    ('after the swap', lambda r: num(r, 'post_ms', 0)),
]


def blame(r):
    best = max(STAGES, key=lambda s: s[1](r))
    return best[0], best[1](r)


def pct(values, q):
    if not values:
        return 0.0
    v = sorted(values)
    return v[min(len(v) - 1, int(q * len(v)))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('capture')
    ap.add_argument('--hitch-ms', type=float, default=25.0)
    ap.add_argument('--max-hitches', type=int, default=40)
    ap.add_argument('--log-window', type=float, default=0.25, help='seconds of log shown around each hitch')
    args = ap.parse_args()

    files = open_capture(args.capture)
    out = sys.stdout
    if 'CRASHED.txt' in files:
        print('*** THE GAME CRASHED: ' + files['CRASHED.txt'].strip())
    print('=== machine (system.txt) ===')
    for line in files.get('system.txt', '').splitlines():
        if any(line.startswith(k) for k in ('Model:', 'Cores:', 'Clock:', 'Installed', 'Modules', '  DIMM', '  Channel', 'Adapter',
                                             '  dedicated', '  vendor', 'Renderer:', 'Version:', 'NVIDIA memory', 'AMD memory',
                                             'Windows', 'Power', 'Hardware-accelerated', 'Game Bar', 'Memory integrity', 'On:',
                                             'A disc', 'Disc image', '\\\\.\\')):
            print('  ' + line)
    if 'summary.txt' not in files:
        print('  (no summary.txt - the game did not close normally)')
    for line in files.get('log.txt', '').splitlines():
        if '[threads]' in line or 'the game renders on' in line or '[system] WARNING' in line:
            print('  log: ' + line[line.find(']') + 2:])

    frames = rows(files, 'frames.csv')
    samples = rows(files, 'samples.csv')
    threads = rows(files, 'threads.csv')
    procs = rows(files, 'processes.csv')
    log = []
    for line in files.get('log.txt', '').splitlines():
        if line.startswith('[') and ']' in line:
            try:
                log.append((float(line[1:line.index(']')]), line))
            except ValueError:
                pass

    # Each frame's second -> the sample covering it.
    by_second = {}
    for s in samples:
        by_second[int(num(s, 't_s', 0))] = s

    def sample_at(t):
        for k in (int(t) + 1, int(t), int(t) + 2):
            if k in by_second:
                return by_second[k]
        return {}

    def context(s):
        if not s:
            return '?'
        return '%s | %s%s' % (s.get('config', '?'), s.get('screen', '?'), (' / ' + s['song']) if s.get('song') else '')

    shown = [f for f in frames if f.get('skipped') == '0' and num(f, 'interval_ms') > 0]
    print('\n=== frames ===')
    if not shown:
        print('  no frames')
        return
    iv = [num(f, 'interval_ms') for f in shown]
    total_s = (num(frames[-1], 't_ms') - num(frames[0], 't_ms')) / 1000.0
    hitches = [f for f in shown if num(f, 'interval_ms') > args.hitch_ms]
    print('  %d frames over %.0f s; interval p50 %.2f p95 %.2f p99 %.2f p99.9 %.2f max %.1f ms' %
          (len(frames), total_s, pct(iv, .5), pct(iv, .95), pct(iv, .99), pct(iv, .999), max(iv)))
    print('  hitches > %.0f ms: %d (%.2f%% of frames); > 50 ms: %d; catch-up skips: %d; ticks never shown: %d; repeats: %d' %
          (args.hitch_ms, len(hitches), 100.0 * len(hitches) / len(shown), sum(1 for x in iv if x > 50),
           sum(1 for f in frames if f.get('skipped') == '1'),
           sum(max(0, int(num(f, 'dtick', 1)) - 1) for f in shown), sum(1 for f in shown if f.get('dtick') == '0')))

    # Per context.
    per = collections.OrderedDict()
    for f in shown:
        c = context(sample_at(num(f, 't_ms') / 1000.0))
        per.setdefault(c, []).append(f)
    print('\n  %-64s %7s %8s %8s %7s %7s' % ('where', 'frames', 'p99 ms', 'max ms', 'hitch', 'hitch%'))
    for c, fs in per.items():
        v = [num(f, 'interval_ms') for f in fs]
        h = sum(1 for x in v if x > args.hitch_ms)
        print('  %-64.64s %7d %8.2f %8.1f %7d %6.2f%%' % (c, len(fs), pct(v, .99), max(v), h, 100.0 * h / len(fs)))

    # What the hitches were spent on.
    causes = collections.Counter()
    cause_ms = collections.defaultdict(float)
    for f in hitches:
        name, ms = blame(f)
        causes[name] += 1
        cause_ms[name] += ms
    print('\n=== where the hitches went (the largest stage of each) ===')
    for name, n in causes.most_common():
        print('  %5d  %-45s avg %.1f ms' % (n, name, cause_ms[name] / n))
    extras = collections.Counter()
    for f in hitches:
        if num(f, 'vb_late_ms', 0) > 4:
            extras['a VBlank > 4 ms late (game thread behind)'] += 1
        if num(f, 'writebacks', 0) > 0:
            extras['GPU readback in the frame'] += 1
        if num(f, 'target_seeds', 0) > 0:
            extras['render target upload in the frame'] += 1
        if num(f, 'texdec', 0) > 40:
            extras['> 40 texture decodes'] += 1
        if num(f, 'gpu_ms', -1) > 16.7:
            extras['GPU time > 16.7 ms'] += 1
        if f.get('prev_fence_done') == '0':
            extras['previous frame still queued on the GPU'] += 1
        if num(f, 'pump_ms', 0) > 2 * max(0.1, num(f, 'gs_exec_ms', 0)) and num(f, 'pump_ms', 0) > 8:
            extras['GS pump mostly NOT executing (waiting on a lock / sync)'] += 1
    for name, n in extras.most_common():
        print('         also: %-55s %d' % (name, n))

    # The worst hitches with the second they happened in.
    print('\n=== worst hitches (frame, the second around it, the log) ===')
    for f in sorted(hitches, key=lambda f: -num(f, 'interval_ms'))[:args.max_hitches]:
        t = num(f, 't_ms') / 1000.0
        s = sample_at(t)
        name, ms = blame(f)
        print('\n  t=%.2f s  %.1f ms  %s' % (t, num(f, 'interval_ms'), context(s)))
        print('    largest: %.1f ms %s | wait %.1f pump %.1f (max %.1f, %s pumps, exec %.1f) flipwait %.1f up %.1f draw %.1f '
              'fence %.1f swap %.1f post %.1f | vb late %.1f gpu %s | draws %s prims %s texdec %s wb %s seeds %s/%s uploads %s' %
              (ms, name, num(f, 'wait_ms'), num(f, 'pump_ms'), num(f, 'pump_max_ms'), f.get('pumps'), num(f, 'gs_exec_ms'),
               num(f, 'flipwait_ms'), num(f, 'upload_ms'), num(f, 'draw_ms'), num(f, 'fence_ms'), num(f, 'swap_ms'),
               num(f, 'post_ms'), num(f, 'vb_late_ms'), f.get('gpu_ms'), f.get('draws'), f.get('prims'), f.get('texdec'),
               f.get('writebacks'), f.get('target_seeds'), f.get('seeds_in_place'), f.get('uploads')))
        if s:
            print('    that second: cpu ours %s%% (%s cores) system %s%% busiest core %s%% (%s > 90%%) dpc %s%% | clock %s%% of %s MHz '
                  '(limit %s) | gpu3d ours %s%% all %s%% | vram %s/%s MB, shared %s MB | mem free %s MB, hard faults %s | disc %s '
                  'reads max %s ms | %s' %
                  (s.get('cpu_proc_pct'), s.get('cpu_proc_cores'), s.get('cpu_sys_pct'), s.get('core_max_pct'), s.get('cores_busy90'),
                   s.get('dpc_pct'), s.get('cpu_perf_pct'), s.get('cpu_nominal_mhz'), s.get('cpu_limit_mhz'), s.get('gpu3d_ours_pct'),
                   s.get('gpu3d_all_pct'), s.get('vram_ours_mb'), s.get('vram_budget_mb'), s.get('shared_ours_mb'),
                   s.get('mem_avail_mb'), s.get('hard_faults'), s.get('disc_reads'), s.get('disc_max_ms'),
                   'AC' if s.get('ac_power') == '1' else ('BATTERY' if s.get('ac_power') == '0' else '?')))
            busy = [p for p in procs if abs(num(p, 't_s') - num(s, 't_s')) < 0.6]
            if busy:
                print('    others: ' + ', '.join('%s %s%%/gpu %s%%' % (p['process'], p['cpu_pct_of_one_core'], p['gpu3d_pct'])
                                                  for p in busy[:6]))
        near = [l for (lt, l) in log if t - 0.05 - args.log_window <= lt <= t + 0.05 and '[wd]' not in l]
        for l in near[-8:]:
            print('    | ' + l[:220])

    # F9 marks: the worst frame in the 3 s before each.
    marks = [f for f in frames if f.get('mark') == '1']
    print('\n=== F9 marks: %d ===' % len(marks))
    for m in marks:
        t = num(m, 't_ms') / 1000.0
        window = [f for f in shown if t - 3.0 <= num(f, 't_ms') / 1000.0 <= t]
        if window:
            w = max(window, key=lambda f: num(f, 'interval_ms'))
            name, ms = blame(w)
            print('  t=%.2f s (%s): worst frame in the 3 s before: %.1f ms at t=%.2f (%s, %.1f ms)' %
                  (t, context(sample_at(t)), num(w, 'interval_ms'), num(w, 't_ms') / 1000.0, name, ms))

    # Threads and other programs.
    print('\n=== our threads (% of one core) ===')
    agg = collections.defaultdict(list)
    for r in threads:
        agg[r['thread']].append(num(r, 'cpu_pct_of_one_core', 0))
    seconds = max(1, len(samples))
    for name, v in sorted(agg.items(), key=lambda kv: -sum(kv[1]))[:16]:
        print('  %-28s avg %5.1f%%  p95 %5.1f%%  max %5.1f%%' % (name, sum(v) / seconds, pct(v, .95), max(v)))
    print('\n=== other programs (busy seconds) ===')
    agg = collections.defaultdict(list)
    for r in procs:
        agg[r['process']].append((num(r, 'cpu_pct_of_one_core', 0), num(r, 'gpu3d_pct', 0)))
    for name, v in sorted(agg.items(), key=lambda kv: -sum(a + b for a, b in kv[1]))[:12]:
        print('  %-34s in %4d s: cpu avg %5.1f%% max %5.1f%% | gpu3d avg %4.1f%% max %4.1f%%' %
              (name, len(v), sum(a for a, b in v) / len(v), max(a for a, b in v), sum(b for a, b in v) / len(v), max(b for a, b in v)))

    # The machine over time.
    print('\n=== over the run ===')
    def col(k):
        return [num(s, k) for s in samples if num(s, k) >= 0]
    for key, label in (('cpu_proc_cores', 'our CPU (cores)'), ('cpu_sys_pct', 'system CPU %'), ('core_max_pct', 'busiest core %'),
                       ('dpc_pct', 'DPC %'), ('cpu_perf_pct', 'CPU clock % of nominal'), ('cpu_limit_mhz', 'CPU limit MHz'),
                       ('gpu3d_ours_pct', 'our GPU 3D %'), ('gpu3d_all_pct', 'all GPU 3D %'), ('vram_ours_mb', 'our VRAM MB'),
                       ('vram_budget_mb', 'VRAM budget MB'), ('shared_ours_mb', 'our shared GPU memory MB'),
                       ('mem_avail_mb', 'free RAM MB'), ('hard_faults', 'hard faults / s'), ('disc_max_ms', 'slowest disc read ms'),
                       ('sampler_ms', 'capture sampler ms / s')):
        v = col(key)
        if v:
            print('  %-28s min %8.1f  median %8.1f  max %8.1f' % (label, min(v), statistics.median(v), max(v)))


if __name__ == '__main__':
    main()
