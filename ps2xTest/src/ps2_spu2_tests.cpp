#include "MiniTest.h"
#include "runtime/ps2_audio_mixer.h"
#include "runtime/ps2_audio_vag.h"
#include "runtime/ps2_harmonix_synth.h"
#include "runtime/ps2_spu2_reverb.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

namespace
{
    // Feeds `input` (left channel only) and returns the left output.
    std::vector<int32_t> run(Spu2Reverb &fx, const std::vector<int32_t> &input)
    {
        std::vector<int32_t> out(input.size());
        for (size_t i = 0; i < input.size(); ++i)
        {
            int32_t l = 0, r = 0;
            fx.process(input[i], 0, l, r);
            out[i] = l;
        }
        return out;
    }

    size_t peakIndex(const std::vector<int32_t> &v, size_t from, size_t to)
    {
        size_t best = from;
        for (size_t i = from; i < to && i < v.size(); ++i)
        {
            if (std::abs(v[i]) > std::abs(v[best]))
                best = i;
        }
        return best;
    }

    double windowSum(const std::vector<int32_t> &v, size_t centre, size_t half)
    {
        double sum = 0.0;
        for (size_t i = centre > half ? centre - half : 0; i < centre + half && i < v.size(); ++i)
            sum += v[i];
        return sum;
    }

    Spu2Reverb::Attr delayAttr(uint32_t delay, uint32_t feedback)
    {
        Spu2Reverb::Attr attr;
        attr.mode = Spu2Reverb::Delay;
        attr.depthLeft = 0x7FFF;
        attr.depthRight = 0x7FFF;
        attr.delay = delay;
        attr.feedback = feedback;
        attr.clear = true;
        return attr;
    }

    // A deviceless mixer (the object holds its command rings: too big for the stack).
    std::unique_ptr<PS2AudioMixer> testMixer()
    {
        std::unique_ptr<PS2AudioMixer> mixer(new PS2AudioMixer());
        mixer->resetForTest();
        return mixer;
    }

    // A held note: constant samples, instant attack (AR 0), full sustain, instant release (RR 0).
    PS2AudioMixer::NoteRequest heldNote(const std::vector<int16_t> &pcm, uint64_t due, int8_t core)
    {
        PS2AudioMixer::NoteRequest n;
        n.pcm = pcm.data();
        n.frames = static_cast<uint32_t>(pcm.size());
        n.loop = true;
        n.loopStart = 0u;
        n.pitch = 0x1000u;
        n.volLeft = n.volRight = 0x3FFFu;
        n.adsr1 = 0x000Fu;
        n.adsr2 = 0x0000u;
        n.dueFrame = due;
        n.core = core;
        return n;
    }

    std::vector<int16_t> render(PS2AudioMixer &mixer, uint32_t frames)
    {
        std::vector<int16_t> out(static_cast<size_t>(frames) * 2u);
        mixer.renderForTest(out.data(), frames);
        return out;
    }
}

