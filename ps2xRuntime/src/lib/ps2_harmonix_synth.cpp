#include "runtime/ps2_harmonix_synth.h"

#include "runtime/ps2_audio_mixer.h"
#include "runtime/ps2_latency.h"
#include "runtime/ps2_audio_vag.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

namespace
{
    bool envFlag(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr && *value != 0 && *value != '0';
    }

    float envFloat(const char *name, float fallback)
    {
        const char *value = std::getenv(name);
        if (value == nullptr || *value == 0)
            return fallback;
        const double parsed = std::strtod(value, nullptr);
        return parsed > 0.0 ? static_cast<float>(parsed) : fallback;
    }

    uint32_t readU32(const uint8_t *data, uint32_t size, uint32_t offset)
    {
        if (!data || offset + 4u > size)
            return 0u;
        uint32_t value = 0;
        std::memcpy(&value, data + offset, sizeof(value));
        return value;
    }

    uint16_t readU16(const uint8_t *data, uint32_t size, uint32_t offset)
    {
        if (!data || offset + 2u > size)
            return 0u;
        uint16_t value = 0;
        std::memcpy(&value, data + offset, sizeof(value));
        return value;
    }

    int8_t asSigned(uint8_t value)
    {
        return static_cast<int8_t>(value);
    }

    // The module's own pan table (byte_9900 in SYNTH_S.IRX): 128 entries of {left, right} over a
    // 0..127 scale. It is a constant-power law - the centre entry is 89/90, not 127/127 - so
    // copying it rather than deriving one keeps a centred note at the console's level.
    constexpr uint8_t kPanTable[256] = {
        0x7F, 0x00, 0x7E, 0x0B, 0x7D, 0x0F, 0x7D, 0x13, 0x7C, 0x16, 0x7C, 0x19, 0x7B, 0x1B, 0x7B, 0x1D,
        0x7A, 0x1F, 0x7A, 0x21, 0x79, 0x23, 0x79, 0x25, 0x78, 0x27, 0x78, 0x28, 0x77, 0x2A, 0x77, 0x2B,
        0x76, 0x2D, 0x76, 0x2E, 0x75, 0x2F, 0x75, 0x31, 0x74, 0x32, 0x74, 0x33, 0x73, 0x34, 0x72, 0x36,
        0x72, 0x37, 0x71, 0x38, 0x71, 0x39, 0x70, 0x3A, 0x70, 0x3B, 0x6F, 0x3C, 0x6E, 0x3D, 0x6E, 0x3E,
        0x6D, 0x3F, 0x6D, 0x40, 0x6C, 0x41, 0x6C, 0x42, 0x6B, 0x43, 0x6A, 0x44, 0x6A, 0x45, 0x69, 0x46,
        0x69, 0x47, 0x68, 0x48, 0x67, 0x49, 0x67, 0x49, 0x66, 0x4A, 0x66, 0x4B, 0x65, 0x4C, 0x64, 0x4D,
        0x64, 0x4E, 0x63, 0x4E, 0x62, 0x4F, 0x62, 0x50, 0x61, 0x51, 0x60, 0x52, 0x60, 0x52, 0x5F, 0x53,
        0x5E, 0x54, 0x5E, 0x55, 0x5D, 0x55, 0x5C, 0x56, 0x5C, 0x57, 0x5B, 0x58, 0x5A, 0x58, 0x5A, 0x59,
        0x59, 0x5A, 0x58, 0x5A, 0x58, 0x5B, 0x57, 0x5C, 0x56, 0x5C, 0x55, 0x5D, 0x55, 0x5E, 0x54, 0x5E,
        0x53, 0x5F, 0x52, 0x60, 0x52, 0x60, 0x51, 0x61, 0x50, 0x62, 0x4F, 0x62, 0x4E, 0x63, 0x4E, 0x64,
        0x4D, 0x64, 0x4C, 0x65, 0x4B, 0x66, 0x4A, 0x66, 0x49, 0x67, 0x49, 0x67, 0x48, 0x68, 0x47, 0x69,
        0x46, 0x69, 0x45, 0x6A, 0x44, 0x6A, 0x43, 0x6B, 0x42, 0x6C, 0x41, 0x6C, 0x40, 0x6D, 0x3F, 0x6D,
        0x3E, 0x6E, 0x3D, 0x6E, 0x3C, 0x6F, 0x3B, 0x70, 0x3A, 0x70, 0x39, 0x71, 0x38, 0x71, 0x37, 0x72,
        0x36, 0x72, 0x34, 0x73, 0x33, 0x74, 0x32, 0x74, 0x31, 0x75, 0x2F, 0x75, 0x2E, 0x76, 0x2D, 0x76,
        0x2B, 0x77, 0x2A, 0x77, 0x28, 0x78, 0x27, 0x78, 0x25, 0x79, 0x23, 0x79, 0x21, 0x7A, 0x1F, 0x7A,
        0x1D, 0x7B, 0x1B, 0x7B, 0x19, 0x7C, 0x16, 0x7C, 0x13, 0x7D, 0x0F, 0x7D, 0x0B, 0x7E, 0x00, 0x7F,
    };

