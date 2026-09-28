import struct, sys, zstandard
from collections import Counter
path = sys.argv[1]
raw = open(path,'rb').read()
if path.endswith('.zst'):
    raw = zstandard.ZstdDecompressor().decompress(raw, max_output_size=512*1024*1024)
state_offset = struct.unpack_from('<I', raw, 4)[0]
base = 8
hdr = struct.unpack_from('<9I', raw, base)
state_size = hdr[1]
pos = base + state_offset + state_size + 8192
frames=[]; cur=Counter(); curp=Counter()
while pos < len(raw):
    kind = raw[pos]; pos += 1
    if kind == 0:
        pid = raw[pos]; size = struct.unpack_from('<I', raw, pos+1)[0]; pos += 5
        pos += size
        cur[pid]+=size; curp[pid]+=1
    elif kind == 1:
        pos += 1; frames.append((cur,curp)); cur=Counter(); curp=Counter()
    elif kind == 2: pos += 4
    elif kind == 3: pos += 8192
    else: break
for i,(c,p) in enumerate(frames):
    print(f"frame {i}: " + "  ".join(f"pathid{k}={p[k]}pkts/{c[k]}B" for k in sorted(set(list(c)+list(p)))))
