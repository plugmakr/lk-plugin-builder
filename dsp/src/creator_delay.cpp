// LoopKit Creator — stereo delay DSP core implementation.
#include "lk/creator_delay.h"

#include <algorithm>
#include <cmath>

namespace lk::creator {

namespace {
// Delay-line writes are bounded so an extreme input can never run away even
// with feedback at its maximum. Output remains finite for any input.
inline constexpr float kWriteLimit = 16.0f;
inline constexpr float kDenormalFloor = 1e-25f;

inline float sanitize(float x) noexcept {
  if (!std::isfinite(x)) return 0.0f;
  if (x > kWriteLimit) return kWriteLimit;
  if (x < -kWriteLimit) return -kWriteLimit;
  return x;
}

inline float flushDenormal(float x) noexcept {
  return (x > -kDenormalFloor && x < kDenormalFloor) ? 0.0f : x;
}

inline float clampRange(float v, float lo, float hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline double clampDouble(double v, double lo, double hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline size_t nextPowerOfTwo(size_t v) noexcept {
  size_t n = 1;
  while (n < v) n <<= 1;
  return n;
}

// One-pole smoothing coefficient for a given time constant in seconds.
inline float smoothingCoeff(double sampleRate, double seconds) noexcept {
  return static_cast<float>(1.0 - std::exp(-1.0 / (sampleRate * seconds)));
}
}  // namespace

bool StereoDelay::prepare(double sampleRate, int numChannels) {
  if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) return false;
  if (numChannels < 1 || numChannels > kMaxChannels) return false;

  const double maxDelaySamples = sampleRate * (static_cast<double>(kDelayTimeMaxMs) / 1000.0);
  const size_t needed = static_cast<size_t>(std::ceil(maxDelaySamples)) + 4;
  const size_t size = nextPowerOfTwo(needed);

  for (int ch = 0; ch < kMaxChannels; ++ch) {
    buffers_[ch].assign(ch < numChannels ? size : 0, 0.0f);
  }
  sampleRate_ = sampleRate;
  numChannels_ = numChannels;
  bufferSize_ = size;
  bufferMask_ = size - 1;
  writeIndex_ = 0;

  timeCoeff_ = smoothingCoeff(sampleRate, 0.020);
  gainCoeff_ = smoothingCoeff(sampleRate, 0.020);
  bypassCoeff_ = smoothingCoeff(sampleRate, 0.010);

  prepared_ = true;
  snapSmoothers();
  return true;
}

void StereoDelay::reset() noexcept {
  for (int ch = 0; ch < kMaxChannels; ++ch) {
    std::fill(buffers_[ch].begin(), buffers_[ch].end(), 0.0f);
  }
  writeIndex_ = 0;
  snapSmoothers();
}

void StereoDelay::snapSmoothers() noexcept {
  curTimeMs_ = targetTimeMs_.load(std::memory_order_relaxed);
  curFeedback_ = targetFeedback_.load(std::memory_order_relaxed);
  curMix_ = targetMix_.load(std::memory_order_relaxed);
  curBypass_ = targetBypass_.load(std::memory_order_relaxed);
}

void StereoDelay::setParameter(DelayParam param, float value) noexcept {
  if (!std::isfinite(value)) return;
  switch (param) {
    case DelayParam::TimeMs:
      targetTimeMs_.store(clampRange(value, kDelayTimeMinMs, kDelayTimeMaxMs), std::memory_order_relaxed);
      break;
    case DelayParam::Feedback:
      targetFeedback_.store(clampRange(value, kDelayFeedbackMin, kDelayFeedbackMax), std::memory_order_relaxed);
      break;
    case DelayParam::Mix:
      targetMix_.store(clampRange(value, kDelayMixMin, kDelayMixMax), std::memory_order_relaxed);
      break;
    case DelayParam::Bypass:
      targetBypass_.store(value >= 0.5f ? 1.0f : 0.0f, std::memory_order_relaxed);
      break;
  }
}

void StereoDelay::setBypass(bool bypass) noexcept {
  targetBypass_.store(bypass ? 1.0f : 0.0f, std::memory_order_relaxed);
}

float StereoDelay::currentValue(DelayParam param) const noexcept {
  switch (param) {
    case DelayParam::TimeMs: return curTimeMs_;
    case DelayParam::Feedback: return curFeedback_;
    case DelayParam::Mix: return curMix_;
    case DelayParam::Bypass: return curBypass_;
  }
  return 0.0f;
}

void StereoDelay::process(const float* const* input, float* const* output, int numChannels, int numFrames) noexcept {
  if (numChannels <= 0 || numFrames <= 0 || !input || !output) return;

  if (!prepared_) {
    for (int ch = 0; ch < numChannels; ++ch) {
      if (!input[ch] || !output[ch]) continue;
      for (int i = 0; i < numFrames; ++i) output[ch][i] = sanitize(input[ch][i]);
    }
    return;
  }

  const float targetTime = targetTimeMs_.load(std::memory_order_relaxed);
  const float targetFeedback = targetFeedback_.load(std::memory_order_relaxed);
  const float targetMix = targetMix_.load(std::memory_order_relaxed);
  const float targetBypass = targetBypass_.load(std::memory_order_relaxed);

  const double samplesPerMs = sampleRate_ * 0.001;
  const double maxDelay = static_cast<double>(bufferSize_ - 2);
  const double bufferSize = static_cast<double>(bufferSize_);

  for (int i = 0; i < numFrames; ++i) {
    // --- per-sample parameter smoothing (no stored value is mutated by automation) ---
    curTimeMs_ += (targetTime - curTimeMs_) * timeCoeff_;
    curFeedback_ += (targetFeedback - curFeedback_) * gainCoeff_;
    curMix_ += (targetMix - curMix_) * gainCoeff_;
    curBypass_ += (targetBypass - curBypass_) * bypassCoeff_;
    if (std::fabs(targetTime - curTimeMs_) < 1e-4f) curTimeMs_ = targetTime;
    if (std::fabs(targetFeedback - curFeedback_) < 1e-6f) curFeedback_ = targetFeedback;
    if (std::fabs(targetMix - curMix_) < 1e-6f) curMix_ = targetMix;
    if (std::fabs(targetBypass - curBypass_) < 1e-5f) curBypass_ = targetBypass;

    const double delaySamples = clampDouble(curTimeMs_ * samplesPerMs, 1.0, maxDelay);

    // Oldest-to-newest fractional read, relative to the slot about to be written.
    double readPos = static_cast<double>(writeIndex_) - delaySamples;
    while (readPos < 0.0) readPos += bufferSize;
    const size_t idx0 = static_cast<size_t>(readPos) & bufferMask_;
    const size_t idx1 = (idx0 + 1) & bufferMask_;
    const float frac = static_cast<float>(readPos - std::floor(readPos));

    const float mix = curMix_;
    const float feedback = curFeedback_;
    const float bypass = curBypass_;

    for (int ch = 0; ch < numChannels; ++ch) {
      const float* in = input[ch];
      float* out = output[ch];
      if (!in || !out) continue;
      const float dry = sanitize(in[i]);
      if (ch >= numChannels_ || ch >= kMaxChannels) {
        out[i] = dry;
        continue;
      }
      const float* buf = buffers_[ch].data();
      const float delayed = flushDenormal(buf[idx0] + (buf[idx1] - buf[idx0]) * frac);

      // Feedback loop write, bounded so it can never diverge.
      const float toWrite = sanitize(dry + delayed * feedback);
      buffers_[ch][writeIndex_] = toWrite;

      const float wet = dry * (1.0f - mix) + delayed * mix;
      out[i] = wet * (1.0f - bypass) + dry * bypass;
      if (!std::isfinite(out[i])) out[i] = 0.0f;
    }

    writeIndex_ = (writeIndex_ + 1) & bufferMask_;
  }
}

}  // namespace lk::creator