    // The module's volume table (word_9A00): round(v x 1023 / 127). Session 21: sub_2330's product
    // is now computed exactly as the module does, in its own truncating integer steps.
    constexpr uint16_t kVolumeTable[128] = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 72, 81, 89, 97, 105, 113, 121,
        129, 137, 145, 153, 161, 169, 177, 185, 193, 201, 209, 217, 226, 234, 242, 250,
        258, 266, 274, 282, 290, 298, 306, 314, 322, 330, 338, 346, 354, 362, 371, 379,
        387, 395, 403, 411, 419, 427, 435, 443, 451, 459, 467, 475, 483, 491, 499, 507,
        516, 524, 532, 540, 548, 556, 564, 572, 580, 588, 596, 604, 612, 620, 628, 636,
        644, 652, 661, 669, 677, 685, 693, 701, 709, 717, 725, 733, 741, 749, 757, 765,
        773, 781, 789, 797, 806, 814, 822, 830, 838, 846, 854, 862, 870, 878, 886, 894,
        902, 910, 918, 926, 934, 942, 951, 959, 967, 975, 983, 991, 999, 1007, 1015, 1023,
    };

    uint32_t volumeTerm(uint32_t midiValue)
    {
        return kVolumeTable[std::min<uint32_t>(midiValue, 127u)];
    }

    // sub_2330: the voice's VOLL/VOLR registers. velocity x bank x instrument x zone x CC 7 x
    // CC 17 through the table (32-bit unsigned, >> 8 >> 10 >> 10 >> 10), then each side's pan
    // entry, >> 18 - at most 0x3F90. `invert` (a surround zone) writes 0x7FFF - L: bit 14 set, i.e.
    // the left side phase-inverted at the same level. The module means "the quieter side", but it
    // compares the two OUTPUT POINTERS (sltu $t7, $t6), and every caller passes left below right
    // on its stack - so it is always the left (session 21, disassembly at 0x2460).
    void sdVoiceVolume(uint32_t velocity, uint32_t bankVolume, uint32_t instrumentVolume, uint32_t zoneVolume,
                       uint32_t channelVolume, uint32_t expression, uint32_t pan, bool invert, uint16_t &left,
                       uint16_t &right)
    {
        uint32_t v = volumeTerm(velocity) * volumeTerm(bankVolume) * volumeTerm(instrumentVolume);
        v = ((v >> 8) * volumeTerm(zoneVolume)) >> 10;
        v = (v * volumeTerm(channelVolume)) >> 10;
        v = (v * volumeTerm(expression)) >> 10;
        const uint32_t p = std::min<uint32_t>(pan, 127u) * 2u;
        uint32_t l = (volumeTerm(kPanTable[p]) * v) >> 18;
        const uint32_t r = (volumeTerm(kPanTable[p + 1u]) * v) >> 18;
        if (invert)
            l = 0x7FFFu - l;
        left = static_cast<uint16_t>(l);
        right = static_cast<uint16_t>(r);
    }

    // sub_3070: channel pan + instrument pan - 128 + zone pan, clamped to 0..127.
    uint8_t sdPan(uint8_t channel, uint8_t instrument, uint8_t zone)
    {
        const int32_t sum = static_cast<int32_t>(channel) + instrument - 128 + zone;
        return static_cast<uint8_t>(sum < 0 ? 0 : (sum >= 128 ? 127 : sum));
    }

    // LIBSD.IRX's sceSdNote2Pitch (sub_3890) with its tables (word_5140: a semitone's steps, 0x8000
    // = unison; word_5158: 1/128 of a semitone), as the disassembly has it - including that an
    // interval of three octaves or more comes back unshifted (the SPU2 clamps at 0x3FFF anyway).
    constexpr uint16_t kSemitoneTable[12] = {32768, 34716, 36780, 38967, 41285, 43740,
                                             46340, 49096, 52015, 55108, 58385, 61857};
    constexpr uint16_t kFineTable[128] = {
        32768, 32782, 32797, 32812, 32827, 32842, 32856, 32871, 32886, 32901, 32916, 32931, 32945, 32960, 32975, 32990,
        33005, 33020, 33035, 33050, 33065, 33080, 33094, 33109, 33124, 33139, 33154, 33169, 33184, 33199, 33214, 33229,
        33244, 33259, 33274, 33289, 33304, 33319, 33334, 33349, 33364, 33379, 33394, 33410, 33425, 33440, 33455, 33470,
        33485, 33500, 33515, 33530, 33546, 33561, 33576, 33591, 33606, 33621, 33636, 33652, 33667, 33682, 33697, 33712,
        33728, 33743, 33758, 33773, 33789, 33804, 33819, 33834, 33850, 33865, 33880, 33896, 33911, 33926, 33941, 33957,
        33972, 33987, 34003, 34018, 34033, 34049, 34064, 34080, 34095, 34110, 34126, 34141, 34157, 34172, 34187, 34203,
        34218, 34234, 34249, 34265, 34280, 34296, 34311, 34327, 34342, 34358, 34373, 34389, 34404, 34420, 34435, 34451,
        34466, 34482, 34497, 34513, 34528, 34544, 34560, 34575, 34591, 34606, 34622, 34638, 34653, 34669, 34685, 34700,
    };

    // word_5140 and word_5158 are adjacent in the module: an index past the semitone table reads on
    // into the fine one, as the module's own lookup would.
    uint32_t pitchTableWord(int32_t index)
    {
        if (index >= 0 && index < 12)
            return kSemitoneTable[index];
        if (index >= 12 && index < 12 + 128)
            return kFineTable[index - 12];
        return 0u;
    }

    uint16_t sdNote2Pitch(uint16_t centerNote, uint16_t centerFine, uint16_t note, int16_t fine)
    {
        const int32_t sumFine = static_cast<int32_t>(fine) + centerFine;
        const int32_t fineOctave = sumFine / 128; // MIPS div: truncates toward zero
        int32_t fineIndex = sumFine % 128;
        const int32_t interval = static_cast<int16_t>(static_cast<int32_t>(note) + fineOctave - centerNote);
        const int32_t octave = interval / 12;
        int32_t shift = octave - 2;
        const int32_t semitone = interval - 12 * octave;
        int32_t index = semitone;
        // A negative remainder - or none, with a negative fine - borrows an octave.
        if (!(semitone > 0 || (semitone == 0 && fineIndex >= 0)))
        {
            index = semitone + 12;
            shift = octave - 3;
        }
        if (fineIndex < 0)
        {
            fineIndex += (fineOctave + 1) << 7;
            index = index - 1 + fineOctave;
        }
        const uint32_t value = (pitchTableWord(index) * pitchTableWord(12 + fineIndex)) >> 16;
        if (shift < 0) // rounded; MIPS shifts use the low five bits of the amount
            return static_cast<uint16_t>((value + (1u << ((-shift - 1) & 31))) >> (-shift & 31));
        return static_cast<uint16_t>(value);
    }

    // sub_2498: the voice's pitch register. The fine sum is CENTS (instrument + zone + bend) but
    // goes to sceSdNote2Pitch as its centre fine, which is 1/128 of a semitone - so the module's
    // fine tuning is 100/128 of what it says. Negative fine borrows a semitone first. Clamped to
    // 0x3FFF, then scaled by the sample's rate (x rate / 48000, truncating).
    uint16_t sdVoicePitch(uint8_t note, uint8_t baseKey, int32_t semitones, int32_t cents, uint32_t sampleRate)
    {
        int16_t transpose = static_cast<int16_t>(semitones);
        int32_t fine = cents;
        if (fine < 0)
        {
            --transpose;
            fine = static_cast<uint16_t>(fine + 100);
        }
        uint32_t pitch = sdNote2Pitch(baseKey, static_cast<uint16_t>(fine),
                                      static_cast<uint16_t>(static_cast<int32_t>(note) + transpose), 0);
        if (pitch >= 0x4000u)
            pitch = 0x3FFFu;
        return static_cast<uint16_t>(pitch * (sampleRate & 0xFFFFu) / 0xBB80u);
    }

    constexpr uint32_t kCommandInit = 'd';
    constexpr uint32_t kCommandAllocate = 'f';
    constexpr uint32_t kCommandBankOn = 'g';
    constexpr uint32_t kCommandBankOff = 'h';
    constexpr uint32_t kCommandUpload = 'i';
    constexpr uint32_t kCommandBank = 'j';
    constexpr uint32_t kCommandInstruments = 'k';
    constexpr uint32_t kCommandZones = 'l';
    constexpr uint32_t kCommandSamples = 'm';
    constexpr uint32_t kCommandMidi = 'n';
    constexpr uint32_t kCommandBatch = 'q';
    constexpr uint32_t kCommandFlatPan = 'r';
    constexpr uint32_t kCommandSurround = 's';
    constexpr uint32_t kCommandSpu2Init = 't';

    constexpr uint32_t kMaxBatchDepth = 8u;
    constexpr uint32_t kMaxActiveNotes = 256u;
    constexpr uint32_t kMaxVoicesPerNote = 8u; // layered zones, x2 with CC 19
    // A bank's ADPCM region is at most a couple of hundred KB; this only guards a bad 'i' header.
    constexpr uint32_t kMaxBankBytes = 8u * 1024u * 1024u;
}

struct HarmonixSynth::Impl
{
    struct Sample
    {
        uint16_t sampleRate = 44100;
        uint32_t offset = 0;
        // Filled on first use: decoding every sample up front would stall the load, and a bank
        // usually plays a fraction of what it carries.
        bool decoded = false;
        const int16_t *pcm = nullptr;
        uint32_t frames = 0;
        uint32_t loopStart = 0;
        bool loop = false;
    };

    struct Instrument
    {
        uint16_t program = 0;
        uint8_t pan = 64;
        uint8_t volume = 100;
        int8_t transpose = 0;
        int8_t fineTranspose = 0;
        uint16_t zoneCount = 0;
        uint32_t firstZone = 0;
    };

    struct Zone
    {
        uint8_t lowKey = 0;
        uint8_t highKey = 127;
        uint8_t baseKey = 60;
        int8_t transpose = 0;
        int8_t fineTranspose = 0;
        uint8_t attackRate = 0;
        uint16_t attackMode = 0;
        uint8_t decayRate = 0;
        uint8_t sustainLevel = 15;
        uint8_t sustainRate = 0;
        uint16_t sustainMode = 0;
        uint8_t releaseRate = 0;
        uint16_t releaseMode = 0;
        uint8_t volume = 127;
        uint8_t pan = 64;
        uint16_t sampleIndex = 0;
        // Version 2+ records (sub_1844 -> struct +22/+24/+26; sub_1CD4 prints them as mBus /
        // mBusMode / mSurround). mBus picks the SPU2 core (0 either, 1 core 0, 2 core 1), mBusMode
        // the voice's mix switches (loc_5564: 0 dry, 1 effect only, 2 dry + effect, 3 neither,
        // other dry + effect). Version 1 zones keep sub_16A0's defaults: either core, dry.
        uint16_t bus = 0;
        uint16_t busMode = 0;
        uint8_t surround = 0;
    };

    struct Bank
    {
        bool active = false;
        bool loaded = false;
        uint16_t id = 0;
        uint8_t volume = 100;
        uint16_t instrumentCount = 0;
        uint32_t spu2Base = 0;
        uint32_t spu2Size = 0;
        std::vector<Instrument> instruments;
        std::vector<Zone> zones;
        std::vector<Sample> samples;
        std::vector<uint8_t> adpcm;
    };

