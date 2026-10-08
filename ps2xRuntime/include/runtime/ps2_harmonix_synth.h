#ifndef PS2_HARMONIX_SYNTH_H
#define PS2_HARMONIX_SYNTH_H

// The Harmonix sampler that Amplitude's music actually comes out of.
//
// Amplitude does not stream its songs: every track is MIDI played through a custom SPU2 sampler
// shipped as SYNTH_S.IRX, which is why a track can be muted the instant the player drops it. The
// EE talks to that module over one RPC (sid 0x75433178) whose payloads are literally the chunks
// of a .bnk file plus a MIDI event list, so emulating the module is emulating the instrument.
//
// Commands, from the module's own dispatcher (sub_310):
//   'd' init              {u32 sampleStatusAddr, u32 effectStatusAddr, u8 flag}
//   'f' allocate banks    7 * s32 sizes in 64-byte units; negative keeps the current size
//   'g' bank on           {u16 slot}
//   'h' bank off          {u16 slot}
//   'i' sample upload     {u16 slot, u16 pad, u32 offset} + raw SPU2 ADPCM
//   'j' BANK chunk        {u16 slot, u16 pad, u32 pad} + bank id / volume / instrument count
//   'k' INST chunk        instruments: MIDI program, volume, pan, transpose, zone count
//   'l' SDES chunk        keymap zones: key range, base key, ADSR, volume, pan, sample index
//   'm' SAMP chunk        samples: rate and byte offset into the bank's uploaded ADPCM
//   'n' MIDI events       u32 {status, data1, data2, deltaMilliseconds}
//   'q' batch             {u32 command, u32 length, payload} repeated
//   'r'/'s'               {u32 1/0}: centre every note-on's pan (mono) / surround zones inverted
//   't' SPU2 init
//
// The IOP service keeps answering the status handshake (that is boot-critical and predates this);
// this class only listens in, because the mixer it feeds lives on the runtime side.
//
// Threading: command() runs on the guest thread, which is the mixer's single producer. Decoded
// sample data lives in an append-only arena and is never freed, because the audio thread holds
// raw pointers into it.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// Session 28: how much earlier than the game asks the synth plays its notes (ms) - the output
// path's extra latency, but never more than the least look-ahead the game currently gives its
// notes. Any thread.
double ps2SynthCompensationMs();
// Session 35: that look-ahead alone (ms) - how early notes could be played, before the output path
// and the A/V sync cap it. Any thread.
double ps2SynthLookaheadMs();

class HarmonixSynth
{
public:
    static constexpr uint32_t kBankSlots = 7u;
    static constexpr uint32_t kMidiChannels = 16u;

    HarmonixSynth();
    ~HarmonixSynth();

    // One RPC payload, exactly as the guest sent it. Batches ('q') are unpacked here.
    void command(uint32_t function, const uint8_t *data, uint32_t size);
    void reset();

    struct Stats
    {
        uint64_t commands = 0;
        uint64_t midiEvents = 0;
        uint64_t notesOn = 0;
        uint64_t notesOff = 0;
        uint64_t notesDropped = 0;   // no bank, no instrument, or no zone covered the key
        uint64_t notesOffUnmatched = 0; // a note-off with no sounding instance of its key
        uint64_t notesSpared = 0;       // TEMP diag: instances the pre-session-18 note-off would have killed
        uint64_t voicesStarted = 0;
        uint64_t uploadBytes = 0;
        uint64_t samplesDecoded = 0;
        uint64_t decodedFrames = 0;
        uint32_t banksActive = 0;
        uint32_t maxDelayMs = 0;
    };
    Stats stats() const;
    std::string describeBanks() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

HarmonixSynth &ps2HarmonixSynth();

// The modules' register maths (session 21), exposed for ps2x_tests.
namespace ps2_synth_regs
{
    // LIBSD.IRX sceSdNote2Pitch (sub_3890): 0x1000 = unison; fines in 1/128 semitone.
    uint16_t note2Pitch(uint16_t centerNote, uint16_t centerFine, uint16_t note, int16_t fine);
    // SYNTH_S.IRX sub_2498: the voice's pitch register (cents passed on as libsd fine), x rate / 48000.
    uint16_t voicePitch(uint8_t note, uint8_t baseKey, int32_t semitones, int32_t cents, uint32_t sampleRate);
    // SYNTH_S.IRX sub_2330: VOLL / VOLR from six MIDI levels and a pan (0..127); `invert` = a
    // surround zone (left written as 0x7FFF - L).
    void voiceVolume(uint32_t velocity, uint32_t bankVolume, uint32_t instrumentVolume, uint32_t zoneVolume,
                     uint32_t channelVolume, uint32_t expression, uint32_t pan, bool invert, uint16_t &left,
                     uint16_t &right);
}

#endif
