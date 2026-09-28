#!/usr/bin/env python3
"""Export every sound in Amplitude (USA, SCUS_972.58) as WAV files (session 24).

    python export_audio.py [--disc DIR] [--out DIR] [--only a,b,...]

--disc  the game disc's files (the ISO extracted: SYSTEM.CNF, AUDIO\\, GEN\\MAIN.ARK, AMP.PSS)
--out   where the export goes (created)
--only  songs,previews,clips,training,sfx,samples,midi,movie (default: all)

What the disc holds, and how it is read:
* AUDIO\\*.STR - the jukebox ("redbook") version of each song: the full master mix, 16-bit PCM,
  48 kHz stereo, stored as the SPU2's AutoDMA input takes it: 256 left samples, 256 right, ...
* GEN\\MAIN.ARK (Harmonix's archive; tools/arkutil.py):
  - audio/*.str            song-select previews        } the same PCM layout as above
  - songs/<song>/*.str     menu clips ("metaclips")    }
  - songs/tut0..2/*.str    the training narration      } (mono ones are written mono)
  - soundfx/*.str          unlock / decrypt sounds     }
  - *.bnk + *.nse          sample banks: SPU2 ADPCM slices (tools/bnk.py). Each bank names the
                           WAV every sample was made from on Harmonix's server (SAFN), so the
                           slices are written back under those names and folders. Left / right
                           halves of a stereo slice are also joined into "... (stereo).wav".
                           A song's banks are its SECTIONS (the MIDI's BANK track swaps them);
                           each holds that section's phrases for every instrument.
  - *.mid                  the charts / sequences (copied as they are)
  - gen/english_songs.txt.bin (titles), gen/freq2_config.txt.bin (the training scripts: which
    clip plays when) - Harmonix DataArrays, read below.
* AMP.PSS - the intro movie; its sound is the same 48 kHz PCM in the MPEG's private stream 1.

ADPCM decoding uses ps2adpcm.dll (ps2adpcm.c, beside this file) - the runtime's own decoder.
"""
import argparse
import csv
import ctypes
import hashlib
import os
import re
import struct
import sys
import time
import wave

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import arkutil  # noqa: E402
import bnk  # noqa: E402

DEFAULT_DISC = os.path.join(os.path.dirname(HERE), "disc")
DEFAULT_OUT = os.path.join(os.path.dirname(HERE), "Amplitude Audio Export")
RATE = 48000


# ---- small helpers -----------------------------------------------------------------------------

def clean(text):
    """A file / folder name Windows accepts."""
    text = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "", text).strip().rstrip(".")
    return text or "_"


def text_of(s):
    """DataArray strings are Windows-1252."""
    try:
        return s.encode("latin1").decode("cp1252")
    except UnicodeError:
        return s


def write_wav(path, pcm, rate):
    """pcm: int16 array, shape (n,) mono or (n, 2) stereo."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    channels = 1 if pcm.ndim == 1 else pcm.shape[1]
    with wave.open(path, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(2)
        w.setframerate(int(rate))
        w.writeframes(np.ascontiguousarray(pcm, dtype="<i2").tobytes())


def adma_pcm(blob):
    """SPU2 AutoDMA layout (256 left, 256 right, ...) -> (n, 2) int16."""
    usable = len(blob) // 1024 * 1024
    units = np.frombuffer(blob[:usable], dtype="<i2").reshape(-1, 2, 256)
    return np.stack([units[:, 0, :].reshape(-1), units[:, 1, :].reshape(-1)], axis=1)


def trim(pcm, leading):
    """Drop exact digital silence at the end (sector padding), and at the start if asked."""
    nz = np.flatnonzero(pcm.reshape(len(pcm), -1).any(axis=1))
    if len(nz) == 0:
        return pcm[:0]
    return pcm[(nz[0] if leading else 0):nz[-1] + 1]


def to_mono_if_same(pcm):
    """The narration is mono, stored twice - left and right differ by at most 1 LSB (rounding in
    Harmonix's encoder). Such a file is written mono (the channels' average)."""
    if pcm.ndim == 2 and len(pcm):
        wide = pcm.astype(np.int32)
        if np.abs(wide[:, 0] - wide[:, 1]).max() <= 1:
            return ((wide[:, 0] + wide[:, 1]) >> 1).astype(np.int16)
    return pcm


# ---- Harmonix DataArray (.txt.bin / .ui.bin; format in AMPLITUDE_RECOMP.md 4 #206) ----------------

class _Reader:
    def __init__(self, data, pos):
        self.d, self.p = data, pos

    def u16(self):
        v = struct.unpack_from("<H", self.d, self.p)[0]
        self.p += 2
        return v

    def u32(self):
        v = struct.unpack_from("<I", self.d, self.p)[0]
        self.p += 4
        return v


def _array(r):
    count = r.u16()
    r.u32()  # line
    r.u32()  # source file index
    bits = 0
    for w in range((count + 15) // 16):
        bits |= r.u32() << (32 * w)
    out = []
    for i in range(count):
        t = (bits >> (2 * i)) & 3
        if t == 0:
            out.append(struct.unpack("<i", struct.pack("<I", r.u32()))[0])
        elif t == 1:
            n = r.u32()
            out.append(r.d[r.p:r.p + n].decode("latin1"))
            r.p += n
        elif t == 2:
            out.append(struct.unpack_from("<f", r.d, r.p)[0])
            r.p += 4
        else:
            out.append(_array(r))
    return out


def data_array(blob):
    r = _Reader(blob, 1)
    for _ in range(r.u32()):  # the source files' names
        length = r.u32()
        r.p += length
    return _array(r)


def child(node, key):
    for n in node:
        if isinstance(n, list) and n and n[0] == key:
            return n
    return None


README = """AMPLITUDE - AUDIO EXPORT
========================
Everything here was read straight from the game disc (Amplitude, USA, SCUS-97258) - nothing was
recorded or mixed, so there are no other sounds on top.

