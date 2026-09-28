"""Amplitude PAL (SCES-51706) DataArray (.bin) decryption - session 23, from the PAL ELF (sub_2A1AE0 DataReadFile ->
sub_29D940 enable, sub_29BC28 seed, sub_29BD40 step). 4-byte LE key, then XOR with the low byte of an
R250-style table: 256 words from the LCG x*1103515245+12345 (word = hi16(x1) | x2 & 0x7FFF0000), indices 0 and
103 wrapping at 249, t[i1] ^= t[i2] per byte. The US disc is not encrypted."""
import struct
M = 0xFFFFFFFF

def decrypt(data):
    """Returns the plaintext (4 bytes shorter)."""
    key = struct.unpack_from("<I", data, 0)[0]
    t = []
    for _ in range(256):
        x = (key * 1103515245 + 12345) & M
        key = (x * 1103515245 + 12345) & M
        t.append((x >> 16) | (key & 0x7FFF0000))
    i1, i2 = 0, 103
    out = bytearray(data[4:])
    for n in range(len(out)):
        t[i1] ^= t[i2]
        out[n] ^= t[i1] & 0xFF
        i1 = i1 + 1 if i1 + 1 < 249 else 0
        i2 = i2 + 1 if i2 + 1 < 249 else 0
    return bytes(out)