    struct Channel
    {
        int32_t bank = -1;       // slot index, not bank id
        int32_t instrument = -1; // index into that bank's instruments
        uint8_t volume = 100;    // CC 7
        uint8_t expression = 100; // CC 17 - Harmonix uses 17, not the General MIDI 11
        uint8_t pan = 64;        // CC 10
        int8_t bendCoarse = 0;   // semitones, from pitch bend
        int8_t bendFine = 0;     // cents
        // Session 18, from SYNTH_S.IRX's own controller switch (sub_A10). The transpose that
        // sub_2498's pitch sums is byte 13 of the module's channel, which CC 91 sets through
        // (1228800 * v / 0x3FFF - 4800) / 100 - whole semitones, 64 = none. CC 13 was taken for it
        // here; CC 13 actually sets +28, which makes a note-on release the channel first (mono).
        int8_t cc91 = 0;         // CC 91, semitones
        uint8_t mono = 0;        // CC 13
        // CC 82 <controller> / CC 83 <controller>: whether a change of that controller reaches
        // voices ALREADY SOUNDING (bytes 32-36 of the module's channel; sub_4798 / sub_521C retune,
        // sub_4418 re-levels). Otherwise a change only affects notes started after it. ALL FIVE ARE
        // LIVE BY DEFAULT - the module's channel init (sub_2114) and CC 121 (sub_2808) both set
        // them to 127 - so on the console a held note follows every bend and fade.
        uint8_t live = 0x1Fu;
        // CC 93 -> byte 15 (sub_533C), CC 94 -> u16 16 (sub_5360): the channel's own bus mode and
        // bus. Bus mode 4 - the channel init (sub_2114) and CC 121's default - defers both to the
        // zone (note-on in sub_3574 / sub_59D8).
        uint8_t busMode = 4u;
        uint16_t bus = 0u;
        // Session 21. CC 16 -> byte 14 (sub_50A0): the voice-stealing priority (lower is taken
        // first; 10 at init and CC 121). CC 19 -> +24 (sub_50EC): each zone plays as TWO voices,
        // hard left and hard right. CC 18 -> +20 (sub_50C4): those voices' pitch wobbles by two
        // 200-step tables the module's tick walks (sub_2D28) - not modelled; it is reported once
        // if a song ever turns it on (Amplitude's never have, in every census so far).
        uint8_t priority = 10u;
        uint8_t stereoPair = 0u;
        uint8_t detune = 0u;
    };

    static constexpr uint8_t kLivePan = 1u, kLiveBend = 2u, kLiveVolume = 4u, kLiveExpression = 8u,
                             kLiveCc91 = 16u;

    // Every voice the synth started, recent first to be overwritten, with what its pitch and level
    // are derived from - so a live controller change can recompute them exactly as the module
    // does. Released voices stay: the module re-writes a voice in its release too (states 1-3).
    // Handles of voices that have ended or been stolen are ignored by the mixer.
    struct TrackedVoice
    {
        int32_t handle = -1;
        uint8_t channel = 0;
        uint8_t note = 0;
        uint8_t velocity = 0;
        // The zone's own values (the voice keeps a pointer to its zone, +28).
        uint8_t baseKey = 60;
        int8_t zoneTranspose = 0;
        int8_t zoneFine = 0;
        uint8_t zoneVolume = 127;
        uint8_t zonePan = 64;
        uint8_t zoneSurround = 0;
        uint16_t sampleRate = 44100u;
        // The bank and instrument it started with - a re-level or retune reads the CHANNEL's
        // current ones (sub_42F0 / sub_4698), falling back to these if the channel has none.
        int32_t bank = -1;
        int32_t instrument = -1;
    };
    static constexpr uint32_t kTrackedVoices = 256u;
    std::array<TrackedVoice, kTrackedVoices> tracked{};
    uint32_t trackedNext = 0;

    struct ActiveNote
    {
        bool used = false;
        uint8_t channel = 0;
        uint8_t note = 0;
        uint32_t count = 0;
        uint64_t serial = 0;
        // Mixer frame the note starts at. Events are handled when their batch ARRIVES but land at
        // their DUE frame, so a note-off must not reach a note that only starts after it.
        uint64_t startFrame = 0;
        int32_t voices[kMaxVoicesPerNote]{};
    };

    // An event's effective frame: its due frame, or now for an immediate one.
    static uint64_t effectiveFrame(uint64_t dueFrame)
    {
        return dueFrame != 0u ? dueFrame : ps2AudioMixer().framesNow();
    }

    uint64_t noteSerial = 0;

    std::array<Bank, kBankSlots> banks;
    std::array<Channel, kMidiChannels> channels;
    std::array<ActiveNote, kMaxActiveNotes> active;

    // Append-only: the audio thread holds raw pointers into these, so nothing here is ever freed
    // or reallocated. A whole song's sample set is on the order of a megabyte.
    std::deque<std::vector<int16_t>> arena;

    // The bank and instrument a live update reads: the channel's current ones (sub_42F0 / sub_4698
    // look them up afresh), else the voice's own.
    const Instrument *liveInstrument(const TrackedVoice &v, const Channel &state, const Bank *&bank) const
    {
        int32_t b = state.bank, i = state.instrument;
        if (b < 0 || i < 0 || static_cast<size_t>(i) >= banks[b].instruments.size())
        {
            b = v.bank;
            i = v.instrument;
        }
        if (b < 0 || i < 0 || static_cast<size_t>(i) >= banks[b].instruments.size())
            return nullptr;
        bank = &banks[b];
        return &banks[b].instruments[i];
    }

    // sub_4698: a voice's pitch register under the channel's current bend / CC 91.
    uint16_t livePitch(const TrackedVoice &v, const Channel &state) const
    {
        const Bank *bank = nullptr;
        const Instrument *instrument = liveInstrument(v, state, bank);
        const int32_t semitones = state.bendCoarse + (instrument ? instrument->transpose : 0) + v.zoneTranspose + state.cc91;
        const int32_t cents = state.bendFine + (instrument ? instrument->fineTranspose : 0) + v.zoneFine;
        return voicePitch(v.note, v.baseKey, semitones, cents, v.sampleRate);
    }

    // sub_2498 - or, with PS2X_SYNTH_PITCH=float, the pre-session-21 equal-temperament maths
    // (cents as hundredths, not libsd's 128ths), for an A/B.
    uint16_t voicePitch(uint8_t note, uint8_t baseKey, int32_t semitones, int32_t cents, uint32_t sampleRate) const
    {
        if (!floatPitch)
            return sdVoicePitch(note, baseKey, semitones, cents, sampleRate);
        const int32_t total = static_cast<int32_t>(note) - baseKey + semitones;
        double ratio = std::pow(2.0, (static_cast<double>(total) + cents / 100.0) / 12.0);
        ratio = std::min(ratio, 16383.0 / 4096.0);
        return static_cast<uint16_t>(std::lround(ratio * 4096.0 * sampleRate / 48000.0));
    }

    // sub_42F0: a voice's VOLL/VOLR under the channel's current CC 7 / CC 17 / pan. Unlike note-on
    // it takes the plain pan sum (no 'r' centring, no CC 19 hard pan) and inverts a surround zone
    // whatever 's' said.
    void liveVolume(const TrackedVoice &v, const Channel &state, uint16_t &left, uint16_t &right) const
    {
        const Bank *bank = nullptr;
        const Instrument *instrument = liveInstrument(v, state, bank);
        const uint8_t pan = sdPan(state.pan, instrument ? instrument->pan : 64u, v.zonePan);
        sdVoiceVolume(v.velocity, bank ? bank->volume : 0u, instrument ? instrument->volume : 0u, v.zoneVolume,
                      state.volume, state.expression, pan, surroundZones && v.zoneSurround != 0u, left, right);
    }

    void retune(uint8_t channel, uint64_t dueFrame)
    {
        for (const TrackedVoice &v : tracked)
        {
            if (v.handle >= 0 && v.channel == channel)
                ps2AudioMixer().setVoicePitch(v.handle, livePitch(v, channels[channel]), dueFrame);
        }
    }

    void relevel(uint8_t channel, uint64_t dueFrame)
    {
        for (const TrackedVoice &v : tracked)
        {
            if (v.handle < 0 || v.channel != channel)
                continue;
            uint16_t left = 0, right = 0;
            liveVolume(v, channels[channel], left, right);
            ps2AudioMixer().setVoiceVolume(v.handle, left, right, dueFrame);
        }
    }

    bool flatPan = false;
    // 's' (sub_2520): byte_151E7 = (value != 1) - 0 at load, so a zone's surround inversion is ON
    // until the game sends 's 0'. `surroundZones` = false (PS2X_SYNTH_SURROUND=0) never inverts.
    bool surround = true;
    bool surroundZones = true;
    bool floatPitch = false;
    bool detuneReported = false;
    uint32_t noteSerialIrx = 0; // dword_151EC: once per note-on, the stealing age
    bool enabled = true;
    bool trace = false;
    // PS2X_SYNTH_CC_TRACE=1 (TEMP diag, session 18): every CC 13/82/83/91 and pitch bend with its
    // mixer time, and a per-controller census - the Slo-Mo stutter hunt.
    bool ccTrace = false;
    // PS2X_SYNTH_NOTE_TRACE=1 (TEMP diag, session 20, the silent Freestyle): every note-on with its
    // bank, program, zone and resolved SPU2 routing, and every note-on that is dropped.
    bool noteTrace = false;
    uint32_t noteTraceBudget = 0;
    uint32_t ccTraceBudget = 0;
    uint64_t ccCount[128]{};
    uint64_t ccNextCensusFrame = 0;
    bool immediate = false;
    uint32_t traceBudget = 0;
    // (PS2X_SYNTH_GAIN is gone, session 21: the voices' levels are now the module's own integer
    // registers, sub_2330 exactly; #184 had already measured the old float gain at 1.0.)
    // Fixed extra latency on top of framesNow() (which already never schedules into the past).
    // PS2X_SYNTH_LATENCY_MS; 0 by default - the batch's own delays are the only offsets.
    double latencyMs = 0.0;
    mutable std::mutex statsMutex;
    Stats counters;