01 Full Songs          Every song's jukebox version: the full master mix, 48 kHz stereo.
                       The best quality audio in the game.
02 Song Previews       The short loops the song select screen plays.
03 Song Clips          The longer clips the menus play (Harmonix called them "metaclips").
04 Training Voice      The narrator of Basic, Advanced and Remix Training, 48 kHz mono,
                       numbered in the order each program plays them.
                       "(reaction - ...)" lines play only when you pass, miss, wait, mash...
                       "extra - ..." files are on the disc but not in the program's script
                       (alternate or unused takes).
05 Sound Effects       Menu, gameplay, power-up, crowd and unlock sounds, by the bank they
                       come from.
06 Instrument Samples  The recorded slices the playable songs are built from, under Harmonix's
                       own folder and file names (FreQ2_Game Levels\\<artist>\\wavslices\\...).
                       Each song's parts - drums, bass, guitar, vocals, synth - are in their own
                       folders: isolated instruments, in phrase-length slices. "(stereo)" files
                       are a slice's left and right halves joined. Sample rates are the PS2's
                       (11-44 kHz).
07 MIDI                The note charts and sequences.
08 Intro Movie         The intro movie's soundtrack, 48 kHz stereo.
index.csv              Every file with its length, sample rate, channels and source.

The licensed songs belong to their artists and labels; a public video that uses them may be
claimed or muted by the platform. The narration, effects and Harmonix's own music belong to
Sony / Harmonix.

