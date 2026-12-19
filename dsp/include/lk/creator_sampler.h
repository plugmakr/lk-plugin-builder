// LoopKit Creator — sample-playback voice engine (framework-agnostic, RT-safe).
//
// Standalone instrument core. The caller owns the PCM data: a SampleBuffer is
// just a non-owning view (const float* interleaved stereo, frame count,
// sample rate). setSample()/setPad() store the pointer — nothing is copied or
// allocated, and the buffer must stay valid while voices reference it.
//
// SamplePlayer: 16 voices, per-voice start/stop, pitch by semitones (from the
// MIDI note relative to RootNote) or by fixed playback rate, normalized start
// offset, forward/reverse playback, loop with loop points, linear
// interpolation, ADSR amp envelope, gain, velocity scaling, linear pan.
// A sample whose own sample rate differs from the output sample rate is
// compensated (sampleRate / outputSampleRate).
//
// DrumPads: 8-pad drum helper. Pad i is triggered by MIDI note
// baseNote + i. Each pad is a caller-owned SampleBuffer plus root note, gain,
// pan and an optional choke group. Pads are one-shots (no loop).
//
// Positions (voicePosition, start offset, loop points) live in sample frames:
// start offset is a 0..1 fraction of the sample measured along the playback
// direction (reverse 0 = last frame); loop points are 0..1 fractions with an
// exclusive loop end. Loop wrapping (forward) jumps from loopEnd back to
// loopStart; reverse playback wraps from loopStart back to loopEnd.
#pragma once

#include <atomic>
#include <cstdint>

#include "lk/creator_envelope.h"

namespace lk::creator {

// Non-owning view of caller-owned interleaved stereo float32 PCM.
struct SampleBuffer {
  const float* data = nullptr;  // L,R,L,R,... (2 * frames floats)
  int frames = 0;
  double sampleRate = 48000.0;

  bool valid() const noexcept {
    return data != nullptr && frames > 0 && sampleRate > 0.0 && sampleRate <= 1.0e7;
  }
};

// Global parameter table order is the canonical index for setParam/getParam.
// These apply to the main-sample noteOn() path and to the shared voice
// envelope / master gain / velocity response of every voice.
enum class SamplerParam : int {
  RootNote = 0,        // MIDI note that plays at rate 1 in semitone mode (0..127)
  PitchSemitones = 1,  // -48..48 transpose in semitone mode
  PlaybackRate = 2,    // 0.01..8 playback rate in rate mode
  RateMode = 3,        // 0 = semitone pitch from MIDI note, 1 = fixed PlaybackRate
  StartOffset = 4,     // 0..1 start position along the playback direction
  Loop = 5,            // 0/1
  LoopStart = 6,       // 0..1 of sample frames
  LoopEnd = 7,         // 0..1 of sample frames (exclusive), must exceed LoopStart
  Reverse = 8,         // 0/1
  AmpAttack = 9,       // seconds 0..10
  AmpDecay = 10,       // seconds 0..10
  AmpSustain = 11,     // 0..1
  AmpRelease = 12,     // seconds 0..10
  Gain = 13,           // 0..1 master gain
  VelocityScale = 14,  // 0..1, 1 = amplitude proportional to velocity
  Count = 15,
};

inline constexpr int kSamplerParamCount = static_cast<int>(SamplerParam::Count);

// Low-level per-voice description used by DrumPads and direct callers.
// Fields are sanitized/clamped in start(); non-finite values fall back to the
// documented defaults.
struct SampleVoiceSpec {
  const SampleBuffer* sample = nullptr;  // nullptr -> the player's main sample
  int midiNote = 60;
  float velocity = 1.0f;  // 0..1
  int rootNote = 60;
  bool useRate = false;          // true: ignore midi/root, use playbackRate
  float playbackRate = 1.0f;     // 0.01..8
  float pitchSemitones = 0.0f;   // -48..48 (added in semitone mode)
  float startOffset = 0.0f;      // 0..1
  bool loop = false;
  float loopStart = 0.0f;        // 0..1
  float loopEnd = 1.0f;          // 0..1 (exclusive)
  bool reverse = false;
  float gain = 1.0f;             // 0..4 (per-voice/slot gain)
  float pan = 0.0f;              // -1..1 linear balance
  int chokeGroup = 0;            // 0 = none
};

class SamplePlayer {
 public:
  static constexpr int kMaxVoices = 16;
  static constexpr double kMinSampleRate = 8000.0;
  static constexpr double kMaxSampleRate = 192000.0;

  SamplePlayer() noexcept;

  // Pass once before processing. Returns false on an unsupported sample rate
  // (the previous prepared state is kept). Allocates nothing.
  bool prepare(double sampleRate);
  // Stops all voices, clears envelope state. Keeps params and the main sample.
  void reset() noexcept;

  // Stores a non-owning view of the caller's main sample (no copy). Passing a
  // default/invalid SampleBuffer clears it. Non-finite/negative sizes are
  // normalized to "no sample" so noteOn() returns -1.
  void setSample(const SampleBuffer& sample) noexcept;
  int sampleFrames() const noexcept { return mainSample_.frames; }

  // RT-safe. Clamps to the parameter range; non-finite values are ignored.
  void setParam(SamplerParam param, float value) noexcept;
  float getParam(SamplerParam param) const noexcept;

