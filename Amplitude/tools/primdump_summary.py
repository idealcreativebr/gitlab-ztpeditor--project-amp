import re, sys, collections

path = sys.argv[1]
by = collections.Counter()
area = collections.Counter()
for line in open(path, encoding='utf-8', errors='replace'):
    m = re.search(r'cov=(\d+).*?type=(\d+) n=(\d+) tme=(\d).*?fbp=(\d+) fbw=(\d+) fpsm=(0x[0-9A-F]+) tbp0=(\d+).*?prog=(0x[0-9A-F]+) rout=(0x[0-9A-F]+) src=(\d+)', line)
    if not m:
        continue
    cov, typ, n, tme, fbp, fbw, fpsm, tbp0, prog, rout, src = m.groups()
    key = (fbp, fbw, fpsm, prog, rout, src, typ, tme)
    by[key] += 1
    area[key] += int(cov)
print('fbp fbw fpsm prog rout src type tme : count coverage')
for key, c in sorted(by.items(), key=lambda kv: (int(kv[0][0]), -kv[1])):
    print(' '.join(key), ':', c, area[key])