    // The SPU2 effect units (session 20). SYNTH_S.IRX keeps a sceSdEffectAttr per core (unk_15260)
    // that CC 75-79 on MIDI channel 1 (core 0) / 2 (core 1) fill (sub_5A10): 75 the mode (| CLEAR),
    // 76/77 the depth through word table 0x9B00 - also written to EVOL at once - 78 the delay, 79
    // the feedback. 75/78/79 mark it dirty and the module's effect thread (sub_5880) then applies
    // BOTH cores' attributes and clears their work areas.
    Spu2Reverb::Attr effects[2];

    static int16_t effectDepth(uint8_t value)
    {
        // word_9B00: -32768 + 516 v below 64, 0 at 64, 516 (v - 64) + 256 above - negative depths
        // invert the effect's phase.
        if (value < 64u)
            return static_cast<int16_t>(-32768 + 516 * static_cast<int32_t>(value));
        if (value == 64u)
            return 0;
        return static_cast<int16_t>(516 * (static_cast<int32_t>(value) - 64) + 256);
    }

    void applyEffects(uint64_t dueFrame)
    {
        for (uint32_t core = 0; core < 2u; ++core)
            ps2AudioMixer().setEffect(core, effects[core], dueFrame);
    }

    // sub_2A3C (the 't' command, and the module's init): effects off and cleared, the mix switches
    // SYNTH_S.IRX sets - core 0 voices and input to dry and effect, core 1 likewise plus core 0's
    // output into its dry path.
    void resetSpu2(uint64_t dueFrame)
    {
        for (Spu2Reverb::Attr &attr : effects)
        {
            attr = Spu2Reverb::Attr{};
            attr.clear = true;
        }
        applyEffects(dueFrame);
        ps2AudioMixer().setMixSwitches(0u, 0x0FF0u, dueFrame);
        ps2AudioMixer().setMixSwitches(1u, 0x0FFCu, dueFrame);
        // ... and MVOLL/R 0x3FFF on both cores (sceSdSetParam 0x980 / 0xA80).
        for (uint32_t core = 0; core < 2u; ++core)
            ps2AudioMixer().setCoreVolume(core, PS2AudioMixer::CoreVolume::Master, 3u, 0x3FFFu, dueFrame);
        if (ccTrace)
            std::fprintf(stderr, "[synth-fx] t=%.3f SPU2 init: effects off, MMIX 0xFF0/0xFFC\n",
                         static_cast<double>(effectiveFrame(dueFrame)) / ps2AudioMixer().sampleRate());
    }

    void effectController(uint8_t channel, uint8_t controller, uint8_t value, uint64_t dueFrame)
    {
        if (channel != 1u && channel != 2u)
            return;
        const uint32_t core = channel - 1u;
        Spu2Reverb::Attr &attr = effects[core];
        switch (controller)
        {
        case 0x4Bu:
            attr.mode = value;
            attr.clear = true; // | 0x100
            break;
        case 0x4Cu:
            attr.depthLeft = effectDepth(value);
            ps2AudioMixer().setEffectVolume(core, attr.depthLeft, attr.depthRight, dueFrame);
            return;
        case 0x4Du:
            attr.depthRight = effectDepth(value);
            ps2AudioMixer().setEffectVolume(core, attr.depthLeft, attr.depthRight, dueFrame);
            return;
        case 0x4Eu:
            attr.delay = value;
            break;
        case 0x4Fu:
            attr.feedback = value;
            break;
        default:
            return;
        }
        if (attr.mode >= Spu2Reverb::ModeCount)
            return; // sceSdSetEffectAttr refuses it (-100)
        applyEffects(dueFrame);
        if (ccTrace)
            std::fprintf(stderr, "[synth-fx] t=%.3f core %u: mode %u depth %d/%d delay %u feedback %u\n",
                         static_cast<double>(effectiveFrame(dueFrame)) / ps2AudioMixer().sampleRate(), core,
                         attr.mode, attr.depthLeft, attr.depthRight, attr.delay, attr.feedback);
    }

    Impl()
    {
        enabled = !envFlag("PS2X_SYNTH_OFF");
        trace = envFlag("PS2X_SYNTH_TRACE");
        traceBudget = trace ? 4000u : 0u;
        immediate = envFlag("PS2X_SYNTH_IMMEDIATE");
        ccTrace = envFlag("PS2X_SYNTH_CC_TRACE");
        noteTrace = envFlag("PS2X_SYNTH_NOTE_TRACE");
        noteTraceBudget = noteTrace ? 200000u : 0u;
        ccTraceBudget = ccTrace ? 20000u : 0u;
        latencyMs = envFloat("PS2X_SYNTH_LATENCY_MS", 0.0f);
        {
            const char *pitch = std::getenv("PS2X_SYNTH_PITCH");
            floatPitch = pitch != nullptr && std::strcmp(pitch, "float") == 0;
            const char *zones = std::getenv("PS2X_SYNTH_SURROUND");
            surroundZones = !(zones != nullptr && *zones == '0');
        }
    }

    void clear()
    {
        for (Bank &bank : banks)
            bank = Bank{};
        for (Channel &channel : channels)
            channel = Channel{};
        for (ActiveNote &note : active)
            note = ActiveNote{};
        std::lock_guard<std::mutex> lock(statsMutex);
        counters = Stats{};
    }

    void dispatch(uint32_t function, const uint8_t *data, uint32_t size, uint32_t depth);
    void handleMidi(const uint8_t *data, uint32_t size);
    void midiEvent(uint8_t status, uint8_t data1, uint8_t data2, uint64_t dueFrame);
    void noteOn(uint8_t channel, uint8_t note, uint8_t velocity, uint64_t dueFrame);
    void noteOff(uint8_t channel, uint8_t note, uint64_t dueFrame);
    void allNotesOff(uint8_t channel, uint64_t dueFrame);
    void resetControllers(uint8_t channel, uint64_t dueFrame);
    Sample *resolveSample(Bank &bank, uint16_t index);
};

namespace
{
    // The module reads instrument records as eight raw bytes (sub_8CC) and zone records through a
    // scatter (sub_1844); both are laid out here exactly as those functions write them.
    constexpr uint32_t kSdesFieldCount[4] = {0u, 20u, 24u, 25u};
}

