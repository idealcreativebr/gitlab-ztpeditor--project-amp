"""The port's app icon (session 22): an original design - a dark tile with three glowing lanes
converging to a horizon and a gem on the middle one - not the game's logo.
Usage: make_icon.py <out.ico> [<preview.png>]"""
import math
import sys

from PIL import Image, ImageDraw, ImageFilter

S = 1024  # drawn large, scaled down per icon size


def tile():
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    r = S // 5
    # background: deep blue-violet vertical gradient on a rounded square
    bg = Image.new('RGBA', (S, S))
    bd = ImageDraw.Draw(bg)
    for y in range(S):
        t = y / S
        c = (int(18 + 30 * t), int(10 + 8 * t), int(48 + 40 * t), 255)
        bd.line([(0, y), (S, y)], fill=c)
    mask = Image.new('L', (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, S - 1, S - 1], radius=r, fill=255)
    img.paste(bg, (0, 0), mask)

    # three lanes converging to a vanishing point near the top
    glow = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    vx, vy = S / 2, S * 0.22
    colors = [(255, 70, 190), (60, 230, 255), (255, 200, 60)]
    bottoms = [S * 0.16, S * 0.5, S * 0.84]
    for x, c in zip(bottoms, colors):
        w = S * 0.11
        poly = [(vx - 4, vy), (vx + 4, vy), (x + w / 2, S * 0.98), (x - w / 2, S * 0.98)]
        gd.polygon(poly, fill=c + (170,))
    glow = glow.filter(ImageFilter.GaussianBlur(S * 0.02))
    img.alpha_composite(Image.composite(glow, Image.new('RGBA', (S, S)), mask))
    lanes = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    ld = ImageDraw.Draw(lanes)
    for x, c in zip(bottoms, colors):
        w = S * 0.05
        ld.polygon([(vx - 2, vy), (vx + 2, vy), (x + w / 2, S * 0.98), (x - w / 2, S * 0.98)], fill=c + (255,))
    img.alpha_composite(Image.composite(lanes, Image.new('RGBA', (S, S)), mask))

    # horizon glow and a gem on the middle lane
    h = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    hd = ImageDraw.Draw(h)
    hd.ellipse([vx - S * 0.18, vy - S * 0.05, vx + S * 0.18, vy + S * 0.05], fill=(255, 255, 255, 200))
    h = h.filter(ImageFilter.GaussianBlur(S * 0.03))
    img.alpha_composite(h)
    gx, gy, gr = S * 0.5, S * 0.66, S * 0.085
    gem = [(gx, gy - gr), (gx + gr, gy), (gx, gy + gr), (gx - gr, gy)]
    g2 = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(g2).polygon(gem, fill=(120, 255, 255, 255))
    g2b = g2.filter(ImageFilter.GaussianBlur(S * 0.025))
    img.alpha_composite(g2b)
    img.alpha_composite(g2)
    ImageDraw.Draw(img).polygon([(gx, gy - gr * 0.55), (gx + gr * 0.55, gy), (gx, gy + gr * 0.55), (gx - gr * 0.55, gy)],
                                fill=(255, 255, 255, 235))
    return img


def main():
    img = tile()
    sizes = [(256, 256), (128, 128), (64, 64), (48, 48), (32, 32), (24, 24), (16, 16)]
    img.save(sys.argv[1], format='ICO', sizes=sizes)
    if len(sys.argv) > 2:
        img.resize((256, 256), Image.LANCZOS).save(sys.argv[2])
    print('wrote', sys.argv[1])


if __name__ == '__main__':
    main()
