/* SPU2 ADPCM -> PCM16, for export_audio.py (ctypes). The same arithmetic as the runtime's
 * ps2_vag::decodeBlocks (src/lib/ps2_audio_vag.cpp): shift > 12 -> 9, filters 5-7 predict nothing,
 * (k1 * s1 + k2 * s2 + 32) >> 6, clamp to 16 bits.
 *
 * Build (VS x64 developer prompt): cl /nologo /O2 /LD ps2adpcm.c /Fe:ps2adpcm.dll
 */
#include <stdint.h>

/* Decodes 16-byte blocks from `offset` until the block whose flag byte has bit 0 set (included),
 * the end of the data, or `maxSamples`. Returns the samples written; *loopStart = the sample index
 * of the last block flagged loop-start (-1 if none), *looped = 1 if the end block also repeats. */
__declspec(dllexport) int ps2adpcm_decode(const uint8_t *data, int size, int offset, int16_t *out,
                                          int maxSamples, int *loopStart, int *looped)
{
    static const int k1[5] = {0, 60, 115, 98, 122};
    static const int k2[5] = {0, 0, -52, -55, -60};
    int s1 = 0, s2 = 0, n = 0;
    *loopStart = -1;
    *looped = 0;
    while (offset + 16 <= size && n + 28 <= maxSamples)
    {
        const uint8_t *b = data + offset;
        int shift = b[0] & 0x0F;
        int filter = (b[0] >> 4) & 0x07;
        const uint8_t flags = b[1];
        if (shift > 12)
            shift = 9;
        if (filter > 4)
            filter = 0;
        if (flags & 0x04)
            *loopStart = n;
        for (int i = 0; i < 28; ++i)
        {
            const uint8_t byte = b[2 + i / 2];
            int nib = (i & 1) ? (byte >> 4) : (byte & 0x0F);
            if (nib & 8)
                nib -= 16;
            int v = nib * (1 << (12 - shift)) + ((k1[filter] * s1 + k2[filter] * s2 + 32) >> 6);
            if (v < -32768)
                v = -32768;
            if (v > 32767)
                v = 32767;
            s2 = s1;
            s1 = v;
            out[n++] = (int16_t)v;
        }
        offset += 16;
        if (flags & 0x01)
        {
            *looped = (flags & 0x02) ? 1 : 0;
            break;
        }
    }
    return n;
}
