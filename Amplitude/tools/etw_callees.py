#!/usr/bin/env python3
"""Callees and callers of functions in an `xperf -a stack -butterfly` report (etw_profile.ps1).

    python etw_callees.py <name.stacks.html> <regex> [--min N]

For every function whose name matches <regex>: its inclusive hits, its callees (-->) and callers
(<--) with their hits - e.g. which of our functions the anonymous ntdll/driver time sits under.
"""
import argparse
import html
import re


def blocks(text):
    start = text.find("id='TblSN'")
    end = text.find("id='TblSE'")
    section = text[start:end if end > start else len(text)]
    for body in re.findall(r'<tbody>(.*?)</tbody>', section, re.S):
        rows = re.findall(r"<tr(?: class='(\w+)')?>(.*?)(?=<tr|$)", body, re.S)
        parsed = []
        for cls, row in rows:
            cells = [html.unescape(re.sub(r'<[^>]+>', '', c)).strip() for c in re.findall(r'<td[^>]*>(.*?)</td>', row, re.S)]
            if cells:
                parsed.append((cls or '', cells))
        if parsed:
            yield parsed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('report')
    ap.add_argument('pattern')
    ap.add_argument('--min', type=int, default=50)
    args = ap.parse_args()
    text = open(args.report, encoding='utf-8', errors='replace').read()
    pat = re.compile(args.pattern)
    for b in blocks(text):
        head = b[0][1]
        if not pat.search(head[0]):
            continue
        try:
            incl = int(head[1])
        except (IndexError, ValueError):
            continue
        if incl < args.min:
            continue
        print('%s  incl %d' % (head[0], incl))
        for cls, cells in b[1:]:
            try:
                n = int(cells[1])
            except (IndexError, ValueError):
                continue
            if n >= args.min:
                print('    %-4s %7d  %s' % ('->' if cls == 'fd' else ('<-' if cls == 'fu' else '  '), n,
                                          cells[0].replace('\xa0', ' ').strip()))


if __name__ == '__main__':
    main()
