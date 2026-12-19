// LoopKit Creator — 16-step rhythmic gate step-sequencer implementation.
#include "lk/creator_seq.h"

#include <cmath>

namespace lk::creator {
namespace {

struct SeqSpec {
  const char* name;
  float min;
  float max;
  float def;
  bool discrete;
  bool isBool;
};

constexpr SeqSpec kSeqSpecs[kSeqParamCount] = {
    /* RateHz   */ {"rateHz", 0.1f, 40.0f, 4.0f, false, false},
    /* Length   */ {"length", 1.0f, 16.0f, 16.0f, true, false},
    /* Pattern  */ {"pattern", 0.0f, 65535.0f, 4369.0f, true, false},
    /* SmoothMs */ {"smoothMs", 0.0f, 50.0f, 5.0f, false, false},
    /* Depth    */ {"depth", 0.0f, 1.0f, 1.0f, false, false},
    /* Mix      */ {"mix", 0.0f, 1.0f, 1.0f, false, false},
};

constexpr float kDenormalFloor = 1e-18f;

inline float clampRange(float v, float lo, float hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline float flushDenormal(float x) noexcept {
  return (x > -kDenormalFloor && x < kDenormalFloor) ? 0.0f : x;
}

}  // namespace

StepSequencer::StepSequencer() noexcept {
  for (int i = 0; i < kSeqParamCount; ++i) {
    params_[i].store(kSeqSpecs[i].def, std::memory_order_relaxed);
  }
}

const SeqParamDef* StepSequencer::paramDefs() noexcept {
  static const SeqParamDef defs[kSeqParamCount] = {
      {kSeqSpecs[0].name, kSeqSpecs[0].min, kSeqSpecs[0].max, kSeqSpecs[0].def, kSeqSpecs[0].isBool},
      {kSeqSpecs[1].name, kSeqSpecs[1].min, kSeqSpecs[1].max, kSeqSpecs[1].def, kSeqSpecs[1].isBool},
      {kSeqSpecs[2].name, kSeqSpecs[2].min, kSeqSpecs[2].max, kSeqSpecs[2].def, kSeqSpecs[2].isBool},
      {kSeqSpecs[3].name, kSeqSpecs[3].min, kSeqSpecs[3].max, kSeqSpecs[3].def, kSeqSpecs[3].isBool},
      {kSeqSpecs[4].name, kSeqSpecs[4].min, kSeqSpecs[4].max, kSeqSpecs[4].def, kSeqSpecs[4].isBool},
      {kSeqSpecs[5].name, kSeqSpecs[5].min, kSeqSpecs[5].max, kSeqSpecs[5].def, kSeqSpecs[5].isBool},
  };
  return defs;
}

bool StepSequencer::prepare(double sampleRate) noexcept {
  if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) return false;
  sampleRate_ = sampleRate;
  prepared_ = true;
  reset();
  return true;
}

void StepSequencer::reset() noexcept {
  stepPos_ = 0.0;
  stepIndex_ = 0;
  gain_ = 1.0f;
}

void StepSequencer::setParam(SeqParam param, float value) noexcept {
  setParam(static_cast<int>(param), value);
}

void StepSequencer::setParam(int index, float value) noexcept {
  if (index < 0 || index >= kSeqParamCount) return;
  if (!std::isfinite(value)) return;
  const SeqSpec& s = kSeqSpecs[index];
  float v = clampRange(value, s.min, s.max);
  if (s.discrete) v = std::round(v);
  params_[index].store(v, std::memory_order_relaxed);
}

float StepSequencer::getParam(SeqParam param) const noexcept {
  return getParam(static_cast<int>(param));
}

float StepSequencer::getParam(int index) const noexcept {
  if (index < 0 || index >= kSeqParamCount) return 0.0f;
  return params_[index].load(std::memory_order_relaxed);
}

void StepSequencer::advanceClock(double frames) noexcept {
  if (frames <= 0.0) return;
  const float rateHz = params_[0].load(std::memory_order_relaxed);
  const int length = static_cast<int>(params_[1].load(std::memory_order_relaxed));
  const double stepFrames = sampleRate_ / static_cast<double>(rateHz > 0.0f ? rateHz : 1.0f);
  double pos = stepPos_ + frames;
  while (pos >= stepFrames) {
    pos -= stepFrames;
    stepIndex_ = (stepIndex_ + 1) % length;
  }
  stepPos_ = pos;
}

void StepSequencer::process(float* l, float* r, int frames) noexcept {
  if (!l || !r || frames <= 0) return;
  if (!prepared_) return;

  const float rateHz = params_[0].load(std::memory_order_relaxed);
  const int length = static_cast<int>(params_[1].load(std::memory_order_relaxed));
  const int pattern = static_cast<int>(params_[2].load(std::memory_order_relaxed));
  const float smoothMs = params_[3].load(std::memory_order_relaxed);
  const float depth = params_[4].load(std::memory_order_relaxed);
  const float mix = params_[5].load(std::memory_order_relaxed);

  if (depth <= 0.0f || mix <= 0.0f) {
    advanceClock(static_cast<double>(frames));
    return;  // exact transparent bypass
  }

  const double stepFrames = sampleRate_ / static_cast<double>(rateHz > 0.0f ? rateHz : 1.0f);
  const int len = length < 1 ? 1 : (length > kSeqMaxSteps ? kSeqMaxSteps : length);
  if (stepIndex_ < 0 || stepIndex_ >= len) stepIndex_ %= len;
  if (stepIndex_ < 0) stepIndex_ = 0;

  const double smoothSamples = static_cast<double>(smoothMs) * 0.001 * sampleRate_;
  const float rampStep = smoothSamples >= 1.0 ? static_cast<float>(1.0 / smoothSamples) : 1.0f;
  const float dryGain = 1.0f - mix;

  for (int i = 0; i < frames; ++i) {
    while (stepPos_ >= stepFrames) {
      stepPos_ -= stepFrames;
      stepIndex_ = (stepIndex_ + 1) % len;
    }
    const bool open = ((static_cast<uint32_t>(pattern) >> stepIndex_) & 1u) != 0u;
    const float target = open ? 1.0f : (1.0f - depth);
    if (gain_ < target) {
      gain_ += rampStep;
      if (gain_ > target) gain_ = target;
    } else if (gain_ > target) {
      gain_ -= rampStep;
      if (gain_ < target) gain_ = target;
    }
    if (gain_ < 0.0f) gain_ = 0.0f;
    if (gain_ > 1.0f) gain_ = 1.0f;

    const float g = flushDenormal(dryGain + mix * gain_);
    l[i] = flushDenormal(l[i] * g);
    r[i] = flushDenormal(r[i] * g);
    stepPos_ += 1.0;
  }
}

void StepSequencer::processAdditive(const float* l, const float* r, float* outL, float* outR,
                                    int frames) noexcept {
  if (!l || !r || !outL || !outR || frames <= 0) return;
  if (!prepared_) return;

  const float rateHz = params_[0].load(std::memory_order_relaxed);
  const int length = static_cast<int>(params_[1].load(std::memory_order_relaxed));
  const int pattern = static_cast<int>(params_[2].load(std::memory_order_relaxed));
  const float smoothMs = params_[3].load(std::memory_order_relaxed);
  const float depth = params_[4].load(std::memory_order_relaxed);
  const float mix = params_[5].load(std::memory_order_relaxed);

  if (depth <= 0.0f || mix <= 0.0f) {
    advanceClock(static_cast<double>(frames));
    return;  // contributes nothing
  }

  const double stepFrames = sampleRate_ / static_cast<double>(rateHz > 0.0f ? rateHz : 1.0f);
  const int len = length < 1 ? 1 : (length > kSeqMaxSteps ? kSeqMaxSteps : length);
  if (stepIndex_ < 0 || stepIndex_ >= len) stepIndex_ %= len;
  if (stepIndex_ < 0) stepIndex_ = 0;

  const double smoothSamples = static_cast<double>(smoothMs) * 0.001 * sampleRate_;
  const float rampStep = smoothSamples >= 1.0 ? static_cast<float>(1.0 / smoothSamples) : 1.0f;

  for (int i = 0; i < frames; ++i) {
    while (stepPos_ >= stepFrames) {
      stepPos_ -= stepFrames;
      stepIndex_ = (stepIndex_ + 1) % len;
    }
    const bool open = ((static_cast<uint32_t>(pattern) >> stepIndex_) & 1u) != 0u;
    const float target = open ? 1.0f : (1.0f - depth);
    if (gain_ < target) {
      gain_ += rampStep;
      if (gain_ > target) gain_ = target;
    } else if (gain_ > target) {
      gain_ -= rampStep;
      if (gain_ < target) gain_ = target;
    }
    if (gain_ < 0.0f) gain_ = 0.0f;
    if (gain_ > 1.0f) gain_ = 1.0f;

    const float g = flushDenormal(mix * gain_);
    outL[i] = flushDenormal(outL[i] + l[i] * g);
    outR[i] = flushDenormal(outR[i] + r[i] * g);
    stepPos_ += 1.0;
  }
}

}  // namespace lk::creator
