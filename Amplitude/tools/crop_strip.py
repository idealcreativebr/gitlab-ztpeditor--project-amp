import sys
from PIL import Image

# crop.py out.png box(x0,y0,x1,y1) scale in1.png [in2.png ...] -> side by side
out = sys.argv[1]
x0, y0, x1, y1 = map(int, sys.argv[2].split(','))
scale = int(sys.argv[3])
tiles = [Image.open(p).convert('RGB').crop((x0, y0, x1, y1)).resize(((x1 - x0) * scale, (y1 - y0) * scale), Image.NEAREST)
         for p in sys.argv[4:]]
w = sum(t.width for t in tiles) + 4 * (len(tiles) - 1)
h = max(t.height for t in tiles)
canvas = Image.new('RGB', (w, h), (255, 255, 255))
x = 0
for t in tiles:
    canvas.paste(t, (x, 0))
    x += t.width + 4
canvas.save(out)
