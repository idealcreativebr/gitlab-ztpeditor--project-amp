"""Session 22: the license texts that ship with Project Amp, from the sources the build used.

Writes into release/licenses/ (next to this script):
  raylib-bundled-libraries.txt  - the licenses of the libraries raylib compiles in (from their headers)
  nv-codec-headers-LICENSE.txt  - FFmpeg's NVIDIA codec loader headers (MIT)
  SDL2-hidapi-LICENSE-bsd.txt   - SDL's HIDAPI (BSD option)
The other files in licenses/ were fetched once at the shipped versions (see THIRD_PARTY_NOTICES.txt)
or copied from the build's dependency folders; rerun this after updating raylib, SDL or FFmpeg.
"""
import os
import re
import shutil

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "licenses")
DEPS = r"G:\Coding\PS2Recomp\out\build\_deps"
EXT = os.path.join(DEPS, "raylib-src", "src", "external")
FFMPEG = r"G:\Coding\PS2Recomp\out\build\ThirdParty\ffmpeg-prefix\src\ffmpeg_external"


def lines(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


def strip_comment(block):
    out = []
    for line in block:
        line = re.sub(r"^\s*(/\*+|\*+/|\*|//)\s?", "", line.rstrip())
        out.append(line.rstrip("*/ ").rstrip())
    while out and not out[0].strip():
        out.pop(0)
    while out and not out[-1].strip():
        out.pop()
    return "\n".join(out)


def between(path, start_pattern, end_pattern, include_end=True, first=True):
    """The block from the line matching start_pattern to the next line matching end_pattern."""
    ls = lines(path)
    starts = [i for i, l in enumerate(ls) if re.search(start_pattern, l)]
    if not starts:
        raise SystemExit(f"{path}: no '{start_pattern}'")
    s = starts[0] if first else starts[-1]
    for e in range(s + 1, len(ls)):
        if re.search(end_pattern, ls[e]):
            return strip_comment(ls[s:e + 1] if include_end else ls[s:e])
    raise SystemExit(f"{path}: no end '{end_pattern}' after line {s}")


MIT_END = r"SOFTWARE\.\s*$"  # the MIT text's last word

sections = []


def add(title, license_name, text):
    sections.append(f"{title}\n{'-' * len(title)}\nLicense: {license_name}\n\n{text.strip()}\n")


# MIT-licensed parts: their notices verbatim.
add("cgltf (glTF loader)", "MIT", between(os.path.join(EXT, "cgltf.h"), r"cgltf is distributed under MIT license", MIT_END))
add("par_shapes (mesh generation)", "MIT", between(os.path.join(EXT, "par_shapes.h"), r"Copyright \(c\) 2019 Philip Rideout", MIT_END))
add("tinyobj_loader_c (OBJ loader)", "MIT", between(os.path.join(EXT, "tinyobj_loader_c.h"), r"The MIT License", MIT_END))
add("vox_loader (MagicaVoxel loader)", "MIT", between(os.path.join(EXT, "vox_loader.h"), r"The MIT License", MIT_END))
add("m3d (Model 3D loader)", "MIT", between(os.path.join(EXT, "m3d.h"), r"Copyright \(C\) 20\d\d bzt", MIT_END))
add("sinfl / sdefl (DEFLATE)", "MIT (or public domain)", between(os.path.join(EXT, "sinfl.h"), r"ALTERNATIVE A - MIT License", MIT_END))
MIT_TEXT = between(os.path.join(EXT, "sinfl.h"), r"Permission is hereby granted", MIT_END)
for name, header in (("qoi (image format)", "qoi.h"), ("qoa (audio format)", "qoa.h")):
    copyright_line = next(l for l in lines(os.path.join(EXT, header)) if l.startswith("Copyright"))
    add(name, "MIT", copyright_line + "\n\n" + MIT_TEXT)

# Public domain / no-notice licenses: credited.
add("Public domain and no-attribution parts", "public domain, MIT-0, CC0, WTFPL (no notice required)", "\n".join([
    "stb_image, stb_image_write, stb_image_resize2, stb_perlin, stb_rect_pack, stb_truetype, stb_vorbis",
    "  - Sean Barrett and contributors, public domain (or MIT). http://nothings.org/stb",
    "miniaudio, dr_wav, dr_mp3, dr_flac - David Reid, public domain or MIT-0. https://miniaud.io",
    "msf_gif - Miles Fogle, public domain (or MIT).",
    "jar_mod - Joshua Reisenauer, public domain (CC0). jar_xm - based on libxm by Romain Dalmaso, WTFPL.",
    "glad (OpenGL loader, generated) - David Herberth, generated code is public domain.",
    "rl_gputex, rprand - Ramon Santamaria (raylib), zlib/libpng license (see raylib-LICENSE.txt).",
]))

with open(os.path.join(OUT, "raylib-bundled-libraries.txt"), "w", encoding="utf-8", newline="\r\n") as f:
    f.write("Libraries compiled into Project Amp as part of raylib 5.5 (see raylib-LICENSE.txt for raylib\n"
            "itself and GLFW-LICENSE.txt for GLFW 3.4). Their license notices, from their source files:\n\n")
    f.write("\n\n".join(sections))

nv = lines(os.path.join(FFMPEG, "include", "ffnvcodec", "dynlink_loader.h"))
end = next(i for i, l in enumerate(nv) if "*/" in l)
with open(os.path.join(OUT, "nv-codec-headers-LICENSE.txt"), "w", encoding="utf-8", newline="\r\n") as f:
    f.write("nv-codec-headers (FFmpeg's loader for NVIDIA's decoder/encoder, compiled into avcodec-61.dll)\n\n")
    f.write(strip_comment(nv[: end + 1]) + "\n")

shutil.copyfile(os.path.join(DEPS, "sdl2-src", "src", "hidapi", "LICENSE-bsd.txt"),
                os.path.join(OUT, "SDL2-hidapi-LICENSE-bsd.txt"))
print("licenses written:", sorted(os.listdir(OUT)))
