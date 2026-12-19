// LoopKit Creator — polyphonic subtractive synth DSP core implementation.
#include "lk/creator_synth.h"

#include <cmath>
#include <cstdint>

namespace lk::creator {
namespace {

constexpr double kPi = 3.14159265358979323846;
// Anything quieter than this (-360 dBFS) is flushed to exact zero so filter
// integrators and envelope tails can never decay into denormal arithmetic.
constexpr float kDenormalFloor = 1e-18f;

struct ParamSpec {
  float min;
  float max;
  float def;
  bool discrete;
};

constexpr ParamSpec kSpecs[kSynthParamCount] = {
    /* Wave            */ {0.0f, 5.0f, 2.0f, true},
    /* Osc2Wave        */ {0.0f, 5.0f, 3.0f, true},
    /* Osc2Mix         */ {0.0f, 1.0f, 0.0f, false},
    /* Osc2Semi        */ {-24.0f, 24.0f, 0.0f, true},
    /* AmpAttack       */ {0.0f, 10.0f, 0.005f, false},
    /* AmpDecay        */ {0.0f, 10.0f, 0.15f, false},
    /* AmpSustain      */ {0.0f, 1.0f, 0.7f, false},
    /* AmpRelease      */ {0.0f, 10.0f, 0.2f, false},
    /* FilterType      */ {0.0f, 2.0f, 0.0f, true},
    /* FilterCutoff    */ {20.0f, 20000.0f, 1200.0f, false},
    /* FilterResonance */ {0.0f, 1.0f, 0.2f, false},
    /* FilterEnvAmount */ {-8.0f, 8.0f, 2.5f, false},
    /* FilterAttack    */ {0.0f, 10.0f, 0.005f, false},
    /* FilterDecay     */ {0.0f, 10.0f, 0.3f, false},
    /* FilterSustain   */ {0.0f, 1.0f, 0.3f, false},
    /* FilterRelease   */ {0.0f, 10.0f, 0.25f, false},
    /* LfoRate         */ {0.0f, 40.0f, 5.0f, false},
    /* LfoDepth        */ {0.0f, 1.0f, 0.0f, false},
    /* LfoWave         */ {0.0f, 3.0f, 0.0f, true},
    /* LfoTarget       */ {0.0f, 3.0f, 0.0f, true},
    /* LfoAmount       */ {0.0f, 1.0f, 0.5f, false},
    /* MasterGain      */ {0.0f, 1.0f, 0.5f, false},
    /* WtBank          */ {0.0f, static_cast<float>(kNumWtBanks - 1), 0.0f, true},
    /* WtPos           */ {0.0f, 1.0f, 0.0f, false},
    /* Osc2WtPos       */ {0.0f, 1.0f, 0.0f, false},
};

static_assert(kSynthParamCount == 25, "update kSpecs when adding a SynthParam");

inline constexpr int pi(SynthParam p) noexcept { return static_cast<int>(p); }

inline float clampRange(float v, float lo, float hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline float flushDenormal(float x) noexcept {
  return (x > -kDenormalFloor && x < kDenormalFloor) ? 0.0f : x;
}

inline float sanitize(float x) noexcept {
  if (!std::isfinite(x)) return 0.0f;
  return flushDenormal(x);
}

// PolyBLEP residual for a unit-step discontinuity at phase 0 with step size
// dt (cycles per sample).
inline float polyBlep(double t, double dt) noexcept {
  if (dt <= 0.0) return 0.0f;
  if (t < dt) {
    const double x = t / dt;
    return static_cast<float>(x + x - x * x - 1.0);
  }
  if (t > 1.0 - dt) {
    const double x = (t - 1.0) / dt;
    return static_cast<float>(x * x + x + x + 1.0);
  }
  return 0.0f;
}

inline float nextNoise(uint32_t& rng) noexcept {
  uint32_t x = rng;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  if (x == 0u) x = 0x9E3779B9u;
  rng = x;
  // Uniform in [-1, 1).
  return static_cast<float>(static_cast<int32_t>(x)) * (1.0f / 2147483648.0f);
}

inline float oscSample(int wave, double phase, double dt, uint32_t& rng) noexcept {
  switch (wave) {
    case 0:  // sine
      return static_cast<float>(std::sin(2.0 * kPi * phase));
    case 1:  // triangle: -1 at phase 0, +1 at phase 0.5
      return static_cast<float>(1.0 - 4.0 * std::fabs(phase - 0.5));
    case 2: {  // saw (rising, band-limited at the wrap)
      double v = 2.0 * phase - 1.0;
      v -= static_cast<double>(polyBlep(phase, dt));
      return static_cast<float>(v);
    }
    case 3: {  // square (band-limited at both edges)
      double v = phase < 0.5 ? 1.0 : -1.0;
      v += static_cast<double>(polyBlep(phase, dt));
      double p2 = phase + 0.5;
      if (p2 >= 1.0) p2 -= 1.0;
      v -= static_cast<double>(polyBlep(p2, dt));
      return static_cast<float>(v);
    }
    case 4:  // noise
      return nextNoise(rng);
    default:
      return 0.0f;
  }
}

// ---------------------------------------------------------------------------
// Built-in band-limited wavetable banks (generated once, no external data).
// ---------------------------------------------------------------------------
constexpr int kWtTableSize = 1024;
constexpr int kWtFrames = 8;
constexpr int kWtBanks = kNumWtBanks;
constexpr int kWtLevels = 7;
constexpr int kWtLevelCaps[kWtLevels] = {64, 32, 16, 8, 4, 2, 1};
constexpr int kWtMaxHarmonic = 64;

struct WtHarmonics {
  double sinK[kWtMaxHarmonic + 1] = {};
  double cosK[kWtMaxHarmonic + 1] = {};
};

void addPulse(WtHarmonics& h, double duty) {
  for (int n = 1; n <= kWtMaxHarmonic; ++n) {
    const double a = 2.0 * std::sin(2.0 * kPi * n * duty) / (kPi * n);
    const double b = 2.0 * (1.0 - std::cos(2.0 * kPi * n * duty)) / (kPi * n);
    h.cosK[n] += a;
    h.sinK[n] += b;
  }
}

void shapeHarmonics(int bank, int frame, WtHarmonics& h) {
  auto addSin = [&h](int n, double a) {
    if (n >= 1 && n <= kWtMaxHarmonic) h.sinK[n] += a;
  };
  if (bank == 0) {
    switch (frame) {
      case 0:  // sine
        addSin(1, 1.0);
        break;
      case 1:  // triangle
        for (int n = 1; n <= kWtMaxHarmonic; n += 2) {
          const double sign = (((n - 1) / 2) % 2 == 0) ? 1.0 : -1.0;
          addSin(n, sign / (static_cast<double>(n) * n));
        }
        break;
      case 2:  // saw
      case 7:  // bright saw (endpoint)
        for (int n = 1; n <= kWtMaxHarmonic; ++n) addSin(n, 1.0 / n);
        break;
      case 3:  // square
        for (int n = 1; n <= kWtMaxHarmonic; n += 2) addSin(n, 1.0 / n);
        break;
      case 4:
        addPulse(h, 0.25);
        break;
      case 5:
        addPulse(h, 0.125);
        break;
      default: {  // organ
        const double amps[] = {1.0, 0.5, 0.4, 0.3, 0.2, 0.15};
        for (int n = 1; n <= 6; ++n) addSin(n, amps[n - 1]);
        break;
      }
    }
  } else if (bank == 1) {  // organ harmonic sweep: sine -> rich organ
    const double t = static_cast<double>(frame) / static_cast<double>(kWtFrames - 1);
    addSin(1, 1.0);
    for (int n = 2; n <= 8; ++n) addSin(n, t * 0.8 / static_cast<double>(n - 1));
  } else if (bank == 2) {  // pulse-width sweep: 50% -> 6%
    const double duty = 0.5 - 0.44 * static_cast<double>(frame) / static_cast<double>(kWtFrames - 1);
    addPulse(h, duty);
  } else {  // formant sweep
    const double c = 1.0 + static_cast<double>(frame);
    for (int n = 1; n <= 24; ++n) {
      const double d = static_cast<double>(n) - c;
      addSin(n, std::exp(-(d * d) / 4.5) + 0.05 / static_cast<double>(n));
    }
  }
}

struct Wavetables {
  float data[kWtBanks][kWtFrames][kWtLevels][kWtTableSize];

  Wavetables() {
    for (int bank = 0; bank < kWtBanks; ++bank) {
      for (int frame = 0; frame < kWtFrames; ++frame) {
        WtHarmonics h;
        shapeHarmonics(bank, frame, h);
        for (int level = 0; level < kWtLevels; ++level) {
          const int cap = kWtLevelCaps[level];
          double vals[kWtTableSize];
          double mean = 0.0;
          for (int i = 0; i < kWtTableSize; ++i) {
            const double x = static_cast<double>(i) / static_cast<double>(kWtTableSize);
            double sum = 0.0;
            for (int n = 1; n <= cap; ++n) {
              if (h.sinK[n] == 0.0 && h.cosK[n] == 0.0) continue;
              const double ang = 2.0 * kPi * n * x;
              sum += h.sinK[n] * std::sin(ang) + h.cosK[n] * std::cos(ang);
            }
            vals[i] = sum;
            mean += sum;
          }
          mean /= static_cast<double>(kWtTableSize);
          double peak = 0.0;
          for (int i = 0; i < kWtTableSize; ++i) {
            vals[i] -= mean;
            const double a = std::fabs(vals[i]);
            if (a > peak) peak = a;
          }
          const double norm = peak > 1e-12 ? 1.0 / peak : 1.0;
          float* dst = data[bank][frame][level];
          for (int i = 0; i < kWtTableSize; ++i) {
            dst[i] = static_cast<float>(vals[i] * norm);
          }
        }
      }
    }
  }
};

const Wavetables& wavetables() {
  static const Wavetables wt;
  return wt;
}

inline float wavetableSample(const Wavetables& wt, int bank, float pos, double phase,
                             double freq, double sr) noexcept {
  if (bank < 0) bank = 0;
  if (bank >= kWtBanks) bank = kWtBanks - 1;
  // Choose the mip level whose harmonic cap stays under 0.45 * sample rate.
  double ratio = freq > 0.0 ? (0.45 * sr) / freq : static_cast<double>(kWtLevelCaps[0]);
  int level = kWtLevels - 1;
  for (int l = 0; l < kWtLevels; ++l) {
    if (static_cast<double>(kWtLevelCaps[l]) <= ratio) {
      level = l;
      break;
    }
  }
  double p = static_cast<double>(pos) * static_cast<double>(kWtFrames - 1);
  if (p < 0.0) p = 0.0;
  if (p > static_cast<double>(kWtFrames - 1)) p = static_cast<double>(kWtFrames - 1);
  int f0 = static_cast<int>(p);
  if (f0 > kWtFrames - 1) f0 = kWtFrames - 1;
  int f1 = f0 + 1;
  if (f1 > kWtFrames - 1) f1 = kWtFrames - 1;
  const double ff = p - static_cast<double>(f0);

  if (phase < 0.0) phase -= std::floor(phase);
  if (phase >= 1.0) phase -= std::floor(phase);
  const double x = phase * static_cast<double>(kWtTableSize);
  int i0 = static_cast<int>(x);
  if (i0 >= kWtTableSize) i0 = kWtTableSize - 1;
  const double frac = x - static_cast<double>(i0);
  const int i1 = (i0 + 1) & (kWtTableSize - 1);

  const float* t0 = wt.data[bank][f0][level];
  const float* t1 = wt.data[bank][f1][level];
  const double s0 = t0[i0] + (t0[i1] - t0[i0]) * frac;
  const double s1 = t1[i0] + (t1[i1] - t1[i0]) * frac;
  return static_cast<float>(s0 + (s1 - s0) * ff);
}

inline float lfoWaveValue(int wave, double phase) noexcept {
  switch (wave) {
    case 0:
      return static_cast<float>(std::sin(2.0 * kPi * phase));
    case 1:
      return static_cast<float>(1.0 - 4.0 * std::fabs(phase - 0.5));
    case 2:
      return static_cast<float>(2.0 * phase - 1.0);
    case 3:
      return phase < 0.5 ? 1.0f : -1.0f;
    default:
      return 0.0f;
  }
}

struct Snapshot {
  int wave = 2;
  int wave2 = 3;
  int filterType = 0;
  int lfoWave = 0;
  int lfoTarget = 0;
  float osc2Mix = 0.0f;
  double osc2SemiRatio = 1.0;
  float cutoff = 1200.0f;
  float resK = 1.62f;
  float envAmount = 2.5f;
  float lfoDepth = 0.0f;
  float lfoAmount = 0.5f;
  float masterGain = 0.5f;
  double lfoInc = 0.0;
  int wtBank = 0;
  float wtPos = 0.0f;
  float wtPos2 = 0.0f;
  AdsrEnvelope::Params ampP;
  AdsrEnvelope::Params fltP;
};

}  // namespace

// ---------------------------------------------------------------------------
// Construction / preparation
// ---------------------------------------------------------------------------

PolySynth::PolySynth() noexcept {
  for (int i = 0; i < kSynthParamCount; ++i) {
    params_[i].store(kSpecs[i].def, std::memory_order_relaxed);
  }
  for (int i = 0; i < kMaxVoices; ++i) {
    voices_[i].ampEnv.prepare(sampleRate_);
    voices_[i].filterEnv.prepare(sampleRate_);
    voices_[i].rng = 0x9E3779B9u + static_cast<uint32_t>(i) * 0x85EBCA6Bu;
  }
  // Force one-time wavetable generation on the control thread.
  wavetables();
}

bool PolySynth::prepare(double sampleRate) {
  if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) return false;
  sampleRate_ = sampleRate;
  prepared_ = true;
  for (int i = 0; i < kMaxVoices; ++i) {
    voices_[i].ampEnv.prepare(sampleRate_);
    voices_[i].filterEnv.prepare(sampleRate_);
  }
  reset();
  return true;
}

void PolySynth::reset() noexcept {
  for (int i = 0; i < kMaxVoices; ++i) {
    Voice& v = voices_[i];
    const uint32_t seed = 0x9E3779B9u + static_cast<uint32_t>(i) * 0x85EBCA6Bu;
    v.active = false;
    v.note = -1;
    v.velocity = 0.0f;
    v.freq = 440.0;
    v.phase1 = 0.0;
    v.phase2 = 0.0;
    v.rng = seed;
    v.order = 0;
    v.ic1 = 0.0f;
    v.ic2 = 0.0f;
    v.ampEnv.reset();
    v.filterEnv.reset();
  }
  activeVoices_.store(0, std::memory_order_relaxed);
  lfoPhase_ = 0.0;
  noteCounter_ = 0;
}

// ---------------------------------------------------------------------------
// Parameters
// ---------------------------------------------------------------------------

void PolySynth::setParam(SynthParam param, float value) noexcept {
  const int idx = static_cast<int>(param);
  if (idx < 0 || idx >= kSynthParamCount) return;
  if (!std::isfinite(value)) return;
  const ParamSpec& s = kSpecs[idx];
  float v = clampRange(value, s.min, s.max);
  if (s.discrete) v = std::round(v);
  params_[idx].store(v, std::memory_order_relaxed);
}

float PolySynth::getParam(SynthParam param) const noexcept {
  const int idx = static_cast<int>(param);
  if (idx < 0 || idx >= kSynthParamCount) return 0.0f;
  return params_[idx].load(std::memory_order_relaxed);
}

void PolySynth::applyEnvParams(Voice& v) const noexcept {
  AdsrEnvelope::Params amp;
  amp.attack = params_[pi(SynthParam::AmpAttack)].load(std::memory_order_relaxed);
  amp.decay = params_[pi(SynthParam::AmpDecay)].load(std::memory_order_relaxed);
  amp.sustain = params_[pi(SynthParam::AmpSustain)].load(std::memory_order_relaxed);
  amp.release = params_[pi(SynthParam::AmpRelease)].load(std::memory_order_relaxed);
  v.ampEnv.setParams(amp);

  AdsrEnvelope::Params flt;
  flt.attack = params_[pi(SynthParam::FilterAttack)].load(std::memory_order_relaxed);
  flt.decay = params_[pi(SynthParam::FilterDecay)].load(std::memory_order_relaxed);
  flt.sustain = params_[pi(SynthParam::FilterSustain)].load(std::memory_order_relaxed);
  flt.release = params_[pi(SynthParam::FilterRelease)].load(std::memory_order_relaxed);
  v.filterEnv.setParams(flt);
}

// ---------------------------------------------------------------------------
// Voice allocation
// ---------------------------------------------------------------------------

void PolySynth::noteOn(int midiNote, float velocity) noexcept {
  if (!prepared_) return;
  if (midiNote < 0) midiNote = 0;
  if (midiNote > 127) midiNote = 127;
  if (!std::isfinite(velocity)) velocity = 0.0f;
  velocity = clampRange(velocity, 0.0f, 1.0f);

  int chosen = -1;
  // 1) retrigger an already-sounding voice for this note.
  for (int i = 0; i < kMaxVoices; ++i) {
    const Voice& v = voices_[i];
    if (v.active && v.note == midiNote && !v.ampEnv.isReleasing()) {
      chosen = i;
      break;
    }
  }
  // 2) a free voice.
  if (chosen < 0) {
    for (int i = 0; i < kMaxVoices; ++i) {
      if (!voices_[i].active) {
        chosen = i;
        break;
      }
    }
  }
  // 3) steal the oldest voice (smallest age order; ties -> lowest index).
  if (chosen < 0) {
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < kMaxVoices; ++i) {
      if (voices_[i].order < oldest) {
        oldest = voices_[i].order;
        chosen = i;
      }
    }
  }
  if (chosen < 0) return;