void HarmonixSynth::Impl::dispatch(uint32_t function, const uint8_t *data, uint32_t size, uint32_t depth)
{
    {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.commands;
    }

    switch (function)
    {
    case kCommandBatch:
    {
        if (depth >= kMaxBatchDepth)
            break;
        uint32_t offset = 0;
        while (offset + 8u <= size)
        {
            const uint32_t inner = readU32(data, size, offset);
            const uint32_t length = readU32(data, size, offset + 4u);
            const uint32_t payload = offset + 8u;
            if (length > size - payload)
                break;
            dispatch(inner, data + payload, length, depth + 1u);
            offset = payload + length;
        }
        break;
    }
    case kCommandAllocate:
    {
        // 7 * s32 sizes in 64-byte units, negative meaning "keep what the slot has". The module
        // turns these into SPU2 addresses; we only need them to know how big each slot's blob is.
        uint32_t base = 20496u;
        for (uint32_t slot = 0; slot < kBankSlots; ++slot)
        {
            const int32_t request = static_cast<int32_t>(readU32(data, size, slot * 4u));
            Bank &bank = banks[slot];
            if (request >= 0)
                bank.spu2Size = static_cast<uint32_t>(request) << 6u;
            bank.spu2Base = base;
            base += bank.spu2Size;
        }
        break;
    }
    case kCommandBankOn:
    {
        const uint16_t slot = readU16(data, size, 0u);
        if (slot < kBankSlots)
            banks[slot].active = true;
        break;
    }
    case kCommandBankOff:
    {
        const uint16_t slot = readU16(data, size, 0u);
        if (slot >= kBankSlots)
            break;
        for (uint32_t ch = 0; ch < kMidiChannels; ++ch)
        {
            if (channels[ch].bank == static_cast<int32_t>(slot))
            {
                allNotesOff(static_cast<uint8_t>(ch), 0u);
                channels[ch].bank = -1;
                channels[ch].instrument = -1;
            }
        }
        Bank &bank = banks[slot];
        const uint32_t keepBase = bank.spu2Base;
        const uint32_t keepSize = bank.spu2Size;
        bank = Bank{};
        bank.spu2Base = keepBase;
        bank.spu2Size = keepSize;
        break;
    }
    case kCommandUpload:
    {
        const uint16_t slot = readU16(data, size, 0u);
        const uint32_t offset = readU32(data, size, 4u);
        if (slot >= kBankSlots || size <= 8u)
            break;
        const uint32_t bytes = size - 8u;
        if (offset > kMaxBankBytes || bytes > kMaxBankBytes || offset + bytes > kMaxBankBytes)
            break;
        Bank &bank = banks[slot];
        if (bank.adpcm.size() < offset + bytes)
            bank.adpcm.resize(offset + bytes, 0u);
        std::memcpy(bank.adpcm.data() + offset, data + 8u, bytes);
        // New bytes can land under a sample that has already been decoded (a bank reload reuses
        // the slot), so the decoded cache has to go.
        for (Sample &sample : bank.samples)
            sample.decoded = false;
        std::lock_guard<std::mutex> lock(statsMutex);
        counters.uploadBytes += bytes;
        break;
    }
    case kCommandBank:
    {
        const uint16_t slot = readU16(data, size, 0u);
        if (slot >= kBankSlots || size < 8u + 9u)
            break;
        // The chunk body is one record: u32 length, u32 version, then the fields.
        const uint8_t *record = data + 8u;
        const uint32_t recordSize = size - 8u;
        if (readU32(record, recordSize, 4u) != 1u || recordSize < 13u)
            break;
        Bank &bank = banks[slot];
        bank.id = readU16(record, recordSize, 8u);
        bank.volume = record[10];
        bank.instrumentCount = readU16(record, recordSize, 11u);
        bank.loaded = true;
        break;
    }
    case kCommandInstruments:
    {
        const uint16_t slot = readU16(data, size, 0u);
        if (slot >= kBankSlots || size < 8u)
            break;
        Bank &bank = banks[slot];
        bank.instruments.clear();
        uint32_t offset = 8u;
        uint32_t firstZone = 0;
        while (offset + 8u <= size)
        {
            const uint32_t length = readU32(data, size, offset);
            if (length < 4u || offset + 4u + length > size)
                break;
            const uint32_t version = readU32(data, size, offset + 4u);
            const uint8_t *body = data + offset + 8u;
            if (version == 1u && length >= 12u)
            {
                Instrument instrument;
                instrument.program = static_cast<uint16_t>(body[0] | (body[1] << 8));
                instrument.pan = body[2];
                instrument.volume = body[3];
                instrument.transpose = asSigned(body[4]);
                instrument.fineTranspose = asSigned(body[5]);
                instrument.zoneCount = static_cast<uint16_t>(body[6] | (body[7] << 8));
                instrument.firstZone = firstZone;
                firstZone += instrument.zoneCount;
                bank.instruments.push_back(instrument);
            }
            offset += 4u + length;
        }
        break;
    }
    case kCommandZones:
    {
        const uint16_t slot = readU16(data, size, 0u);
        if (slot >= kBankSlots || size < 8u)
            break;
        Bank &bank = banks[slot];
        bank.zones.clear();
        uint32_t offset = 8u;
        while (offset + 8u <= size)
        {
            const uint32_t length = readU32(data, size, offset);
            if (length < 4u || offset + 4u + length > size)
                break;
            const uint32_t version = readU32(data, size, offset + 4u);
            const uint8_t *body = data + offset + 8u;
            const uint32_t fields = version < 4u ? kSdesFieldCount[version] : 0u;
            if (fields != 0u && length >= 4u + fields)
            {
                // The field order is the order sub_1844 copies them in, which is not the struct
                // order: the three u16 modes are interleaved after the transposes.
                Zone zone;
                zone.lowKey = body[0];
                zone.highKey = body[1];
                zone.baseKey = body[2];
                zone.transpose = asSigned(body[3]);
                zone.fineTranspose = asSigned(body[4]);
                zone.attackMode = static_cast<uint16_t>(body[5] | (body[6] << 8));
                zone.sustainMode = static_cast<uint16_t>(body[7] | (body[8] << 8));
                zone.releaseMode = static_cast<uint16_t>(body[9] | (body[10] << 8));
                zone.attackRate = body[11];
                zone.decayRate = body[12];
                zone.sustainLevel = body[13];
                zone.sustainRate = body[14];
                zone.releaseRate = body[15];
                zone.volume = body[16];
                zone.pan = body[17];
                zone.sampleIndex = static_cast<uint16_t>(body[18] | (body[19] << 8));
                if (fields >= 24u)
                {
                    zone.bus = static_cast<uint16_t>(body[20] | (body[21] << 8));
                    zone.busMode = static_cast<uint16_t>(body[22] | (body[23] << 8));
                }
                if (fields >= 25u)
                    zone.surround = body[24];
                bank.zones.push_back(zone);
            }
            offset += 4u + length;
        }
        if (ccTrace) // which cores and mix switches this bank's zones ask for
        {
            std::map<uint32_t, uint32_t> routes;
            uint32_t surroundCount = 0u;
            for (const Zone &zone : bank.zones)
            {
                ++routes[(static_cast<uint32_t>(zone.bus) << 16) | zone.busMode];
                surroundCount += zone.surround != 0u ? 1u : 0u;
            }
            std::fprintf(stderr, "[synth-bus] bank slot %u id %u: %zu zones (%u surround):", slot, bank.id,
                         bank.zones.size(), surroundCount);
            for (const auto &route : routes)
                std::fprintf(stderr, " bus%u/mode%u=%u", route.first >> 16, route.first & 0xFFFFu, route.second);
            std::fprintf(stderr, "\n");
        }
        break;
    }
    case kCommandSamples:
    {
        const uint16_t slot = readU16(data, size, 0u);
        if (slot >= kBankSlots || size < 8u)
            break;
        Bank &bank = banks[slot];
        bank.samples.clear();
        uint32_t offset = 8u;
        while (offset + 8u <= size)
        {
            const uint32_t length = readU32(data, size, offset);
            if (length < 4u || offset + 4u + length > size)
                break;
            const uint32_t version = readU32(data, size, offset + 4u);
            const uint8_t *body = data + offset + 8u;
            if (version == 1u && length >= 18u)
            {
                Sample sample;
                sample.sampleRate = static_cast<uint16_t>(body[0] | (body[1] << 8));
                if (sample.sampleRate == 0u)
                    sample.sampleRate = 44100u;
                std::memcpy(&sample.offset, body + 10, sizeof(sample.offset));
                bank.samples.push_back(sample);
            }
            offset += 4u + length;
        }
        break;
    }
    case kCommandMidi:
        handleMidi(data, size);
        break;
    case kCommandFlatPan:
    {
        // sub_2514: byte_151E6 = (value == 1) - "mono": every note-on pans to the centre.
        const bool value = readU32(data, size, 0u) == 1u;
        std::fprintf(stderr, "[synth] 'r' %u: note-on pan %s\n", value ? 1u : 0u, value ? "centred (mono)" : "normal");
        flatPan = value;
        break;
    }
    case kCommandSurround:
    {
        // sub_2520: byte_151E7 = (value == 1) ^ 1 - 's 1' turns the surround zones' inversion on
        // at note-on, 's 0' off (live re-levels invert regardless: sub_42F0 passes the zone flag).
        const bool value = readU32(data, size, 0u) == 1u;
        std::fprintf(stderr, "[synth] 's' %u: surround zones %s at note-on\n", value ? 1u : 0u,
                     value ? "inverted" : "plain");
        surround = value;
        break;
    }
    case kCommandInit:
    case kCommandSpu2Init:
        resetSpu2(0u); // both reach sub_2A3C
        break;
    default:
        break;
    }
}

