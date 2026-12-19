// LoopKit Creator — sample-playback voice engine implementation.
#include "lk/creator_sampler.h"

#include <cmath>
#include <cstdint>

namespace lk::creator {
namespace {

constexpr float kDenormalFloor = 1e-18f;

struct ParamSpec {
  float min;
  float max;
  float def;
  bool discrete;
};

// RootNote, PlaybackRate, StartOffset, LoopStart, LoopEnd,
// PitchSemitones, Reverse, RateMode, Loop, AmpAttack .. VelocityScale,
// Gain ...
constexpr ParamSpec kSpecs[kSamplerParamCount] = {
    /* RootNote        */ {0.0f, 127.0f, 60.0f, true},
    /* PitchSemitones  */ {-48.0f, 48.0f, 0.0f, false},
    /* PlaybackRate    */ {0.01f, 8.0f, 1.0f, false},
    /* RateMode        */ {0.0f, 1.0f, 0.0f, true},
    /* StartOffset     */ {0.0f, 1.0f, 0.0f, false},
    /* Loop            */ {0.0f, 1.0f, 0.0f, true},
    /* LoopStart       */ {0.0f, 1.0f, 0.0f, false},
    /* LoopEnd         */ {0.0f, 1.0f, 1.0f, false},
    /* Reverse         */ {0.0f, 1.0f, 0.0f, true},
    /* AmpAttack       */ {0.0f, 10.0f, 0.001f, false},
    /* AmpDecay        */ {0.0f, 10.0f, 0.1f, false},
    /* AmpSustain      */ {0.0f, 1.0f, 1.0f, false},
    /* AmpRelease      */ {0.0f, 10.0f, 0.1f, false},
    /* Gain            */ {0.0f, 1.0f, 1.0f, false},
    /* VelocityScale   */ {0.0f, 1.0f, 1.0f, false},
};

static_assert(kSamplerParamCount == 15, "update kSpecs when adding a SamplerParam");

inline constexpr int pi(SamplerParam p) noexcept { return static_cast<int>(p); }

inline float clampRange(float v, float lo, float hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline int clampInt(int v, int lo, int hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline float sanitizeOut(float x) noexcept {
  if (!std::isfinite(x)) return 0.0f;
  if (x > -kDenormalFloor && x < kDenormalFloor) return 0.0f;
  return x;
}

inline float saneValue(float v, float lo, float hi, float fallback) noexcept {
  if (!std::isfinite(v)) v = fallback;
  return clampRange(v, lo, hi);
}

// Linear-interpolated stereo read at fractional frame position `pos`.
// Indices are clamped to the buffer and non-finite samples become 0.
inline void readStereoSample(const float* data, int frames, double pos, float& outL,
                             float& outR) noexcept {
  double p = pos;
  if (p < 0.0) p = 0.0;
  const double last = static_cast<double>(frames - 1);
  if (p > last) p = last;
  const int i0 = static_cast<int>(p);
  const int i1 = (i0 + 1 < frames) ? i0 + 1 : i0;
  const float frac = static_cast<float>(p - static_cast<double>(i0));
  const float l0 = data[2 * i0];
  const float r0 = data[2 * i0 + 1];
  const float l1 = data[2 * i1];
  const float r1 = data[2 * i1 + 1];
  float l = l0 + (l1 - l0) * frac;
  float r = r0 + (r1 - r0) * frac;
  if (!std::isfinite(l)) l = 0.0f;
  if (!std::isfinite(r)) r = 0.0f;
  outL = l;
  outR = r;
}

}  // namespace

// ---------------------------------------------------------------------------
// SamplePlayer
// ---------------------------------------------------------------------------

SamplePlayer::SamplePlayer() noexcept {
  for (int i = 0; i < kSamplerParamCount; ++i) {
    params_[i].store(kSpecs[i].def, std::memory_order_relaxed);
  }
  for (int i = 0; i < kMaxVoices; ++i) {
    voices_[i].env.prepare(sampleRate_);
  }
}

bool SamplePlayer::prepare(double sampleRate) {
  if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) return false;
  sampleRate_ = sampleRate;
  prepared_ = true;
  for (int i = 0; i < kMaxVoices; ++i) {
    voices_[i].env.prepare(sampleRate_);
  }
  reset();
  return true;
}

void SamplePlayer::reset() noexcept {
  for (int i = 0; i < kMaxVoices; ++i) {
    Voice& v = voices_[i];
    v.active = false;
    v.data = nullptr;
    v.frames = 0;
    v.note = -1;
    v.chokeGroup = 0;
    v.velocity = 0.0f;
    v.gain = 1.0f;
    v.panL = 1.0f;
    v.panR = 1.0f;
    v.position = 0.0;
    v.rate = 1.0;
    v.loop = false;
    v.loopStart = 0.0;
    v.loopEnd = 1.0;
    v.order = 0;
    v.env.reset();
  }
  activeVoices_.store(0, std::memory_order_relaxed);
  order_ = 0;
}

void SamplePlayer::setSample(const SampleBuffer& sample) noexcept {
  if (sample.valid() && std::isfinite(sample.sampleRate)) {
    mainSample_ = sample;
  } else {
    mainSample_ = SampleBuffer{};
  }
}

void SamplePlayer::setParam(SamplerParam param, float value) noexcept {
  const int idx = static_cast<int>(param);
  if (idx < 0 || idx >= kSamplerParamCount) return;
  if (!std::isfinite(value)) return;
  const ParamSpec& s = kSpecs[idx];
  float v = clampRange(value, s.min, s.max);
  if (s.discrete) v = std::round(v);
  params_[idx].store(v, std::memory_order_relaxed);
}

float SamplePlayer::getParam(SamplerParam param) const noexcept {
  const int idx = static_cast<int>(param);
  if (idx < 0 || idx >= kSamplerParamCount) return 0.0f;
  return params_[idx].load(std::memory_order_relaxed);
}

AdsrEnvelope::Params SamplePlayer::currentEnvParams() const noexcept {
  AdsrEnvelope::Params p;
  p.attack = params_[pi(SamplerParam::AmpAttack)].load(std::memory_order_relaxed);
  p.decay = params_[pi(SamplerParam::AmpDecay)].load(std::memory_order_relaxed);
  p.sustain = params_[pi(SamplerParam::AmpSustain)].load(std::memory_order_relaxed);
  p.release = params_[pi(SamplerParam::AmpRelease)].load(std::memory_order_relaxed);
  return p;
}

void SamplePlayer::deactivate(int index) noexcept {
  Voice& v = voices_[index];
  if (!v.active) return;
  v.active = false;
  v.note = -1;
  v.env.reset();
  activeVoices_.fetch_sub(1, std::memory_order_relaxed);
}

int SamplePlayer::start(const SampleVoiceSpec& spec) noexcept {
  if (!prepared_) return -1;
  const SampleBuffer* sb = spec.sample ? spec.sample : &mainSample_;
  if (!sb->valid() || !std::isfinite(sb->sampleRate)) return -1;

  // Voice allocation: free slot, else quietest releasing voice, else oldest.
  int chosen = -1;
  for (int i = 0; i < kMaxVoices; ++i) {
    if (!voices_[i].active) {
      chosen = i;
      break;
    }
  }
  if (chosen < 0) {
    int bestRel = -1;
    float bestLevel = 2.0f;
    for (int i = 0; i < kMaxVoices; ++i) {
      const Voice& v = voices_[i];
      if (v.env.isReleasing() && v.env.level() < bestLevel) {
        bestLevel = v.env.level();
        bestRel = i;
      }
    }
    if (bestRel >= 0) {
      chosen = bestRel;
    } else {
      uint64_t oldest = UINT64_MAX;
      for (int i = 0; i < kMaxVoices; ++i) {
        if (voices_[i].order < oldest) {
          oldest = voices_[i].order;
          chosen = i;
        }
      }
    }
  }
  if (chosen < 0) return -1;

  const int midiNote = clampInt(spec.midiNote, 0, 127);
  const int rootNote = clampInt(spec.rootNote, 0, 127);
  const float velocity = saneValue(spec.velocity, 0.0f, 1.0f, 1.0f);
  const float gain = saneValue(spec.gain, 0.0f, 4.0f, 1.0f);
  const float pan = saneValue(spec.pan, -1.0f, 1.0f, 0.0f);
  const float startOffsetNorm = saneValue(spec.startOffset, 0.0f, 1.0f, 0.0f);
  const float loopStartNorm = saneValue(spec.loopStart, 0.0f, 1.0f, 0.0f);
  const float loopEndNorm = saneValue(spec.loopEnd, 0.0f, 1.0f, 1.0f);
  const float pitchSemis = saneValue(spec.pitchSemitones, -48.0f, 48.0f, 0.0f);
  const float playRate = saneValue(spec.playbackRate, 0.01f, 8.0f, 1.0f);

  // Pitch ratio: semitones from the MIDI note relative to the root note, or a
  // fixed playback rate.
  double ratio;
  if (spec.useRate) {
    ratio = static_cast<double>(playRate);
  } else {
    const double semis = static_cast<double>(midiNote - rootNote) + static_cast<double>(pitchSemis);
    ratio = std::exp2(semis / 12.0);
  }
  const double srComp = sb->sampleRate / sampleRate_;
  const double rate = ratio * srComp;

  const double framesD = static_cast<double>(sb->frames);
  double startPos = spec.reverse ? (1.0 - static_cast<double>(startOffsetNorm)) * framesD
                                 : static_cast<double>(startOffsetNorm) * framesD;
  if (startPos > framesD - 1.0) startPos = framesD - 1.0;
  if (startPos < 0.0) startPos = 0.0;

  // Loop region in frames: [ls, le), le exclusive.
  double ls = std::round(static_cast<double>(loopStartNorm) * framesD);
  if (ls < 0.0) ls = 0.0;
  if (ls > framesD - 1.0) ls = framesD - 1.0;
  double le = std::round(static_cast<double>(loopEndNorm) * framesD);
  if (le < ls + 1.0) le = ls + 1.0;
  if (le > framesD) le = framesD;
  const bool loop = spec.loop && (le - ls >= 1.0);

  Voice& v = voices_[chosen];
  if (!v.active) activeVoices_.fetch_add(1, std::memory_order_relaxed);
  v.active = true;
  v.data = sb->data;
  v.frames = sb->frames;
  v.note = midiNote;
  v.chokeGroup = spec.chokeGroup;
  v.velocity = velocity;
  v.gain = gain;
  // Linear balance: centre (0) passes both channels at unity.
  v.panL = 1.0f - (pan > 0.0f ? pan : 0.0f);
  v.panR = 1.0f + (pan < 0.0f ? pan : 0.0f);
  v.position = startPos;
  v.rate = spec.reverse ? -rate : rate;
  v.loop = loop;
  v.loopStart = ls;
  v.loopEnd = le;
  v.order = ++order_;
  v.env.setParams(currentEnvParams());
  v.env.reset();
  v.env.noteOn();
  return chosen;
}

int SamplePlayer::noteOn(int midiNote, float velocity) noexcept {
  if (!prepared_) return -1;
  const int note = clampInt(midiNote, 0, 127);
  if (!std::isfinite(velocity)) velocity = 0.0f;
  velocity = clampRange(velocity, 0.0f, 1.0f);

  SampleVoiceSpec spec;
  spec.sample = &mainSample_;
  spec.midiNote = note;
  spec.velocity = velocity;
  spec.rootNote = static_cast<int>(params_[pi(SamplerParam::RootNote)].load(std::memory_order_relaxed));
  spec.useRate = params_[pi(SamplerParam::RateMode)].load(std::memory_order_relaxed) >= 0.5f;
  spec.playbackRate = params_[pi(SamplerParam::PlaybackRate)].load(std::memory_order_relaxed);
  spec.pitchSemitones = params_[pi(SamplerParam::PitchSemitones)].load(std::memory_order_relaxed);
  spec.startOffset = params_[pi(SamplerParam::StartOffset)].load(std::memory_order_relaxed);
  spec.loop = params_[pi(SamplerParam::Loop)].load(std::memory_order_relaxed) >= 0.5f;
  spec.loopStart = params_[pi(SamplerParam::LoopStart)].load(std::memory_order_relaxed);
  spec.loopEnd = params_[pi(SamplerParam::LoopEnd)].load(std::memory_order_relaxed);
  spec.reverse = params_[pi(SamplerParam::Reverse)].load(std::memory_order_relaxed) >= 0.5f;
  spec.gain = 1.0f;
  spec.pan = 0.0f;
  spec.chokeGroup = 0;
  return start(spec);
}

void SamplePlayer::noteOff(int midiNote) noexcept {
  for (int i = 0; i < kMaxVoices; ++i) {
    Voice& v = voices_[i];
    if (v.active && v.note == midiNote && !v.env.isReleasing()) {
      v.env.noteOff();
    }
  }
}

void SamplePlayer::stopVoice(int index) noexcept {
  if (index < 0 || index >= kMaxVoices) return;
  deactivate(index);
}

void SamplePlayer::stopAll() noexcept {
  for (int i = 0; i < kMaxVoices; ++i) {
    voices_[i].active = false;
    voices_[i].note = -1;
    voices_[i].env.reset();
  }
  activeVoices_.store(0, std::memory_order_relaxed);
}

void SamplePlayer::choke(int chokeGroup) noexcept {
  if (chokeGroup == 0) return;
  for (int i = 0; i < kMaxVoices; ++i) {
    if (voices_[i].active && voices_[i].chokeGroup == chokeGroup) deactivate(i);
  }
}

bool SamplePlayer::voiceActive(int index) const noexcept {
  if (index < 0 || index >= kMaxVoices) return false;
  return voices_[index].active;
}

double SamplePlayer::voicePosition(int index) const noexcept {
  if (index < 0 || index >= kMaxVoices) return -1.0;
  const Voice& v = voices_[index];
  return v.active ? v.position : -1.0;
}

int SamplePlayer::voiceNote(int index) const noexcept {
  if (index < 0 || index >= kMaxVoices) return -1;
  const Voice& v = voices_[index];
  return v.active ? v.note : -1;
}

void SamplePlayer::render(float* left, float* right, int numFrames) noexcept {
  if (!left || !right || numFrames <= 0) return;
  if (!prepared_) {
    for (int i = 0; i < numFrames; ++i) {
      left[i] = 0.0f;
      right[i] = 0.0f;
    }
    return;
  }
  for (int i = 0; i < numFrames; ++i) {
    left[i] = 0.0f;
    right[i] = 0.0f;
  }

  const AdsrEnvelope::Params envP = currentEnvParams();
  const float masterGain = params_[pi(SamplerParam::Gain)].load(std::memory_order_relaxed);
  const float velScale = params_[pi(SamplerParam::VelocityScale)].load(std::memory_order_relaxed);
  int active = activeVoices_.load(std::memory_order_relaxed);

  for (int vi = 0; vi < kMaxVoices; ++vi) {
    Voice& v = voices_[vi];
    if (!v.active) continue;

    v.env.setParams(envP);
    const int frames = v.frames;
    const float* data = v.data;
    const double ls = v.loopStart;
    const double le = v.loopEnd;
    const double len = le - ls;
    const float velAmp = 1.0f - velScale * (1.0f - v.velocity);
    const float gL = v.gain * v.panL * velAmp * masterGain;
    const float gR = v.gain * v.panR * velAmp * masterGain;
    const double rate = v.rate;
    const bool reverse = rate < 0.0;
    const double framesD = static_cast<double>(frames);
    double pos = v.position;

    for (int i = 0; i < numFrames; ++i) {
      if (v.loop) {
        if (!reverse) {
          if (pos >= le) pos = ls + std::fmod(pos - ls, len);
        } else {
          if (pos < ls) {
            const double wrapped = std::fmod(ls - pos, len);
            pos = le - wrapped;
            if (pos >= le) pos -= len;
          }
        }
      } else {
        if (!reverse ? (pos >= framesD) : (pos < 0.0)) {
          v.active = false;
          v.note = -1;
          v.env.reset();
          --active;
          break;
        }
      }

      const float env = v.env.next();
      if (!v.env.isActive()) {
        v.active = false;
        v.note = -1;
        --active;
        break;
      }

      float sl = 0.0f;
      float sr = 0.0f;
      readStereoSample(data, frames, pos, sl, sr);
      const float amp = env;
      left[i] += sl * amp * gL;
      right[i] += sr * amp * gR;
      pos += rate;
    }
    if (v.active) v.position = pos;
  }

  for (int i = 0; i < numFrames; ++i) {
    left[i] = sanitizeOut(left[i]);
    right[i] = sanitizeOut(right[i]);
  }
  activeVoices_.store(active, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// DrumPads
// ---------------------------------------------------------------------------

DrumPads::DrumPads() noexcept {}

bool DrumPads::prepare(double sampleRate) { return player_.prepare(sampleRate); }

void DrumPads::reset() noexcept { player_.reset(); }

void DrumPads::setBaseNote(int midiNote) noexcept { baseNote_ = clampInt(midiNote, 0, 119); }

int DrumPads::padForNote(int midiNote) const noexcept {
  const int idx = midiNote - baseNote_;
  return (idx >= 0 && idx < kPadCount) ? idx : -1;
}

bool DrumPads::isPadValid(int pad) const noexcept {
  if (pad < 0 || pad >= kPadCount) return false;
  return pads_[pad].valid;
}

bool DrumPads::setPad(int pad, const SampleBuffer& sample, int rootNote, float gain, float pan,
                      int chokeGroup) noexcept {
  if (pad < 0 || pad >= kPadCount) return false;
  if (!sample.valid() || !std::isfinite(sample.sampleRate)) return false;
  Pad& p = pads_[pad];
  p.valid = true;
  p.sample = sample;
  p.rootNote = rootNote < 0 ? clampInt(baseNote_ + pad, 0, 127) : clampInt(rootNote, 0, 127);
  p.gain = saneValue(gain, 0.0f, 4.0f, 1.0f);
  p.pan = saneValue(pan, -1.0f, 1.0f, 0.0f);
  p.chokeGroup = clampInt(chokeGroup, 0, 31);
  return true;
}

void DrumPads::clearPad(int pad) noexcept {
  if (pad < 0 || pad >= kPadCount) return;
  pads_[pad].valid = false;
  pads_[pad].sample = SampleBuffer{};
}

int DrumPads::noteOn(int midiNote, float velocity) noexcept {
  const int idx = padForNote(midiNote);
  if (idx < 0 || !pads_[idx].valid) return -1;
  const Pad& p = pads_[idx];
  if (p.chokeGroup > 0) player_.choke(p.chokeGroup);

  SampleVoiceSpec spec;
  spec.sample = &p.sample;
  spec.midiNote = clampInt(midiNote, 0, 127);
  spec.velocity = velocity;
  spec.rootNote = p.rootNote;
  spec.useRate = false;
  spec.playbackRate = 1.0f;
  spec.pitchSemitones = 0.0f;
  spec.startOffset = 0.0f;
  spec.loop = false;
  spec.loopStart = 0.0f;
  spec.loopEnd = 1.0f;
  spec.reverse = false;
  spec.gain = p.gain;
  spec.pan = p.pan;
  spec.chokeGroup = p.chokeGroup;
  return player_.start(spec);
}

void DrumPads::noteOff(int midiNote) noexcept { player_.noteOff(clampInt(midiNote, 0, 127)); }

void DrumPads::render(float* left, float* right, int numFrames) noexcept {
  player_.render(left, right, numFrames);
}

}  // namespace lk::creator
