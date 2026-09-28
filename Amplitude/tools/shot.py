import struct, sys, zstandard
from PIL import Image
path = sys.argv[1]
raw = open(path,'rb').read()
if path.endswith('.zst'):
    raw = zstandard.ZstdDecompressor().decompress(raw, max_output_size=512*1024*1024)
state_offset = struct.unpack_from('<I', raw, 4)[0]
base = 8
(sv, ss, so, sz, crc, sw, sh, shot_off, shot_size) = struct.unpack_from('<9I', raw, base)
print('shot', sw, sh, shot_off, shot_size)
data = raw[base+shot_off: base+shot_off+shot_size*4 if shot_size < sw*sh else base+shot_off+shot_size]
# shot_size is in 32-bit words typically
px = raw[base+shot_off: base+shot_off+sw*sh*4]
img = Image.frombytes('RGBA', (sw,sh), px)
out = sys.argv[2]
img.convert('RGB').save(out)
print('wrote', out)