void HarmonixSynth::Impl::handleMidi(const uint8_t *data, uint32_t size)
{
    // Events are {status, data1, data2, delay}. SYNTH_S.IRX's queue (`sub_10DC`, session 16,
    // AMPLITUDE_RECOMP.md 4 #147) reads the IOP clock ONCE per batch and queues every event at
    //     batchTime + 36863 * delay        (36863 IOP clocks = 1 ms)
    // - each delay is its own offset from the batch's ARRIVAL, not from the previous event and not
    // from the end of the previous batch. The old ladder here did both of those: it summed the
    // delays within a batch and started each batch where the last one's deltas ended, so the game's
    // look-ahead accumulated batch after batch until the schedule sat ~2 s ahead of the audio clock
    // (its clamp) - music heard up to 2 s late, squeezed back whenever the clamp bit.
    //
    // Session 23: the game sends each frame's notes 10-39 ms ahead (PS2X_LATENCY_STATS histogram:
    // almost none under 10 ms), so on the console they sound exactly on time. Ours reach the speaker
    // our output path's latency later; played that much EARLIER, they arrive when the console's
    // would have. PS2X_AUDIO_COMPENSATE_MS sets it (0 = off); by default the output path's latency
    // less 1 ms (the console's own DAC and TV), at most 10 ms - the least look-ahead the game gives,
    // so every note moves by the same amount and none is pulled out of rhythm.
    const uint32_t rate = ps2AudioMixer().sampleRate();
    const double base = static_cast<double>(ps2AudioMixer().framesNow()) + latencyMs * 0.001 * rate;
    static const double s_fixedCompensation = []()
    {
        const char *value = std::getenv("PS2X_AUDIO_COMPENSATE_MS");
        return (value != nullptr && *value != 0) ? std::max(0.0, std::atof(value)) : -1.0;
    }();
    const double compensationMs = s_fixedCompensation >= 0.0
                                      ? s_fixedCompensation
                                      : std::clamp(ps2AudioMixer().outputPathLatencyMs() - 1.0, 0.0, 10.0);
    uint32_t maxDelayMs = 0;
    uint32_t events = 0;
    for (uint32_t offset = 0; offset + 4u <= size; offset += 4u)
    {
        const uint32_t delayMs = data[offset + 3u];
        maxDelayMs = std::max(maxDelayMs, delayMs);
        const double aheadMs = std::max(0.0, static_cast<double>(delayMs) - compensationMs);
        const double frame = base + aheadMs * 0.001 * static_cast<double>(rate);
        if (traceBudget > 0u)
        {
            --traceBudget;
            const uint32_t ch = data[offset] & 0x0Fu;
            std::fprintf(stderr, "[synth] ev %02X %02X %02X +%ums ch=%u bank=%d inst=%d\n",
                         data[offset], data[offset + 1u], data[offset + 2u], data[offset + 3u],
                         ch, channels[ch].bank, channels[ch].instrument);
        }
        latency::midiEvent(data[offset], data[offset + 1u], data[offset + 2u], delayMs);
        midiEvent(data[offset], data[offset + 1u], data[offset + 2u],
                  immediate ? 0u : static_cast<uint64_t>(frame));
        ++events;
    }
    std::lock_guard<std::mutex> lock(statsMutex);
    counters.midiEvents += events;
    counters.maxDelayMs = std::max(counters.maxDelayMs, maxDelayMs);
}

void HarmonixSynth::Impl::midiEvent(uint8_t status, uint8_t data1, uint8_t data2, uint64_t dueFrame)
{
    if ((status & 0xF0u) == 0xF0u)
        return;
    const uint8_t channel = status & 0x0Fu;
    Channel &state = channels[channel];

    if (ccTrace) // TEMP diag (session 18)
    {
        const uint32_t rate = ps2AudioMixer().sampleRate();
        const uint64_t at = dueFrame != 0u ? dueFrame : ps2AudioMixer().framesNow();
        if ((status & 0xF0u) == 0xB0u)
            ++ccCount[data1 & 0x7Fu];
        const bool interesting = (status & 0xF0u) == 0xE0u ||
                                 ((status & 0xF0u) == 0xB0u &&
                                  (data1 == 13u || data1 == 0x52u || data1 == 0x53u || data1 == 0x5Bu ||
                                   (data1 >= 0x4Bu && data1 <= 0x4Fu) || data1 == 0x5Du || data1 == 0x5Eu));
        if (interesting && ccTraceBudget > 0u)
        {
            --ccTraceBudget;
            std::fprintf(stderr, "[synth-cc] t=%.3f ch=%u %02X %02X %02X live=%02X\n",
                         static_cast<double>(at) / rate, channel, status, data1, data2, state.live);
        }
        if (at >= ccNextCensusFrame)
        {
            ccNextCensusFrame = at + 30ull * rate;
            std::fprintf(stderr, "[synth-cc] census t=%.1f:", static_cast<double>(at) / rate);
            for (uint32_t cc = 0; cc < 128u; ++cc)
            {
                if (ccCount[cc] != 0u)
                    std::fprintf(stderr, " cc%u=%llu", cc, static_cast<unsigned long long>(ccCount[cc]));
            }
            std::fprintf(stderr, "\n");
        }
    }

    switch (status & 0xF0u)
    {
    case 0x80u:
        noteOff(channel, data1, dueFrame);
        break;
    case 0x90u:
        if (data2 == 0u)
            noteOff(channel, data1, dueFrame);
        else
            noteOn(channel, data1, data2, dueFrame);
        break;
    case 0xB0u:
        switch (data1)
        {
        case 0u: // bank select, by bank id rather than slot
        {
            state.bank = -1;
            for (uint32_t slot = 0; slot < kBankSlots; ++slot)
            {
                if (banks[slot].active && banks[slot].loaded && banks[slot].id == data2)
                {
                    state.bank = static_cast<int32_t>(slot);
                    break;
                }
            }
            state.instrument = -1;
            break;
        }
        // Volume, pan and expression reach sounding voices only when live (sub_45C0, sub_4554,
        // sub_462C: store if changed, then sub_4418 re-levels the channel).
        case 7u:
            if (state.volume != data2)
            {
                state.volume = data2;
                if (state.live & kLiveVolume)
                    relevel(channel, dueFrame);
            }
            break;
        case 10u:
            if (state.pan != data2)
            {
                state.pan = data2;
                if (state.live & kLivePan)
                    relevel(channel, dueFrame);
            }
            break;
        case 13u:
            state.mono = data2;
            break;
        case 16u: // sub_50A0: the channel's voice priority (stealing)
            state.priority = data2;
            break;
        case 18u: // sub_50C4: pitch wobble on the voices - not modelled (see Channel)
            state.detune = data2;
            if (data2 != 0u && !detuneReported)
            {
                detuneReported = true;
                std::fprintf(stderr, "[synth] CC 18 (detune LFO) %u on channel %u: not modelled\n", data2, channel);
            }
            break;
        case 19u: // sub_50EC: every zone as a hard-left + hard-right voice pair
            state.stereoPair = data2;
            break;
        case 17u:
            if (state.expression != data2)
            {
                state.expression = data2;
                if (state.live & kLiveExpression)
                    relevel(channel, dueFrame);
            }
            break;
        case 0x52u: // CC 82 <controller>: make it live (loc_513C with 127) ...
        case 0x53u: // CC 83 <controller>: ... or not (with 0)
        {
            uint8_t bit = 0u;
            switch (data2)
            {
            case 10u: bit = kLivePan; break;
            case 0xE0u: bit = kLiveBend; break;
            case 7u: bit = kLiveVolume; break;
            case 17u: bit = kLiveExpression; break;
            case 0x5Bu: bit = kLiveCc91; break;
            default: break;
            }
            if (data1 == 0x52u)
                state.live |= bit;
            else
                state.live &= static_cast<uint8_t>(~bit);
            break;
        }
        case 0x5Bu: // CC 91 (sub_521C): the transpose; retunes sounding voices when live, changed or not
            state.cc91 = static_cast<int8_t>((1228800 * static_cast<int32_t>(data2) / 0x3FFF - 4800) / 100);
            if (state.live & kLiveCc91)
                retune(channel, dueFrame);
            break;
        case 0x4Bu: // CC 75-79 on channels 1/2: the SPU2 effect units (sub_5A10)
        case 0x4Cu:
        case 0x4Du:
        case 0x4Eu:
        case 0x4Fu:
            effectController(channel, data1, data2, dueFrame);
            break;
        case 0x5Du: // CC 93 (sub_533C): the channel's bus mode; 4 = each zone's own
            state.busMode = data2;
            break;
        case 0x5Eu: // CC 94 (sub_5360): the channel's bus (core), used unless the bus mode is 4
            state.bus = data2;
            break;
        case 0x79u:
            resetControllers(channel, dueFrame);
            break;
        case 0x7Bu:
            allNotesOff(channel, dueFrame);
            break;
        default:
            break;
        }
        break;
    case 0xC0u:
    {
        state.instrument = -1;
        if (state.bank >= 0)
        {
            const Bank &bank = banks[state.bank];
            for (uint32_t i = 0; i < bank.instruments.size(); ++i)
            {
                if (bank.instruments[i].program == data1)
                {
                    state.instrument = static_cast<int32_t>(i);
                    break;
                }
            }
        }
        break;
    }
    case 0xE0u:
    {
        // sub_A10: +-2400 cents across the 14-bit range, split into semitones and cents. sub_4798
        // stores it if it changed and, when the bend is live, retunes the channel's voices.
        const int32_t cents = 4800 * static_cast<int32_t>(data1 | (data2 << 7)) / 0x3FFF - 2400;
        const int8_t coarse = static_cast<int8_t>(cents / 100);
        const int8_t fine = static_cast<int8_t>(cents % 100);
        if (state.bendCoarse != coarse || state.bendFine != fine)
        {
            state.bendCoarse = coarse;
            state.bendFine = fine;
            if (state.live & kLiveBend)
                retune(channel, dueFrame);
        }
        break;
    }
    default:
        break;
    }
}

