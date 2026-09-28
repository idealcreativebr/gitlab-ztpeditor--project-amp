"""Tile frame dumps into one labelled contact sheet (session 19: reading menu routes quickly).

Usage: contact_sheet.py <frames dir> <out.png> [--from T] [--to T] [--every N] [--cols 4] [--width 320]
Frames are frame_<tick>.png; every Nth one in the tick range is tiled with its tick drawn on it.
"""
import os
import sys

from PIL import Image, ImageDraw


def arg(name, default):
    return type(default)(sys.argv[sys.argv.index(name) + 1]) if name in sys.argv else default


def main():
    d, out = sys.argv[1], sys.argv[2]
    lo, hi, every = arg("--from", 0), arg("--to", 10 ** 9), arg("--every", 1)
    cols, width = arg("--cols", 4), arg("--width", 320)
    frames = sorted((int(n[6:-4]), n) for n in os.listdir(d) if n.startswith("frame_") and n.endswith(".png"))
    frames = [f for f in frames if lo <= f[0] <= hi][::every]
    if not frames:
        print("no frames")
        return
    first = Image.open(os.path.join(d, frames[0][1]))
    height = first.height * width // first.width
    rows = (len(frames) + cols - 1) // cols
    sheet = Image.new("RGB", (cols * width, rows * height), (0, 0, 0))
    for i, (tick, name) in enumerate(frames):
        im = Image.open(os.path.join(d, name)).convert("RGB").resize((width, height))
        ImageDraw.Draw(im).rectangle((0, 0, 70, 16), fill=(0, 0, 0))
        ImageDraw.Draw(im).text((3, 2), str(tick), fill=(255, 255, 0))
        sheet.paste(im, ((i % cols) * width, (i // cols) * height))
    sheet.save(out)
    print(f"{len(frames)} frames -> {out}")


if __name__ == "__main__":
    main()
