// LoopKit Creator — polyphonic subtractive synth engine (framework-agnostic, RT-safe).
//
// Standalone instrument core: 16 voices (>= 8 required). Each voice has two
// oscillators (sine, triangle, saw, square, band-limited via PolyBLEP, noise
// via a deterministic seeded xorshift PRNG), an ADSR amp envelope, an ADSR
// filter envelope, and a trapezoidal state-variable filter (low/high/band
// pass) with cutoff and resonance. One global LFO (rate, depth,
// waveform, target, amount) can modulate pitch, cutoff or amplitude.
//
// Contract: prepare() is the only call that may touch non-RT state; noteOn,
// noteOff, setParam and render never allocate, lock, log or throw. render()
// OVERWRITES the left/right buffers with the summed stereo output.
//
// Parameter conventions: plain floats in natural units, clamped on setParam;
// non-finite values are ignored (previous target kept). Discrete parameters
// are rounded. All values are read once per render block, so changing a
// parameter mid-stream takes effect at the next block boundary.
//
// LFO target scaling at LfoAmount = 1.0, LfoDepth = 1.0:
//   Pitch   -> +/- 12 semitones (one octave)
//   Cutoff  -> +/- 4 octaves around FilterCutoff
//   Amp     -> tremolo between 0 and 1 (full depth)
//   Off     -> no modulation
#pragma once

#include <atomic>
#include <cstdint>

#include "lk/creator_envelope.h"

namespace lk::creator {

// Wavetable (wave 5) uses a built-in, band-limited additive bank selected by
// WtBank (0..3) and read at a morph position WtPos / Osc2WtPos (0..1). Banks:
//   0 Classic  : sine, triangle, saw, square, pulse 25%, pulse 12.5%, organ, saw
//   1 Organ    : sine -> additive organ (harmonics 1..8) sweep
//   2 Pulse    : pulse-width sweep from square (50%) down to 6%
//   3 Formant  : moving harmonic formant peak (harmonic 1..8)
// Frames within a bank are linearly interpolated; band-limiting is octave
// mip-mapped (7 levels, <=64 harmonics down to 1) so no extra PolyBLEP is
// needed for the wavetable path. Waves 0..4 are untouched.
enum class OscWave : int { Sine = 0, Triangle = 1, Saw = 2, Square = 3, Noise = 4, Wavetable = 5 };
inline constexpr int kNumWtBanks = 4;
enum class FilterType : int { LowPass = 0, HighPass = 1, BandPass = 2 };
enum class LfoWave : int { Sine = 0, Triangle = 1, Saw = 2, Square = 3 };
enum class LfoTarget : int { Off = 0, Pitch = 1, Cutoff = 2, Amplitude = 3 };

// Parameter table order is the canonical index for setParam/getParam.
enum class SynthParam : int {
  Wave = 0,            // OscWave 0..4
  Osc2Wave = 1,        // OscWave 0..4
  Osc2Mix = 2,         // 0..1 (0 = osc1 only)
  Osc2Semi = 3,        // -24..24 semitones (integer)
  AmpAttack = 4,       // seconds 0..10
  AmpDecay = 5,        // seconds 0..10
  AmpSustain = 6,      // 0..1
  AmpRelease = 7,      // seconds 0..10
  FilterType = 8,      // FilterType 0..2
  FilterCutoff = 9,    // Hz 20..20000
  FilterResonance = 10,   // 0..1 (0 = Q 0.5, 1 = Q 10)
  FilterEnvAmount = 11,   // -8..8 octaves of filter-envelope modulation
  FilterAttack = 12,   // seconds 0..10
  FilterDecay = 13,    // seconds 0..10
  FilterSustain = 14,  // 0..1
  FilterRelease = 15,  // seconds 0..10
  LfoRate = 16,        // Hz 0..40
  LfoDepth = 17,       // 0..1
  LfoWave = 18,        // LfoWave 0..3
  LfoTarget = 19,      // LfoTarget 0..3
  LfoAmount = 20,      // 0..1
  MasterGain = 21,     // 0..1
  WtBank = 22,         // wavetable bank 0..kNumWtBanks-1 (integer, default 0)
  WtPos = 23,          // osc1 wavetable morph position 0..1 (default 0)
  Osc2WtPos = 24,      // osc2 wavetable morph position 0..1 (default 0)
  Count = 25,
};

inline constexpr int kSynthParamCount = static_cast<int>(SynthParam::Count);
inline constexpr float kLfoPitchRangeSemitones = 12.0f;
inline constexpr float kLfoCutoffRangeOctaves = 4.0f;

class PolySynth {
 public:
  static constexpr int kMaxVoices = 16;
  static constexpr double kMinSampleRate = 8000.0;
  static constexpr double kMaxSampleRate = 192000.0;

  PolySynth() noexcept;

  // Pass once before processing. Returns false on an unsupported sample rate
  // (the previous prepared state is kept). Allocates nothing.
  bool prepare(double sampleRate);
  // Silences all voices, resets the LFO phase and voice ages. Keeps params.
  void reset() noexcept;

  // RT-safe. Clamps to the parameter range; non-finite values are ignored.
  void setParam(SynthParam param, float value) noexcept;
  float getParam(SynthParam param) const noexcept;

  // midiNote is clamped to 0..127; velocity to 0..1 (non-finite -> 0).
  // Voice policy: retrigger an already-sounding voice for the same note,
  // else use a free voice, else steal the oldest voice.
  void noteOn(int midiNote, float velocity = 1.0f) noexcept;
  void noteOff(int midiNote) noexcept;
  void allNotesOff() noexcept;

  // Renders `numFrames` frames of stereo output, OVERWRITING left/right.
  // Unprepared or null buffers yield silence / a no-op. Never allocates.
  void render(float* left, float* right, int numFrames) noexcept;

  int activeVoices() const noexcept { return activeVoices_.load(std::memory_order_relaxed); }
  // MIDI note held by a voice slot, or -1 when the slot is inactive/invalid.
  int voiceNote(int index) const noexcept;
  bool isPrepared() const noexcept { return prepared_; }
  double sampleRate() const noexcept { return sampleRate_; }

 private:
  struct Voice {
    bool active = false;
    int note = -1;
    float velocity = 0.0f;
    double freq = 440.0;
    double phase1 = 0.0;
    double phase2 = 0.0;
    uint32_t rng = 1u;
    uint64_t order = 0;
    float ic1 = 0.0f;
    float ic2 = 0.0f;
    AdsrEnvelope ampEnv;
    AdsrEnvelope filterEnv;
  };

  void applyEnvParams(Voice& v) const noexcept;

  bool prepared_ = false;
  double sampleRate_ = 48000.0;
  std::atomic<float> params_[kSynthParamCount];
  Voice voices_[kMaxVoices];
  std::atomic<int> activeVoices_{0};
  double lfoPhase_ = 0.0;
  uint64_t noteCounter_ = 0;
};

}  // namespace lk::creator