void HarmonixSynth::Impl::resetControllers(uint8_t channel, uint64_t dueFrame)
{
    // sub_2808: each controller through its own setter - so a live one updates what is sounding -
    // then all five live again. CC 13's mono flag is left as it was, as the module leaves it.
    Channel &state = channels[channel];
    bool level = false;
    bool pitch = false;
    if (state.pan != 64u)
    {
        state.pan = 64u;
        level = level || (state.live & kLivePan) != 0u;
    }
    if (state.volume != 100u)
    {
        state.volume = 100u;
        level = level || (state.live & kLiveVolume) != 0u;
    }
    if (state.expression != 100u)
    {
        state.expression = 100u;
        level = level || (state.live & kLiveExpression) != 0u;
    }
    state.cc91 = 0;
    pitch = (state.live & kLiveCc91) != 0u; // sub_521C retunes whether or not it changed
    if (state.bendCoarse != 0 || state.bendFine != 0)
    {
        state.bendCoarse = 0;
        state.bendFine = 0;
        pitch = pitch || (state.live & kLiveBend) != 0u;
    }
    state.live = 0x1Fu;
    state.busMode = 4u; // sub_2808: sub_533C(ch, 4), sub_5360(ch, 0)
    state.bus = 0u;
    state.priority = 10u; // sub_50A0(ch, 10), sub_50C4(ch, 0), sub_50EC(ch, 0)
    state.detune = 0u;
    state.stereoPair = 0u;
    if (level)
        relevel(channel, dueFrame);
    if (pitch)
        retune(channel, dueFrame);
}

HarmonixSynth::Impl::Sample *HarmonixSynth::Impl::resolveSample(Bank &bank, uint16_t index)
{
    if (index >= bank.samples.size())
        return nullptr;
    Sample &sample = bank.samples[index];
    if (sample.decoded)
        return sample.pcm != nullptr ? &sample : nullptr;

    sample.decoded = true;
    sample.pcm = nullptr;
    sample.frames = 0;
    if (sample.offset >= bank.adpcm.size())
        return nullptr;

    arena.emplace_back();
    std::vector<int16_t> &pcm = arena.back();
    const ps2_vag::BlockResult decoded =
        ps2_vag::decodeBlocks(bank.adpcm.data(), static_cast<uint32_t>(bank.adpcm.size()),
                              sample.offset, 0xFFFFFFFFu, pcm);
    if (pcm.empty())
    {
        arena.pop_back();
        return nullptr;
    }
    uint32_t loopStart = decoded.loopStart;
    if (decoded.looped && loopStart < pcm.size() && pcm.size() - loopStart <= (1u << 20))
    {
        // Session 21: the SPU2's decoder carries its predictor history across the loop jump, so
        // the second time round the loop body decodes from the END's history, not from whatever
        // preceded the loop-start block. Decode further passes until one ends with the history it
        // started with (from then on every pass is identical) and loop that one.
        int16_t s1 = decoded.s1, s2 = decoded.s2;
        for (uint32_t pass = 0; pass < 4u; ++pass)
        {
            const size_t bodyStart = pcm.size();
            const ps2_vag::BlockResult again =
                ps2_vag::decodeBlocks(bank.adpcm.data(), static_cast<uint32_t>(bank.adpcm.size()),
                                      decoded.loopStartByte, 0xFFFFFFFFu, pcm, true, s1, s2);
            if (pcm.size() == bodyStart)
                break;
            loopStart = static_cast<uint32_t>(bodyStart);
            if (again.s1 == s1 && again.s2 == s2)
                break;
            s1 = again.s1;
            s2 = again.s2;
        }
    }
    sample.pcm = pcm.data();
    sample.frames = static_cast<uint32_t>(pcm.size());
    sample.loopStart = loopStart;
    sample.loop = decoded.looped;
    std::lock_guard<std::mutex> lock(statsMutex);
    ++counters.samplesDecoded;
    counters.decodedFrames += sample.frames;
    return &sample;
}