  Voice& v = voices_[chosen];
  if (!v.active) activeVoices_.fetch_add(1, std::memory_order_relaxed);

  uint32_t seed = 0x9E3779B9u + static_cast<uint32_t>(chosen) * 0x85EBCA6Bu +
                  static_cast<uint32_t>(midiNote) * 0x27D4EB2Fu;
  if (seed == 0u) seed = 1u;

  v.active = true;
  v.note = midiNote;
  v.velocity = velocity;
  v.freq = 440.0 * std::pow(2.0, static_cast<double>(midiNote - 69) / 12.0);
  v.phase1 = 0.0;
  v.phase2 = 0.0;
  v.rng = seed;
  v.order = ++noteCounter_;
  v.ic1 = 0.0f;
  v.ic2 = 0.0f;
  applyEnvParams(v);
  v.ampEnv.reset();
  v.filterEnv.reset();
  v.ampEnv.noteOn();
  v.filterEnv.noteOn();
}

void PolySynth::noteOff(int midiNote) noexcept {
  for (int i = 0; i < kMaxVoices; ++i) {
    Voice& v = voices_[i];
    if (v.active && v.note == midiNote && !v.ampEnv.isReleasing()) {
      v.ampEnv.noteOff();
      v.filterEnv.noteOff();
    }
  }
}

