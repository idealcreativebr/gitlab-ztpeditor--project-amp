"""Summarise [present] repeat/skip windows of a run log (session 19, pacing work).

Usage: present_summary.py <log> [label] [--skip N]
Song windows are the ones whose preceding [gpu] line shows stage texture streaming (xfer > 5000),
which marks a song stage in Amplitude. "bad" = a window with more than 4 repeats + skips.
"""
import re
import sys


def main():
    path = sys.argv[1]
    label = sys.argv[2] if len(sys.argv) > 2 and not sys.argv[2].startswith('--') else path
    skip = int(sys.argv[sys.argv.index('--skip') + 1]) if '--skip' in sys.argv else 40
    rows, xfer = [], 0
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.match(r'\[gpu\] .*?xfer=(\d+)', line)
        if m:
            xfer = int(m.group(1))
        m = re.match(r'\[present\] (\d+) presents: new=(\d+) repeat=(\d+) skip=(\d+)', line)
        if m:
            rows.append((int(m.group(3)), int(m.group(4)), xfer))
    tail = rows[skip:]
    song = [r for r in tail if r[2] > 5000]

    def agg(rs):
        return (sum(r[0] for r in rs), sum(r[1] for r in rs), sum(1 for r in rs if r[0] + r[1] > 4))

    print(f'{label}: windows {len(tail)} rep/skip/bad {agg(tail)} | song windows {len(song)} rep/skip/bad {agg(song)}')
    print('   ' + ' '.join(f'{r[0]}/{r[1]}' for r in tail))


if __name__ == '__main__':
    main()