void HarmonixSynth::Impl::noteOn(uint8_t channel, uint8_t note, uint8_t velocity, uint64_t dueFrame)
{
    {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.notesOn;
    }
    Channel &state = channels[channel];
    const double traceAt = noteTrace ? static_cast<double>(effectiveFrame(dueFrame)) / ps2AudioMixer().sampleRate() : 0.0;
    if (state.bank < 0 || state.instrument < 0)
    {
        if (noteTrace && noteTraceBudget > 0u)
        {
            --noteTraceBudget;
            std::fprintf(stderr, "[synth-note] t=%.3f ch=%u note=%u vel=%u DROPPED: bank slot %d instrument %d\n",
                         traceAt, channel, note, velocity, state.bank, state.instrument);
        }
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.notesDropped;
        return;
    }
    Bank &bank = banks[state.bank];
    if (static_cast<size_t>(state.instrument) >= bank.instruments.size())
    {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.notesDropped;
        return;
    }
    const Instrument instrument = bank.instruments[state.instrument];
    // CC 13 non-zero: sub_3574 calls sub_5388 (the CC 0x7B path) on the channel first.
    if (state.mono != 0u)
        allNotesOff(channel, dueFrame);

    ActiveNote *slot = nullptr;
    for (ActiveNote &candidate : active)
    {
        if (!candidate.used)
        {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr)
    {
        // Every slot is busy. Release the oldest note rather than start one we could never stop -
        // an unreleasable looping sample would play for the rest of the run.
        ActiveNote *oldest = &active[0];
        for (ActiveNote &candidate : active)
        {
            if (candidate.used && candidate.serial < oldest->serial)
                oldest = &candidate;
        }
        for (uint32_t i = 0; i < oldest->count; ++i)
            ps2AudioMixer().noteOff(oldest->voices[i], dueFrame);
        *oldest = ActiveNote{};
        slot = oldest;
    }

    uint32_t started = 0;
    const uint32_t serial = noteSerialIrx;
    const uint32_t last = std::min<uint32_t>(instrument.firstZone + instrument.zoneCount,
                                             static_cast<uint32_t>(bank.zones.size()));
    for (uint32_t z = instrument.firstZone; z < last; ++z)
    {
        const Zone &zone = bank.zones[z];
        if (note < zone.lowKey || note > zone.highKey)
            continue;
        Sample *sample = resolveSample(bank, zone.sampleIndex);
        if (sample == nullptr)
            continue;

        // The registers sub_3574 writes. ADSR1 = AM | AR << 8 | DR << 4 | SL; ADSR2 = the sustain
        // mode (0 linear up, 1 linear down, 2 exponential up, 3 exponential down, anything else
        // 0xFFFF - every bit) | SR << 6 | RM | RR.
        const uint16_t adsr1 = static_cast<uint16_t>((zone.attackMode != 0u ? 0x8000u : 0u) | ((zone.attackRate & 0x7Fu) << 8) |
                                                     ((zone.decayRate & 0xFu) << 4) | (zone.sustainLevel & 0xFu));
        static constexpr uint16_t kSustainMode[4] = {0x0000u, 0x4000u, 0x8000u, 0xC000u};
        const uint16_t sustainBits = zone.sustainMode < 4u ? kSustainMode[zone.sustainMode] : 0xFFFFu;
        const uint16_t adsr2 = static_cast<uint16_t>(sustainBits | ((zone.sustainRate & 0x7Fu) << 6) |
                                                     (zone.releaseMode != 0u ? 0x20u : 0u) | (zone.releaseRate & 0x1Fu));
        // sub_2498: sceSdNote2Pitch over the summed transposes (bend, instrument, zone, CC 91 /
        // bend fine, instrument fine, zone fine), clamped, x the sample's rate / 48000.
        const uint16_t pitch = voicePitch(note, zone.baseKey,
                                          state.bendCoarse + instrument.transpose + zone.transpose + state.cc91,
                                          state.bendFine + instrument.fineTranspose + zone.fineTranspose,
                                          sample->sampleRate);
        // The SPU2 core and mix switches (sub_3574 -> sub_30B0 / sub_59D8): the channel's CC 94 /
        // CC 93 unless its bus mode is 4, the zone's mBus / mBusMode then.
        const bool zoneRouting = state.busMode == 4u;
        const uint16_t bus = zoneRouting ? zone.bus : state.bus;
        const uint16_t busMode = zoneRouting ? zone.busMode : state.busMode;

        // CC 19: the zone twice, pan forced hard left then hard right (sub_3070(0,0,0) = 0,
        // (127,127,127) = 127); 'r' centres everything (64, 64, 64).
        const uint32_t pairs = state.stereoPair != 0u ? 2u : 1u;
        for (uint32_t k = 0; k < pairs; ++k)
        {
            uint8_t pan;
            if (flatPan)
                pan = sdPan(64u, 64u, 64u);
            else if (pairs == 1u)
                pan = sdPan(state.pan, instrument.pan, zone.pan);
            else
                pan = k == 0u ? sdPan(0u, 0u, 0u) : sdPan(127u, 127u, 127u);
            uint16_t volLeft = 0, volRight = 0;
            sdVoiceVolume(velocity, bank.volume, instrument.volume, zone.volume, state.volume, state.expression, pan,
                          surroundZones && surround && zone.surround != 0u, volLeft, volRight);

            PS2AudioMixer::NoteRequest request;
            request.pcm = sample->pcm;
            request.frames = sample->frames;
            request.pcmChannels = 1u;
            request.loopStart = sample->loopStart;
            request.loop = sample->loop;
            request.pitch = pitch;
            request.volLeft = volLeft;
            request.volRight = volRight;
            request.adsr1 = adsr1;
            request.adsr2 = adsr2;
            request.dueFrame = dueFrame;
            request.core = bus == 1u ? 0 : (bus == 2u ? 1 : -1);
            request.dry = busMode != 1u && busMode != 3u;
            request.wet = busMode != 0u && busMode != 3u;
            request.priority = state.priority;
            request.serial = serial;
            if (noteTrace && noteTraceBudget > 0u)
            {
                --noteTraceBudget;
                std::fprintf(stderr,
                             "[synth-note] t=%.3f ch=%u note=%u vel=%u bank=%u prog=%u zone=%u sample=%u "
                             "bus=%u mode=%u (ch %u/%u) -> core %d %s%s vol=%04X/%04X pitch=%04X adsr=%04X/%04X%s\n",
                             traceAt, channel, note, velocity, bank.id, instrument.program, z, zone.sampleIndex, bus,
                             busMode, state.bus, state.busMode, request.core, request.dry ? "dry" : "",
                             request.wet ? "+wet" : "", volLeft, volRight, pitch, adsr1, adsr2,
                             zone.surround != 0u ? " surround" : "");
            }

            const int32_t voice = ps2AudioMixer().noteOn(request);
            if (voice < 0)
                continue;
            ++started;
            TrackedVoice tv;
            tv.handle = voice;
            tv.channel = channel;
            tv.note = note;
            tv.velocity = velocity;
            tv.baseKey = zone.baseKey;
            tv.zoneTranspose = zone.transpose;
            tv.zoneFine = zone.fineTranspose;
            tv.zoneVolume = zone.volume;
            tv.zonePan = zone.pan;
            tv.zoneSurround = zone.surround;
            tv.sampleRate = sample->sampleRate;
            tv.bank = state.bank;
            tv.instrument = state.instrument;
            tracked[trackedNext++ % kTrackedVoices] = tv;
            if (slot != nullptr && slot->count < kMaxVoicesPerNote)
                slot->voices[slot->count++] = voice;
        }
    }
    // dword_151EC: once per note-on that found its instrument, zones or not; wraps at 0x7FFFFFFF.
    if (++noteSerialIrx == 0x7FFFFFFFu)
        noteSerialIrx = 0u;

    if (started == 0u)
    {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.notesDropped;
        return;
    }
    if (slot != nullptr && slot->count != 0u)
    {
        slot->used = true;
        slot->channel = channel;
        slot->note = note;
        slot->serial = ++noteSerial;
        slot->startFrame = effectiveFrame(dueFrame);
    }
    std::lock_guard<std::mutex> lock(statsMutex);
    counters.voicesStarted += started;
}

void HarmonixSynth::Impl::noteOff(uint8_t channel, uint8_t note, uint64_t dueFrame)
{
    {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.notesOff;
    }
    // SYNTH_S.IRX's note-off (sub_3D38) releases ONE note: the oldest (lowest note serial) held
    // instance of that key on the channel - all of its voices, and nothing else. It runs at the
    // event's due time, so a note that only starts later cannot be it. This released EVERY
    // instance at arrival, including a retrigger of the same key scheduled after the note-off:
    // the mixer then cancelled the new note before it sounded - notes went missing in play
    // (session 18, the user's report).
    const uint64_t at = effectiveFrame(dueFrame);
    ActiveNote *oldest = nullptr;
    uint32_t sameKey = 0u;
    for (ActiveNote &candidate : active)
    {
        if (!candidate.used || candidate.channel != channel || candidate.note != note)
            continue;
        ++sameKey;
        if (candidate.startFrame > at)
            continue;
        if (oldest == nullptr || candidate.serial < oldest->serial)
            oldest = &candidate;
    }
    if (sameKey > (oldest != nullptr ? 1u : 0u))
    {
        // TEMP diag: notes the old rule (every instance, at arrival) would have cut or cancelled.
        std::lock_guard<std::mutex> lock(statsMutex);
        counters.notesSpared += sameKey - (oldest != nullptr ? 1u : 0u);
    }
    if (oldest == nullptr)
    {
        std::lock_guard<std::mutex> lock(statsMutex);
        ++counters.notesOffUnmatched;
        return;
    }
    for (uint32_t i = 0; i < oldest->count; ++i)
        ps2AudioMixer().noteOff(oldest->voices[i], dueFrame);
    *oldest = ActiveNote{};
}

void HarmonixSynth::Impl::allNotesOff(uint8_t channel, uint64_t dueFrame)
{
    // Every note of the channel sounding by the event's due time (sub_5388); later ones survive.
    const uint64_t at = effectiveFrame(dueFrame);
    for (ActiveNote &candidate : active)
    {
        if (!candidate.used || candidate.channel != channel || candidate.startFrame > at)
            continue;
        for (uint32_t i = 0; i < candidate.count; ++i)
            ps2AudioMixer().noteOff(candidate.voices[i], dueFrame);
        candidate = ActiveNote{};
    }
}

namespace ps2_synth_regs
{
    uint16_t note2Pitch(uint16_t centerNote, uint16_t centerFine, uint16_t note, int16_t fine)
    {
        return sdNote2Pitch(centerNote, centerFine, note, fine);
    }
    uint16_t voicePitch(uint8_t note, uint8_t baseKey, int32_t semitones, int32_t cents, uint32_t sampleRate)
    {
        return sdVoicePitch(note, baseKey, semitones, cents, sampleRate);
    }
    void voiceVolume(uint32_t velocity, uint32_t bankVolume, uint32_t instrumentVolume, uint32_t zoneVolume,
                     uint32_t channelVolume, uint32_t expression, uint32_t pan, bool invert, uint16_t &left,
                     uint16_t &right)
    {
        sdVoiceVolume(velocity, bankVolume, instrumentVolume, zoneVolume, channelVolume, expression, pan, invert, left,
                      right);
    }
}

HarmonixSynth::HarmonixSynth() : m_impl(new Impl()) {}
HarmonixSynth::~HarmonixSynth() = default;

HarmonixSynth &ps2HarmonixSynth()
{
    static HarmonixSynth synth;
    return synth;
}

void HarmonixSynth::command(uint32_t function, const uint8_t *data, uint32_t size)
{
    // PS2X_SYNTH_OFF=1 takes the whole synth out of the run, so a boot can be A/B'd against it
    // on one binary. The IOP service's status handshake is upstream and unaffected either way.
    if (!m_impl->enabled)
        return;
    if (data == nullptr && size != 0u)
        return;
    m_impl->dispatch(function, data, size, 0u);
}

void HarmonixSynth::reset()
{
    ps2AudioMixer().allNotesOff();
    m_impl->clear();
}

HarmonixSynth::Stats HarmonixSynth::stats() const
{
    std::lock_guard<std::mutex> lock(m_impl->statsMutex);
    Stats copy = m_impl->counters;
    copy.banksActive = 0;
    for (const Impl::Bank &bank : m_impl->banks)
    {
        if (bank.active && bank.loaded)
            ++copy.banksActive;
    }
    return copy;
}

std::string HarmonixSynth::describeBanks() const
{
    std::string text;
    char line[256];
    for (uint32_t slot = 0; slot < kBankSlots; ++slot)
    {
        const Impl::Bank &bank = m_impl->banks[slot];
        if (!bank.loaded && bank.adpcm.empty())
            continue;
        std::snprintf(line, sizeof(line),
                      "  slot %u: id=%u %s vol=%u inst=%zu zones=%zu samples=%zu adpcm=%zuB\n",
                      slot, bank.id, bank.active ? "on " : "off", bank.volume,
                      bank.instruments.size(), bank.zones.size(), bank.samples.size(),
                      bank.adpcm.size());
        text += line;
    }
    return text;
}