void PolySynth::allNotesOff() noexcept {
  for (int i = 0; i < kMaxVoices; ++i) {
    Voice& v = voices_[i];
    if (v.active && !v.ampEnv.isReleasing()) {
      v.ampEnv.noteOff();
      v.filterEnv.noteOff();
    }
  }
}

int PolySynth::voiceNote(int index) const noexcept {
  if (index < 0 || index >= kMaxVoices) return -1;
  const Voice& v = voices_[index];
  return v.active ? v.note : -1;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

void PolySynth::render(float* left, float* right, int numFrames) noexcept {
  if (!left || !right || numFrames <= 0) return;
  if (!prepared_) {
    for (int i = 0; i < numFrames; ++i) {
      left[i] = 0.0f;
      right[i] = 0.0f;
    }
    return;
  }

  auto P = [this](SynthParam p) noexcept { return params_[pi(p)].load(std::memory_order_relaxed); };

  Snapshot s;
  s.wave = static_cast<int>(P(SynthParam::Wave));
  s.wave2 = static_cast<int>(P(SynthParam::Osc2Wave));
  s.osc2Mix = P(SynthParam::Osc2Mix);
  s.osc2SemiRatio = std::exp2(static_cast<double>(P(SynthParam::Osc2Semi)) / 12.0);
  s.ampP.attack = P(SynthParam::AmpAttack);
  s.ampP.decay = P(SynthParam::AmpDecay);
  s.ampP.sustain = P(SynthParam::AmpSustain);
  s.ampP.release = P(SynthParam::AmpRelease);
  s.filterType = static_cast<int>(P(SynthParam::FilterType));
  s.cutoff = P(SynthParam::FilterCutoff);
  s.resK = 2.0f - 1.9f * P(SynthParam::FilterResonance);
  s.envAmount = P(SynthParam::FilterEnvAmount);
  s.fltP.attack = P(SynthParam::FilterAttack);
  s.fltP.decay = P(SynthParam::FilterDecay);
  s.fltP.sustain = P(SynthParam::FilterSustain);
  s.fltP.release = P(SynthParam::FilterRelease);
  const float lfoRate = P(SynthParam::LfoRate);
  s.lfoDepth = P(SynthParam::LfoDepth);
  s.lfoWave = static_cast<int>(P(SynthParam::LfoWave));
  s.lfoTarget = static_cast<int>(P(SynthParam::LfoTarget));
  s.lfoAmount = P(SynthParam::LfoAmount);
  s.masterGain = P(SynthParam::MasterGain);
  s.wtBank = static_cast<int>(P(SynthParam::WtBank));
  s.wtPos = P(SynthParam::WtPos);
  s.wtPos2 = P(SynthParam::Osc2WtPos);

  const Wavetables& wt = wavetables();
  const double sr = sampleRate_;
  const double invSr = 1.0 / sr;
  const double maxFreq = 0.45 * sr;
  const double lfoInc = static_cast<double>(lfoRate) * invSr;
  s.lfoInc = lfoInc;

  for (int vi = 0; vi < kMaxVoices; ++vi) {
    Voice& v = voices_[vi];
    if (!v.active) continue;
    v.ampEnv.setParams(s.ampP);
    v.filterEnv.setParams(s.fltP);
  }

  int active = activeVoices_.load(std::memory_order_relaxed);

  for (int n = 0; n < numFrames; ++n) {
    const float lfoRaw = lfoWaveValue(s.lfoWave, lfoPhase_);
    lfoPhase_ += lfoInc;
    if (lfoPhase_ >= 1.0) lfoPhase_ -= 1.0;
    const float lfo = s.lfoDepth * lfoRaw;

    float pitchMul = 1.0f;
    float cutoffOct = 0.0f;
    float ampMod = 1.0f;
    if (s.lfoTarget == static_cast<int>(LfoTarget::Pitch)) {
      // amount 1.0, depth 1.0 -> +/- 12 semitones = +/- 1 octave
      if (lfo != 0.0f) pitchMul = std::exp2(lfo * s.lfoAmount);
    } else if (s.lfoTarget == static_cast<int>(LfoTarget::Cutoff)) {
      cutoffOct = lfo * s.lfoAmount * kLfoCutoffRangeOctaves;
    } else if (s.lfoTarget == static_cast<int>(LfoTarget::Amplitude)) {
      // depth 1, amount 1, lfoRaw -1 -> 0; lfoRaw +1 -> 1; depth 0 -> 1.
      ampMod = 1.0f - 0.5f * s.lfoAmount * s.lfoDepth * (1.0f - lfoRaw);
      if (ampMod < 0.0f) ampMod = 0.0f;
    }

    float sum = 0.0f;
    for (int vi = 0; vi < kMaxVoices; ++vi) {
      Voice& v = voices_[vi];
      if (!v.active) continue;

      const float ampEnv = v.ampEnv.next();
      if (!v.ampEnv.isActive()) {
        v.active = false;
        v.note = -1;
        --active;
        continue;
      }
      const float fltEnv = v.filterEnv.next();

      double f1 = v.freq * static_cast<double>(pitchMul);
      if (f1 > maxFreq) f1 = maxFreq;
      const double inc1 = f1 * invSr;

      const float o1 = s.wave == static_cast<int>(OscWave::Wavetable)
                           ? wavetableSample(wt, s.wtBank, s.wtPos, v.phase1, f1, sr)
                           : oscSample(s.wave, v.phase1, inc1, v.rng);
      v.phase1 += inc1;
      if (v.phase1 >= 1.0) v.phase1 -= 1.0;

      float x = o1;
      if (s.osc2Mix > 0.0f) {
        double inc2 = inc1 * s.osc2SemiRatio;
        if (inc2 > 0.45) inc2 = 0.45;
        const float o2 = s.wave2 == static_cast<int>(OscWave::Wavetable)
                             ? wavetableSample(wt, s.wtBank, s.wtPos2, v.phase2, inc2 * sr, sr)
                             : oscSample(s.wave2, v.phase2, inc2, v.rng);
        v.phase2 += inc2;
        if (v.phase2 >= 1.0) v.phase2 -= 1.0;
        x = o1 + (o2 - o1) * s.osc2Mix;
      }

      // Filter cutoff: base * 2^(envAmount * filterEnv + LFO octaves).
      float fc = s.cutoff;
      if (s.envAmount != 0.0f || cutoffOct != 0.0f) {
        float oct = s.envAmount * fltEnv + cutoffOct;
        if (oct < -10.0f) oct = -10.0f;
        if (oct > 10.0f) oct = 10.0f;
        fc = s.cutoff * std::exp2(oct);
      }
      const double fcMax = 0.45 * sr;
      if (static_cast<double>(fc) > fcMax) fc = static_cast<float>(fcMax);
      if (fc < 10.0f) fc = 10.0f;

      // Trapezoidal state-variable filter (unconditionally stable).
      const float g = static_cast<float>(std::tan(kPi * static_cast<double>(fc) * invSr));
      const float k = s.resK;
      const float a1 = 1.0f / (1.0f + g * (g + k));
      const float a2 = g * a1;
      const float a3 = g * a2;
      const float v3 = x - v.ic2;
      const float v1 = a1 * v.ic1 + a2 * v3;
      const float v2 = v.ic2 + a2 * v.ic1 + a3 * v3;
      v.ic1 = flushDenormal(v1 + v1 - v.ic1);
      v.ic2 = flushDenormal(v2 + v2 - v.ic2);

      float y;
      if (s.filterType == static_cast<int>(FilterType::LowPass)) {
        y = v2;
      } else if (s.filterType == static_cast<int>(FilterType::HighPass)) {
        y = x - k * v1 - v2;
      } else {
        y = v1;
      }

      sum += y * ampEnv * v.velocity;
    }

    const float out = sanitize(sum * ampMod * s.masterGain);
    left[n] = out;
    right[n] = out;
  }

  activeVoices_.store(active, std::memory_order_relaxed);
}

}  // namespace lk::creator
