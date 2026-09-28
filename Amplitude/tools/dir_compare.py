"""Byte-compare two directories of generated code (session 19; the bash `cmp` loop once lied).

Usage: dir_compare.py <a> <b> [--names]
Prints counts of identical / different / only-in-a / only-in-b, and with --names the file names
of every non-identical entry (compared by content; CRLF is NOT normalised).
"""
import os
import sys


def listing(d):
    return {n for n in os.listdir(d) if os.path.isfile(os.path.join(d, n))}


def main():
    a, b = sys.argv[1], sys.argv[2]
    names = "--names" in sys.argv
    la, lb = listing(a), listing(b)
    same, diff = [], []
    for n in sorted(la & lb):
        with open(os.path.join(a, n), "rb") as fa, open(os.path.join(b, n), "rb") as fb:
            (same if fa.read() == fb.read() else diff).append(n)
    only_a, only_b = sorted(la - lb), sorted(lb - la)
    print(f"{a} vs {b}: identical {len(same)}, different {len(diff)}, only in a {len(only_a)}, only in b {len(only_b)}")
    if names:
        for n in diff:
            print("  DIFF  ", n)
        for n in only_a:
            print("  ONLY-A", n)
        for n in only_b:
            print("  ONLY-B", n)


if __name__ == "__main__":
    main()