Made with Project Amp's export_audio.py.
"""


def write_readme(out):
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "README.txt"), "w", encoding="utf-8", newline="\r\n") as f:
        f.write(README)


# ---- the export --------------------------------------------------------------------------------

class Exporter:
    def __init__(self, disc, out, only):
        self.disc, self.out, self.only = disc, out, only
        self.rows = []
        self.adpcm = ctypes.CDLL(os.path.join(HERE, "ps2adpcm.dll"))
        self.adpcm.ps2adpcm_decode.restype = ctypes.c_int
        self.arkf = open(os.path.join(disc, "GEN", "MAIN.ARK"), "rb")
        self.ark = arkutil.Src(self.arkf, 0)
        self.index = arkutil.ark_index(self.ark)
        self.lower = {k.lower(): k for k in self.index}
        self.songs = self.load_titles()

    def want(self, what):
        return self.only is None or what in self.only

    def read(self, name):
        off, size = self.index[name]
        return self.ark.read_at(off, size)

    def note(self, category, path, pcm, rate, source):
        channels = 1 if pcm.ndim == 1 else pcm.shape[1]
        self.rows.append([category, os.path.relpath(path, self.out), "%.2f" % (len(pcm) / float(rate)), rate,
                          channels, source])

    # Song folder -> "Artist - Title" (gen/english_songs.txt.bin).
    def load_titles(self):
        strings = {}
        for node in data_array(self.read("gen/english_songs.txt.bin")):
            if isinstance(node, list) and len(node) >= 2 and isinstance(node[1], str):
                strings[node[0]] = text_of(node[1])
        songs = {}
        for name in self.index:
            parts = name.split("/")
            if len(parts) == 3 and parts[0] == "songs":
                key = parts[1].upper()
                title = strings.get(key + "_TITLE", parts[1])
                artist = strings.get(key + "_ARTIST_SHORT") or strings.get(key + "_ARTIST", "")
                both = artist and artist.lower() != title.lower()
                songs[parts[1]] = clean(("%s - %s" % (artist, title)) if both else title)
        return songs

    def song_for_8(self, stem8):
        for folder in self.songs:
            if folder.upper()[:8] == stem8.upper():
                return folder
        return None

    # -- 1. full songs --------------------------------------------------------------------------
    def full_songs(self):
        folder = os.path.join(self.disc, "AUDIO")
        for fn in sorted(os.listdir(folder)):
            if not fn.upper().endswith(".STR"):
                continue
            song = self.song_for_8(os.path.splitext(fn)[0])
            name = self.songs.get(song, os.path.splitext(fn)[0])
            with open(os.path.join(folder, fn), "rb") as f:
                pcm = trim(adma_pcm(f.read()), leading=False)
            path = os.path.join(self.out, "01 Full Songs", name + ".wav")
            write_wav(path, pcm, RATE)
            self.note("full song", path, pcm, RATE, "AUDIO/" + fn)
            print("  %s (%.0f s)" % (name, len(pcm) / RATE))

    # -- 2/3. ARK streams: previews and song clips ------------------------------------------------
    def ark_streams(self):
        for name in sorted(self.index):
            low = name.lower()
            if not low.endswith(".str"):
                continue
            parts = low.split("/")
            if parts[0] == "audio" and self.want("previews"):
                song = self.song_for_8(os.path.splitext(parts[1])[0])
                title = self.songs.get(song, os.path.splitext(parts[1])[0])
                self.stream(name, os.path.join("02 Song Previews", title + " (preview).wav"), "preview", False)
            elif parts[0] == "songs" and (not parts[1].startswith("tut") or parts[2].endswith("_metaclip.str")) \
                    and self.want("clips"):
                title = self.songs.get(parts[1], parts[1])
                stem = os.path.splitext(parts[2])[0]
                what = "menu clip" if stem.endswith("_metaclip") else stem
                self.stream(name, os.path.join("03 Song Clips", "%s (%s).wav" % (title, what)), "song clip", False)
            elif parts[0] == "soundfx" and self.want("sfx"):
                self.stream(name, os.path.join("05 Sound Effects", "Unlock and decrypt", os.path.splitext(parts[1])[0] + ".wav"),
                            "sound effect", True)

    def stream(self, name, rel, category, leading):
        pcm = to_mono_if_same(trim(adma_pcm(self.read(name)), leading))
        if len(pcm) == 0:
            self.rows.append([category, "(silent - not written)", "0", RATE, 0, name])
            return
        path = os.path.join(self.out, rel)
        write_wav(path, pcm, RATE)
        self.note(category, path, pcm, RATE, "MAIN.ARK/" + name)

    # -- 4. training narration, in the order the programs play it ---------------------------------
    def training(self):
        config = data_array(self.read("gen/freq2_config.txt.bin"))
        tutorials = child(child(child(config, "db"), "songs"), "Tutorial")
        labels = {"pass": "reaction - passed", "miss": "reaction - missed", "delay": "reaction - waiting",
                  "button_mash": "reaction - button mashing", "hit": "reaction - hit",
                  "active_miss": "reaction - missed a note", "idle": "reaction - idle", "idle2": "reaction - idle 2"}
        for n in range(3):
            key = "TUT%d" % n
            folder = "songs/tut%d/" % n
            program = self.songs.get("tut%d" % n, key).split(" - ")[-1]
            order = []

            def walk(nodes, label):
                for node in nodes:
                    if not isinstance(node, list) or not node:
                        continue
                    if node[0] == "stream" and len(node) > 1 and isinstance(node[1], str):
                        clip = node[1].lower()
                        if clip not in [c for c, _ in order]:
                            order.append((clip, label))
                    elif node[0] == "wait_interactive":
                        for branch in node[1:]:
                            if isinstance(branch, list) and branch and isinstance(branch[0], str):
                                walk(branch[1:], labels.get(branch[0], "reaction - " + branch[0]))
                    else:
                        walk(node[1:], label)

            script = child(child(tutorials, key) or [], "script") or []
            walk(script[1:], "")
            done = set()
            for i, (clip, label) in enumerate(order, 1):
                ark = self.lower.get(folder + clip)
                if ark is None:
                    continue
                stem = os.path.splitext(os.path.basename(ark))[0].upper()
                rel = os.path.join("04 Training Voice", program, "%02d - %s%s.wav" % (i, stem, (" (%s)" % label) if label else ""))
                self.stream(ark, rel, "training voice", True)
                done.add(ark)
            for ark in sorted(k for k in self.index if k.lower().startswith(folder) and k.lower().endswith(".str")):
                if ark in done or ark.lower().endswith("_metaclip.str"):
                    continue
                stem = os.path.splitext(os.path.basename(ark))[0].upper()
                self.stream(ark, os.path.join("04 Training Voice", program, "extra - %s.wav" % stem),
                            "training voice (not in the script: alternate / unused take)", True)
            print("  %s: %d clips in order" % (program, len(order)))

    # -- 5/6. sample banks -----------------------------------------------------------------------
    def decode(self, nse, offset, buf):
        loop, looped = ctypes.c_int(), ctypes.c_int()
        n = self.adpcm.ps2adpcm_decode(nse, len(nse), offset, buf, len(buf), ctypes.byref(loop), ctypes.byref(looped))
        return np.frombuffer(buf, dtype=np.int16, count=n).copy(), loop.value, looped.value

    def known_rates(self):
        """A few samples carry no rate (0) in one bank; the same source file usually has one in
        another. Source path (lower case) -> rate."""
        rates = {}
        for name in self.index:
            if name.lower().endswith(".bnk"):
                chunks, _ = bnk.parse_chunks(self.read(name))
                files = bnk.parse_names(chunks.get("SAFN", b""))
                for i, s in enumerate(bnk.parse_samples(chunks.get("SAMP", b""))):
                    if s["sampleRate"] and i < len(files):
                        rates.setdefault(files[i].lower(), s["sampleRate"])
        return rates

    def banks(self):
        written = {}  # output path (lower) -> PCM hash
        stereo = 0
        count = 0
        known = self.known_rates()
        for name in sorted(self.index):
            if not name.lower().endswith(".bnk"):
                continue
            is_sfx = name.lower().startswith("soundfx/")
            if (is_sfx and not self.want("sfx")) or (not is_sfx and not self.want("samples")):
                continue
            nse_name = self.lower.get(os.path.splitext(name)[0].lower() + ".nse")
            if nse_name is None:
                continue
            chunks, _ = bnk.parse_chunks(self.read(name))
            nse = self.read(nse_name)
            samples = bnk.parse_samples(chunks.get("SAMP", b""))
            names = bnk.parse_names(chunks.get("SANM", b""))
            files = bnk.parse_names(chunks.get("SAFN", b""))
            bank_name = (bnk.parse_names(chunks.get("BKNM", b"")) or [os.path.basename(name)])[0]
            decoded = {}  # sample name -> (pcm, rate, output path)
            buf = (ctypes.c_int16 * (len(nse) // 16 * 28 + 28))()
            bank_rates = [s["sampleRate"] for s in samples if s["sampleRate"]]
            usual = max(set(bank_rates), key=bank_rates.count) if bank_rates else 22050
            for i, s in enumerate(samples):
                label = text_of(names[i]) if i < len(names) else "sample %03d" % i
                if s["offset"] >= len(nse):
                    continue
                pcm, loop, looped = self.decode(nse, s["offset"], buf)
                pcm = trim(pcm, leading=False)
                if len(pcm) == 0:
                    continue
                rate = s["sampleRate"]
                rate_note = ""
                if not rate:
                    rate = known.get(files[i].lower()) if i < len(files) else None
                    rate_note = " (no rate in this bank: taken from the same file in another)"
                    if not rate:
                        rate = usual
                        rate_note = " (no rate in this bank: the bank's usual %d Hz assumed)" % usual
                if is_sfx:
                    rel = os.path.join("05 Sound Effects", clean(text_of(bank_name)), clean(label) + ".wav")
                else:
                    src = text_of(files[i]) if i < len(files) else ""
                    parts = [p for p in re.split(r"[\\/]", src) if p][2:] if src else []
                    if parts:
                        parts[-1] = os.path.splitext(parts[-1])[0] + ".wav"
                        rel = os.path.join("06 Instrument Samples", *[clean(p) for p in parts])
                    else:
                        rel = os.path.join("06 Instrument Samples", "_unnamed", clean(name.replace("/", " ")), clean(label) + ".wav")
                path = os.path.join(self.out, rel)
                digest = hashlib.sha1(pcm.tobytes() + struct.pack("<I", rate)).hexdigest()
                k = 1
                while path.lower() in written and written[path.lower()] != digest:
                    k += 1
                    base = os.path.join(self.out, rel)
                    path = os.path.splitext(base)[0] + " (%d).wav" % k
                decoded[label] = (pcm, rate, path)
                if path.lower() in written:
                    continue  # the same slice, already written from another bank
                written[path.lower()] = digest
                write_wav(path, pcm, rate)
                extra = (" loop@%d" % loop) if looped and loop >= 0 else ""
                self.note("sound effect" if is_sfx else "instrument sample", path, pcm, rate,
                          "MAIN.ARK/%s #%d %s%s%s" % (name, i, bank_name, extra, rate_note))
                count += 1
            stereo += self.join_pairs(decoded, written, name)
        print("  %d sample files, %d stereo pairs joined" % (count, stereo))

    def join_pairs(self, decoded, written, bank):
        """Left/right halves: '...001L'/'...001R', '..._L32'/'..._R32', '... L 002'/'... R 002'."""
        joined = 0
        for label, (left, rate, path) in decoded.items():
            for m in re.finditer(r"(?<![A-Za-z])L(?![a-z])", label):
                other = label[:m.start()] + "R" + label[m.end():]
                if other not in decoded or decoded[other][1] != rate:
                    continue
                right = decoded[other][0]
                n = max(len(left), len(right))
                pcm = np.zeros((n, 2), dtype=np.int16)
                pcm[:len(left), 0] = left
                pcm[:len(right), 1] = right
                merged = label[:m.start()] + "LR" + label[m.end():]
                out = os.path.join(os.path.dirname(path), clean(merged) + " (stereo).wav")
                if out.lower() not in written:
                    written[out.lower()] = "stereo"
                    write_wav(out, pcm, rate)
                    self.note("stereo pair", out, pcm, rate, "MAIN.ARK/%s: %s + %s" % (bank, label, other))
                    joined += 1
                break
        return joined

    # -- 7. MIDI ---------------------------------------------------------------------------------
    def midi(self):
        for name in sorted(self.index):
            if name.lower().endswith(".mid"):
                path = os.path.join(self.out, "07 MIDI", *[clean(p) for p in name.split("/")])
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "wb") as f:
                    f.write(self.read(name))
                self.rows.append(["midi", os.path.relpath(path, self.out), "", "", "", "MAIN.ARK/" + name])

    # -- 8. the intro movie's sound ----------------------------------------------------------------
    def movie(self):
        with open(os.path.join(self.disc, "AMP.PSS"), "rb") as f:
            d = f.read()
        pos, chunks = 0, []
        while True:
            k = d.find(b"\x00\x00\x01\xbd", pos)
            if k < 0:
                break
            ln = struct.unpack(">H", d[k + 4:k + 6])[0]
            hl = d[k + 8]
            chunks.append(d[k + 9 + hl + 4:k + 6 + ln])
            pos = k + 6 + ln
        s = b"".join(chunks)
        s = s[s.find(b"SSbd") + 8:]
        pcm = trim(adma_pcm(s), leading=False)
        path = os.path.join(self.out, "08 Intro Movie", "Amplitude intro movie (sound).wav")
        write_wav(path, pcm, RATE)
        self.note("movie", path, pcm, RATE, "AMP.PSS")

    def run(self):
        started = time.time()
        if self.want("songs"):
            print("Full songs")
            self.full_songs()
        if any(self.want(w) for w in ("previews", "clips", "sfx")):
            print("Previews, song clips, unlock sounds")
            self.ark_streams()
        if self.want("training"):
            print("Training narration")
            self.training()
        if self.want("sfx") or self.want("samples"):
            print("Sample banks (sound effects, instrument slices)")
            self.banks()
        if self.want("midi"):
            print("MIDI")
            self.midi()
        if self.want("movie"):
            print("Intro movie")
            self.movie()
        write_readme(self.out)
        with open(os.path.join(self.out, "index.csv"), "w", newline="", encoding="utf-8-sig") as f:
            w = csv.writer(f)
            w.writerow(["category", "file", "seconds", "sample rate", "channels", "source"])
            w.writerows(self.rows)
        print("%d files in %.0f s -> %s" % (len(self.rows), time.time() - started, self.out))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--disc", default=DEFAULT_DISC)
    ap.add_argument("--out", default=DEFAULT_OUT)
    ap.add_argument("--only", default=None)
    a = ap.parse_args()
    only = set(a.only.split(",")) if a.only else None
    Exporter(a.disc, a.out, only).run()


if __name__ == "__main__":
    main()