void register_ps2_spu2_tests()
{
    MiniTest::Case("Spu2Reverb", [](TestCase &tc)
                   {
        tc.Run("libsd's DELAY registers: the preset rewritten by delay and feedback, x4", [](TestCase &t)
               {
            // sub_C2C with D = delay + 1 = 51: mLSAME = 64D - dAPF1, mRSAME = 32D - dAPF2,
            // dLSAME = dRSAME + 32D, mLCOMB1 = mRCOMB1 + 32D, mLAPF1 = mLAPF2 + 32D,
            // mRAPF1 = mRAPF2 + 32D, vWALL = 258 x feedback; addresses x4 (sub_110).
            const Spu2Reverb::Registers r = Spu2Reverb::registersFor(delayAttr(50u, 60u));
            t.Equals(r.sameLDst, 4 * (64 * 51 - 3), "mLSAME");
            t.Equals(r.sameRDst, 4 * (32 * 51 - 3), "mRSAME");
            t.Equals(r.sameLSrc, 4 * (0x0009 + 32 * 51), "dLSAME");
            t.Equals(r.comb1L, 4 * (0x0009 + 32 * 51), "mLCOMB1");
            t.Equals(r.apf1LDst, 4 * (0x0008 + 32 * 51), "mLAPF1");
            t.Equals(r.apf1RDst, 4 * (0x0004 + 32 * 51), "mRAPF1");
            t.Equals(static_cast<int32_t>(r.wallVol), 258 * 60, "vWALL");
            t.Equals(r.ringWords, 4u * 0x3008u, "the work area: 8 x 0x3008 bytes");
            const Spu2Reverb::Registers room = Spu2Reverb::registersFor(Spu2Reverb::Attr{Spu2Reverb::Room});
            t.Equals(room.sameLDst, 4 * 0x04D6, "ROOM's mLSAME, unmodified");
            t.Equals(static_cast<int32_t>(room.inCoefL), -32768, "vLIN 0x8000 is -1.0");
        });

        tc.Run("OFF is silent", [](TestCase &t)
               {
            Spu2Reverb fx;
            std::vector<int32_t> input(4096, 0);
            for (size_t i = 0; i < input.size(); i += 7)
                input[i] = 20000;
            const std::vector<int32_t> out = run(fx, input);
            t.IsTrue(std::all_of(out.begin(), out.end(), [](int32_t v) { return v == 0; }), "no output");
        });

        tc.Run("DELAY echoes an impulse once, inverted, after the programmed time", [](TestCase &t)
               {
            Spu2Reverb fx;
            fx.setAttr(delayAttr(50u, 0u));
            std::vector<int32_t> input(40000, 0);
            input[0] = 16000;
            const std::vector<int32_t> out = run(fx, input);
            // Write -> comb read is 4 x (32D - 12) words, the two zero-volume APF stages add
            // 4 x (dAPF1 + dAPF2) = 24 more; two samples a word; ~40 samples of FIR delay (two
            // 39-tap windows that end one sample back, as PCSX2's do).
            const size_t expected = 2u * (4u * (32u * 51u - 12u) + 24u) + 40u;
            const size_t peak = peakIndex(out, 0, out.size());
            t.IsTrue(peak + 8u >= expected && peak <= expected + 8u, "echo at ~272 ms");
            const double gain = windowSum(out, peak, 64) / 16000.0;
            t.IsTrue(gain < -0.9 && gain > -1.1, "unity, phase-inverted (vLIN 0x8000)");
            // Nothing but a -1 LSB floor after it: vIIR 0x7FFF with an arithmetic >> 15 settles on -1 in
            // the delay line (PCSX2's integer maths does the same), not a second echo.
            int32_t after = 0;
            for (size_t i = peak + 400u; i < out.size(); ++i)
                after = std::max(after, std::abs(out[i]));
            t.IsTrue(after <= 1, "no second echo without feedback");
        });

        tc.Run("DELAY feedback repeats the echo at vWALL", [](TestCase &t)
               {
            Spu2Reverb fx;
            fx.setAttr(delayAttr(50u, 60u));
            std::vector<int32_t> input(40000, 0);
            input[0] = 16000;
            const std::vector<int32_t> out = run(fx, input);
            const size_t first = peakIndex(out, 0, 20000);
            const size_t second = peakIndex(out, first + 1000u, out.size());
            // The wall tap reads where the comb reads, so the loop is the write->read distance.
            const size_t loop = 2u * 4u * (32u * 51u - 12u);
            t.IsTrue(second + 8u >= first + loop && second <= first + loop + 8u, "second echo one loop later");
            const double ratio = windowSum(out, second, 64) / windowSum(out, first, 64);
            t.IsTrue(std::abs(ratio - 258.0 * 60.0 / 32768.0) < 0.03, "second / first = vWALL");
        });

        tc.Run("ROOM decays, and CLEAR cuts the tail", [](TestCase &t)
               {
            Spu2Reverb fx;
            Spu2Reverb::Attr attr;
            attr.mode = Spu2Reverb::Room;
            attr.depthLeft = attr.depthRight = 0x7FFF;
            attr.clear = true;
            fx.setAttr(attr);
            std::vector<int32_t> input(48000, 0);
            uint32_t seed = 12345u;
            for (int32_t &v : input)
            {
                seed = seed * 1664525u + 1013904223u;
                v = static_cast<int32_t>((seed >> 16) & 0x3FFFu) - 0x2000;
            }
            const std::vector<int32_t> wet = run(fx, input);
            double loud = 0.0;
            for (size_t i = 24000; i < 48000; ++i)
                loud += static_cast<double>(wet[i]) * wet[i];
            t.IsTrue(loud > 1e6, "noise in gives reverb out");
            const std::vector<int32_t> tail = run(fx, std::vector<int32_t>(96000, 0));
            double late = 0.0;
            for (size_t i = 48000; i < 96000; ++i)
                late += std::abs(tail[i]);
            t.IsTrue(std::abs(tail[100]) > 0 || std::abs(tail[1000]) > 0, "a tail after the input stops");
            t.IsTrue(late / 48000.0 < 2.0, "the tail dies away within 2 s");

            fx.setAttr(attr); // CLEAR
            run(fx, input);
            fx.setAttr(attr);
            const std::vector<int32_t> cleared = run(fx, std::vector<int32_t>(4800, 0));
            t.IsTrue(std::all_of(cleared.begin(), cleared.end(), [](int32_t v) { return v == 0; }),
                     "a cleared work area has no tail");
        });

        tc.Run("the gaussian interpolation table matches the published one", [](TestCase &t)
               {
            // PCSX2 interpolate_table.h rows 0, 3, 4 and 255 (all 256 rows were checked once against it).
            const int16_t *row0 = ps2Spu2GaussianWeights(0u);
            t.Equals(static_cast<int32_t>(row0[0]), 0x12C7, "row 0 tap 0");
            t.Equals(static_cast<int32_t>(row0[1]), 0x59B3, "row 0 tap 1");
            t.Equals(static_cast<int32_t>(row0[2]), 0x1307, "row 0 tap 2");
            t.Equals(static_cast<int32_t>(row0[3]), -0x0001, "row 0 tap 3");
            const int16_t *row3 = ps2Spu2GaussianWeights(3u);
            const int16_t *row4 = ps2Spu2GaussianWeights(4u);
            t.Equals(static_cast<int32_t>(row3[1]), 0x59AD, "row 3 tap 1");
            t.Equals(static_cast<int32_t>(row4[2]), 0x140B, "row 4 tap 2");
            const int16_t *row255 = ps2Spu2GaussianWeights(255u);
            t.Equals(static_cast<int32_t>(row255[0]), -0x0001, "row 255 tap 0");
            t.Equals(static_cast<int32_t>(row255[1]), 0x1307, "row 255 tap 1");
            t.Equals(static_cast<int32_t>(row255[2]), 0x59B3, "row 255 tap 2");
            t.Equals(static_cast<int32_t>(row255[3]), 0x12C7, "row 255 tap 3");
            bool sums = true;
            for (uint32_t phase = 0; phase < 256u; ++phase)
            {
                const int16_t *w = ps2Spu2GaussianWeights(phase);
                const int32_t sum = w[0] + w[1] + w[2] + w[3];
                sums = sums && std::abs(sum - 0x7F80) <= 2;
            }
            t.IsTrue(sums, "every phase sums to 0x7F80");
        });

        tc.Run("EVOL scales the output and 0 silences it", [](TestCase &t)
               {
            Spu2Reverb fx;
            fx.setAttr(delayAttr(10u, 0u));
            fx.setVolume(0x4000, 0x4000);
            std::vector<int32_t> input(8000, 0);
            input[0] = 16000;
            const std::vector<int32_t> half = run(fx, input);
            const double gain = windowSum(half, peakIndex(half, 0, half.size()), 64) / 16000.0;
            t.IsTrue(gain < -0.45 && gain > -0.55, "EVOL 0x4000 = one half");
            fx.setAttr(delayAttr(10u, 0u));
            fx.setVolume(0, 0);
            const std::vector<int32_t> none = run(fx, input);
            t.IsTrue(std::all_of(none.begin(), none.end(), [](int32_t v) { return v == 0; }), "EVOL 0 = silence");
        });
    });

    MiniTest::Case("Spu2Adpcm", [](TestCase &tc)
                   {
        tc.Run("the predictor term is >> 6 (floor), and the history can be seeded", [](TestCase &t)
               {
            // One block: shift 12 (nibbles x 1), filter 1 (60/64 x s1), every nibble 0, flags 0.
            uint8_t block[16] = {0x1C, 0x00};
            std::vector<int16_t> pcm;
            // Seeded with s1 = -1: (60 x -1 + 32) >> 6 = -1 (a division gave 0), and it stays -1.
            const ps2_vag::BlockResult r = ps2_vag::decodeBlocks(block, 16u, 0u, 1u, pcm, true, -1, 0);
            t.Equals(static_cast<int32_t>(pcm.size()), 28, "28 samples");
            t.IsTrue(std::all_of(pcm.begin(), pcm.end(), [](int16_t v) { return v == -1; }), "every sample -1");
            t.Equals(static_cast<int32_t>(r.s1), -1, "history out");
            pcm.clear();
            ps2_vag::decodeBlocks(block, 16u, 0u, 1u, pcm, true, 64, 0);
            t.Equals(static_cast<int32_t>(pcm[0]), 60, "(60 x 64 + 32) >> 6 = 60");
        });
    });

    MiniTest::Case("SynthRegisters", [](TestCase &tc)
                   {
        tc.Run("libsd sceSdNote2Pitch: semitones, octaves, 128ths", [](TestCase &t)
               {
            using ps2_synth_regs::note2Pitch;
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 60, 0)), 0x1000, "unison");
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 72, 0)), 0x2000, "an octave up");
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 48, 0)), 0x0800, "an octave down");
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 84, 0)), 0x4000, "two octaves up");
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 59, 0)), 3866, "a semitone down: 4096 x 2^(-1/12)");
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 67, 0)), 6137, "a fifth up: 4096 x 2^(7/12)");
            // 50 of 128ths: (0x8000 x word_5158[50] >> 16 = 16757 + 2) >> 2.
            t.Equals(static_cast<int32_t>(note2Pitch(60, 50, 60, 0)), 4189, "centre fine 50 = 50/128 of a semitone");
            // Three octaves: octave - 2 = 1, which libsd returns unshifted.
            t.Equals(static_cast<int32_t>(note2Pitch(60, 0, 96, 0)), 0x4000, "libsd's own three-octave quirk");
        });

        tc.Run("SYNTH_S sub_2498: cents as libsd 128ths, the clamp, the sample rate", [](TestCase &t)
               {
            using ps2_synth_regs::voicePitch;
            t.Equals(static_cast<int32_t>(voicePitch(60, 60, 0, 0, 48000)), 0x1000, "48 kHz at its base key");
            t.Equals(static_cast<int32_t>(voicePitch(60, 60, 0, 0, 44100)), 4096 * 44100 / 48000, "x rate / 48000");
            t.Equals(static_cast<int32_t>(voicePitch(60, 60, 0, 50, 48000)), 4189, "+50 cents reads as +50/128");
            // -30 cents: a semitone down and +70 (of 128): (61857 x 33819 >> 16 = 31920 + 4) >> 3.
            t.Equals(static_cast<int32_t>(voicePitch(60, 60, 0, -30, 48000)), 3990, "negative fine borrows a semitone");
            t.Equals(static_cast<int32_t>(voicePitch(96, 60, 0, 0, 48000)), 0x3FFF, "clamped at 0x3FFF before the rate");
        });

        tc.Run("SYNTH_S sub_2330: the volume product and pan, and the surround inversion", [](TestCase &t)
               {
            uint16_t l = 0, r = 0;
            ps2_synth_regs::voiceVolume(127, 127, 127, 127, 127, 127, 64, false, l, r);
            t.Equals(static_cast<int32_t>(l), 11404, "all 127, centre: left (pan byte 89)");
            t.Equals(static_cast<int32_t>(r), 11532, "all 127, centre: right (pan byte 90)");
            ps2_synth_regs::voiceVolume(100, 100, 100, 127, 100, 100, 64, false, l, r);
            t.Equals(static_cast<int32_t>(l), 3462, "defaults 100, zone 127: left");
            t.Equals(static_cast<int32_t>(r), 3501, "defaults 100, zone 127: right");
            ps2_synth_regs::voiceVolume(127, 127, 127, 127, 127, 127, 0, false, l, r);
            t.Equals(static_cast<int32_t>(l), 16272, "hard left: the module's maximum");
            t.Equals(static_cast<int32_t>(r), 0, "hard left: nothing right");
            ps2_synth_regs::voiceVolume(127, 127, 127, 127, 127, 127, 64, true, l, r);
            t.Equals(static_cast<int32_t>(l), 0x7FFF - 11404, "surround: left written as 0x7FFF - L");
            t.Equals(static_cast<int32_t>(r), 11532, "surround: right untouched");
        });
    });

    MiniTest::Case("Spu2Voices", [](TestCase &tc)
                   {
        tc.Run("a voice starts on its own frame, at the chip's integer level", [](TestCase &t)
               {
            auto mixer = testMixer();
            const std::vector<int16_t> pcm(4800, 16384);
            mixer->noteOn(heldNote(pcm, 100u, 1));
            const std::vector<int16_t> out = render(*mixer, 480u);
            t.Equals(static_cast<int32_t>(out[99u * 2u]), 0, "silent the frame before");
            // Frame 100: gaussian at phase 0 = 2403 + 11481 + 2435 - 1 = 16318; the attack's first
            // step (AR 0: 7 << 11) = 14336 -> 7139; x VOL 0x7FFE -> 7138; x MVOL 0x7FFE -> 7137.
            t.Equals(static_cast<int32_t>(out[100u * 2u]), 7137, "the first sample: one attack step");
            t.Equals(static_cast<int32_t>(out[300u * 2u]), 16315, "held: 16318 x 0x7FFF x 0x7FFE x 0x7FFE >> 15s");
            t.Equals(static_cast<int32_t>(out[300u * 2u + 1u]), 16315, "right the same");
        });

        tc.Run("a key-off lands on its frame and RR 0 releases in two samples", [](TestCase &t)
               {
            auto mixer = testMixer();
            const std::vector<int16_t> pcm(4800, 16384);
            const int32_t voice = mixer->noteOn(heldNote(pcm, 0u, 1));
            mixer->noteOff(voice, 300u);
            const std::vector<int16_t> out = render(*mixer, 480u);
            t.Equals(static_cast<int32_t>(out[299u * 2u]), 16315, "held until the key-off");
            t.IsTrue(out[300u * 2u] > 7000 && out[300u * 2u] < 9000, "half way down on the key-off frame");
            t.Equals(static_cast<int32_t>(out[301u * 2u]), 0, "silent the next");
            t.Equals(mixer->activeVoices(), 0u, "and freed");
        });

        tc.Run("24 voices a core; the 25th steals SYNTH_S's way (priority, then oldest)", [](TestCase &t)
               {
            auto mixer = testMixer();
            const std::vector<int16_t> pcm(4800, 1000);
            int32_t handles[25] = {};
            for (uint32_t i = 0; i < 24u; ++i)
            {
                PS2AudioMixer::NoteRequest n = heldNote(pcm, 0u, 0);
                n.serial = 1u + i;
                n.priority = i == 4u ? 5u : 10u; // note 5 is the channel with the lowest priority
                handles[i] = mixer->noteOn(n);
            }
            render(*mixer, 64u);
            t.Equals(mixer->activeVoices(), 24u, "24 voices on core 0");
            PS2AudioMixer::NoteRequest late = heldNote(pcm, 0u, 0);
            late.serial = 25u;
            handles[24] = mixer->noteOn(late);
            render(*mixer, 64u);
            t.Equals(mixer->notesStolen(), 1ull, "one voice stolen");
            t.Equals(mixer->activeVoices(), 24u, "still 24");
            mixer->noteOff(handles[4], 0u);
            render(*mixer, 64u);
            t.Equals(mixer->activeVoices(), 24u, "note 5 (priority 5) was the one taken: its key-off finds nothing");
            mixer->noteOff(handles[0], 0u);
            render(*mixer, 64u);
            t.Equals(mixer->activeVoices(), 23u, "note 1 was still sounding");
        });

        tc.Run("a zone with no core goes to core 1 unless core 0 has fewer voices", [](TestCase &t)
               {
            auto mixer = testMixer();
            const std::vector<int16_t> pcm(4800, 1000);
            // Core 0 must reach 24 before core 1 fills: with "either" the cores alternate 1, 0, 1, 0...
            for (uint32_t i = 0; i < 48u; ++i)
                mixer->noteOn(heldNote(pcm, 0u, -1));
            render(*mixer, 64u);
            t.Equals(mixer->activeVoices(), 48u, "all 48 voices, split evenly");
            t.Equals(mixer->notesStolen(), 0ull, "nothing stolen");
        });

        tc.Run("core 0's input is heard at BVOL", [](TestCase &t)
               {
            auto mixer = testMixer();
            const std::vector<int16_t> pcm(9600, 20000); // 4800 stereo frames
            PS2AudioMixer::NoteRequest chunk;
            chunk.pcm = pcm.data();
            chunk.frames = 4800u;
            chunk.pcmChannels = 2u;
            chunk.coreInput = true;
            mixer->noteOn(chunk);
            std::vector<int16_t> out = render(*mixer, 480u);
            // 20000 x 0x3FFF >> 15 = 9999; x MVOL0, AVOL1, MVOL1 (each 1 - 2^-15) -> 9996.
            t.Equals(static_cast<int32_t>(out[200u]), 9996, "BVOL 0x3FFF (softFX's) = one half");
            mixer->setCoreVolume(0u, PS2AudioMixer::CoreVolume::Input, 3u, 0x7FFFu);
            out = render(*mixer, 480u);
            t.IsTrue(out[200u] > 19990 && out[200u] <= 20000, "BVOL 0x7FFF (the movie's) = unity");
        });

        tc.Run("a surround zone's left is phase-inverted", [](TestCase &t)
               {
            auto mixer = testMixer();
            const std::vector<int16_t> pcm(4800, 16384);
            PS2AudioMixer::NoteRequest n = heldNote(pcm, 0u, 1);
            n.volLeft = static_cast<uint16_t>(0x7FFFu - 0x3FFFu); // sub_2330 with a10: 0x4000 = -1.0
            mixer->noteOn(n);
            const std::vector<int16_t> out = render(*mixer, 480u);
            t.IsTrue(out[300u * 2u] < -16000, "left negative");
            t.IsTrue(out[300u * 2u + 1u] > 16000, "right positive");
        });
    });

    MiniTest::Case("SoftFx", [](TestCase &tc)
                   {
        // Session 30: SOFTFX_S.IRX mode 6 (sub_1488) - Weezer's two-tap flanger. 'k' [2] dry,
        // [3] feedback, [4]/[6] tap delays in samples, [5]/[7] tap gains (low halves), all 3.13.
        const auto frame = [](const std::vector<int16_t> &out, size_t i, size_t side) {
            return static_cast<int32_t>(out[i * 2u + side]);
        };
        tc.Run("mode 6: dry, then each tap at its delay; both sides the same", [frame](TestCase &t)
               {
            std::vector<int16_t> in(512, 0);
            in[0] = in[1] = 8000; // L/2 + R/2 = 8000
            const int32_t none[16] = {};
            const int32_t k[16] = {0, 0, 4096, 0, 10, 8192, 20, 4096};
            const std::vector<int16_t> out = PS2AudioMixer::softFxForTest(6u, none, k, in, 1u);
            t.Equals(frame(out, 0, 0), 4000, "dry x 0.5");
            t.Equals(frame(out, 0, 1), 4000, "right = left");
            t.Equals(frame(out, 10, 0), 8000, "tap 1: 10 samples back x 1.0");
            t.Equals(frame(out, 20, 0), 4000, "tap 2: 20 samples back x 0.5");
            t.Equals(frame(out, 5, 0), 0, "nothing in between");
        });
        tc.Run("mode 6: the taps x feedback go back into the line", [frame](TestCase &t)
               {
            std::vector<int16_t> in(512, 0);
            in[0] = in[1] = 8000;
            const int32_t none[16] = {};
            const int32_t k[16] = {0, 0, 4096, 4096, 10, 8192, 20, 4096};
            const std::vector<int16_t> out = PS2AudioMixer::softFxForTest(6u, none, k, in, 1u);
            // line[10] = 8000 x 0.5 = 4000 -> out[20] = 4000 (tap 1) + 8000 x 0.5 (tap 2);
            // line[20] = (4000 + 4000) x 0.5 -> out[30] = 4000 + 4000 x 0.5.
            t.Equals(frame(out, 20, 0), 8000, "fed back once");
            t.Equals(frame(out, 30, 0), 6000, "fed back twice");
        });
        tc.Run("mode 6: a sum wraps to 16 bits before the +-16383 clamp; halves round towards zero", [frame](TestCase &t)
               {
            std::vector<int16_t> in(512, 0);
            in[0] = in[1] = 16000;   // mono 16000; x 16383 >> 13 = 31998, + tap 16000 wraps negative
            in[2] = in[3] = -3;      // (-3 + 1) >> 1 twice = -2
            const int32_t none[16] = {};
            const int32_t k[16] = {0, 0, 16383, 0, 0, 8192, 0, 0};
            const std::vector<int16_t> out = PS2AudioMixer::softFxForTest(6u, none, k, in, 1u);
            t.Equals(frame(out, 0, 0), -16383, "31998 + 16000 -> -17538 -> clamped low");
            const int32_t unity[16] = {0, 0, 8192, 0, 300, 0, 300, 0};
            const std::vector<int16_t> half = PS2AudioMixer::softFxForTest(6u, none, unity, in, 1u);
            t.Equals(frame(half, 1, 0), -2, "-3/2 + -3/2 = -1 + -1");
        });
        tc.Run("mode 6: a tap reaches into the previous blocks", [frame](TestCase &t)
               {
            std::vector<int16_t> in(1024, 0);
            in[200] = in[201] = 6000; // frame 100
            const int32_t none[16] = {};
            const int32_t k[16] = {0, 0, 0, 0, 300, 8192, 0, 0};
            const std::vector<int16_t> out = PS2AudioMixer::softFxForTest(6u, none, k, in, 2u);
            t.Equals(frame(out, 400, 0), 6000, "frame 100 + 300, in the second block");
        });
        tc.Run("the filter modes run on the 'k' before the latest", [frame](TestCase &t)
               {
            std::vector<int16_t> in(512, 0);
            for (size_t i = 0; i < in.size(); i += 2)
                in[i] = in[i + 1] = static_cast<int16_t>(i % 64 < 32 ? 8000 : -8000);
            const int32_t none[16] = {};
            const int32_t filter[16] = {0, 0, 4168, 7139, 0, 0, 0, 0, 0, 0, 4168, 7139};
            const std::vector<int16_t> previousZero = PS2AudioMixer::softFxForTest(7u, none, filter, in, 1u);
            const std::vector<int16_t> previousSet = PS2AudioMixer::softFxForTest(7u, filter, none, in, 1u);
            int32_t peakZero = 0, peakSet = 0;
            for (size_t i = 0; i < 256u; ++i)
            {
                peakZero = std::max(peakZero, std::abs(frame(previousZero, i, 0)));
                peakSet = std::max(peakSet, std::abs(frame(previousSet, i, 1)));
            }
            t.Equals(peakZero, 0, "cutoff 0 in the previous 'k': silent");
            t.IsTrue(peakSet > 1000, "the previous 'k' set: it passes");
        });
    });
}