  // Starts a voice on the main sample using the global parameters.
  // Returns the voice slot index, or -1 when unprepared / no valid sample.
  int noteOn(int midiNote, float velocity = 1.0f) noexcept;
  // Releases every sounding voice for this note (enters the ADSR release).
  void noteOff(int midiNote) noexcept;
  // Low-level per-voice start (used by DrumPads; also usable directly).
  // Returns the voice slot index, or -1 when unprepared / sample invalid.
  int start(const SampleVoiceSpec& spec) noexcept;
  // Immediate stop of one voice: no release tail (used by chokes/tests).
  void stopVoice(int index) noexcept;
  void stopAll() noexcept;
  // Stops all active voices whose chokeGroup matches (group 0 is ignored).
  void choke(int chokeGroup) noexcept;

  // Renders `numFrames` frames of stereo output, OVERWRITING left/right with
  // the summed output of all voices. Unprepared or null buffers yield
  // silence / a no-op. Never allocates. Non-finite samples are sanitized to 0.
  void render(float* left, float* right, int numFrames) noexcept;

  int activeVoices() const noexcept { return activeVoices_.load(std::memory_order_relaxed); }
  // Introspection (single-threaded / test use): voice slot state.
  bool voiceActive(int index) const noexcept;
  // Current playback position in sample frames, or -1 for an inactive slot.
  double voicePosition(int index) const noexcept;
  int voiceNote(int index) const noexcept;
  bool isPrepared() const noexcept { return prepared_; }
  double sampleRate() const noexcept { return sampleRate_; }

 private:
  struct Voice {
    bool active = false;
    const float* data = nullptr;
    int frames = 0;
    int note = -1;
    int chokeGroup = 0;
    float velocity = 0.0f;
    float gain = 1.0f;
    float panL = 1.0f;
    float panR = 1.0f;
    double position = 0.0;
    double rate = 1.0;  // signed frames per output sample
    bool loop = false;
    double loopStart = 0.0;  // frames, inclusive
    double loopEnd = 1.0;    // frames, exclusive
    uint64_t order = 0;
    AdsrEnvelope env;
  };

  AdsrEnvelope::Params currentEnvParams() const noexcept;
  void deactivate(int index) noexcept;

  bool prepared_ = false;
  double sampleRate_ = 48000.0;
  std::atomic<float> params_[kSamplerParamCount];
  SampleBuffer mainSample_{};
  Voice voices_[kMaxVoices];
  std::atomic<int> activeVoices_{0};
  uint64_t order_ = 0;
};

// 8-pad drum helper. Pad i maps to MIDI note baseNote() + i. Pads are
// one-shots whose voices use the SamplePlayer's shared ADSR / master Gain /
// VelocityScale parameters (setParam delegates to the underlying player).
class DrumPads {
 public:
  static constexpr int kPadCount = 8;
  static constexpr int kDefaultBaseNote = 36;  // C2

  DrumPads() noexcept;

  bool prepare(double sampleRate);
  void reset() noexcept;

  // Base MIDI note of pad 0 (clamped 0..119 so all 8 pads stay within 0..126).
  void setBaseNote(int midiNote) noexcept;
  int baseNote() const noexcept { return baseNote_; }

  // pad: 0..7. rootNote: -1 = unpitched (uses the pad's own MIDI note), else a
  // MIDI root note (0..127). gain clamped 0..4, pan -1..1, chokeGroup 0..31
  // (0 = none). Returns false for an invalid pad index or sample.
  bool setPad(int pad, const SampleBuffer& sample, int rootNote = -1, float gain = 1.0f,
              float pan = 0.0f, int chokeGroup = 0) noexcept;
  void clearPad(int pad) noexcept;
  bool isPadValid(int pad) const noexcept;
  // Pad index mapped to a MIDI note, or -1 when the note is outside the 8 pads.
  int padForNote(int midiNote) const noexcept;

  // Triggers the pad mapped to midiNote. Notes outside the pad range or pads
  // without a sample return -1. A pad with a choke group stops the voices of
  // any other pad in the same group before starting.
  int noteOn(int midiNote, float velocity = 1.0f) noexcept;
  void noteOff(int midiNote) noexcept;
  void render(float* left, float* right, int numFrames) noexcept;

  void setParam(SamplerParam p, float v) noexcept { player_.setParam(p, v); }
  float getParam(SamplerParam p) const noexcept { return player_.getParam(p); }

  int activeVoices() const noexcept { return player_.activeVoices(); }
  bool voiceActive(int index) const noexcept { return player_.voiceActive(index); }
  double voicePosition(int index) const noexcept { return player_.voicePosition(index); }
  int voiceNote(int index) const noexcept { return player_.voiceNote(index); }
  bool isPrepared() const noexcept { return player_.isPrepared(); }
  double sampleRate() const noexcept { return player_.sampleRate(); }
  const SamplePlayer& player() const noexcept { return player_; }

 private:
  struct Pad {
    bool valid = false;
    SampleBuffer sample{};
    int rootNote = 60;
    float gain = 1.0f;
    float pan = 0.0f;
    int chokeGroup = 0;
  };

  SamplePlayer player_;
  Pad pads_[kPadCount];
  int baseNote_ = kDefaultBaseNote;
};

}  // namespace lk::creator
