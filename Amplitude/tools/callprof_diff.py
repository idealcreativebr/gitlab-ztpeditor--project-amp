"""Diff two [call-profile] windows of a run log.

`PS2X_CALL_PROFILE=<seconds>` prints one block per window: `[call-profile] <count> target=0x.. from=0x..`.
Given a log and two window indices (0-based, as they appear), prints the call sites that only the
second window has, and the ones whose count grew the most - which is what a state the game is stuck
in looks like next to a state it passed through.
"""
import re
import sys
from collections import Counter

path = sys.argv[1]
a_index = int(sys.argv[2])
b_index = int(sys.argv[3])
top = int(sys.argv[4]) if len(sys.argv) > 4 else 30

line_re = re.compile(r"\[call-profile\]\s+(\d+) target=0x([0-9a-f]+) from=0x([0-9a-f]+)")
windows = []
current = None
prev_was_profile = False
for line in open(path, encoding='utf-8', errors='ignore'):
    m = line_re.search(line)
    if m:
        if not prev_was_profile:
            current = Counter()
            windows.append(current)
        current[(m.group(2), m.group(3))] += int(m.group(1))
        prev_was_profile = True
    else:
        prev_was_profile = False

print(f"{path}: {len(windows)} call-profile windows")
if not windows:
    raise SystemExit
a_index = min(a_index, len(windows) - 1)
b_index = min(b_index, len(windows) - 1)
a, b = windows[a_index], windows[b_index]
print(f"comparing window {a_index} ({sum(a.values())} calls) with window {b_index} ({sum(b.values())} calls)")

only_b = [(k, v) for k, v in b.items() if k not in a]
only_b.sort(key=lambda kv: -kv[1])
print(f"\nonly in window {b_index} ({len(only_b)} call sites):")
for (target, frm), n in only_b[:top]:
    print(f"  {n:6d} target=0x{target} from=0x{frm}")

grew = [(k, b[k] - a.get(k, 0)) for k in b if k in a]
grew.sort(key=lambda kv: -kv[1])
print(f"\nlargest increases:")
for (target, frm), n in grew[:top]:
    if n <= 0:
        break
    print(f"  +{n:6d} target=0x{target} from=0x{frm}  ({a[(target, frm)]} -> {b[(target, frm)]})")

targets_b = Counter()
for (target, _frm), n in b.items():
    targets_b[target] += n
print(f"\nbusiest targets in window {b_index}:")
for target, n in targets_b.most_common(top):
    print(f"  {n:6d} 0x{target}")
