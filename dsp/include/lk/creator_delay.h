// LoopKit Creator — stereo delay DSP core (framework-agnostic, RT-safe).
//
// Contract: prepare() allocates; process() never allocates, locks, logs or
// throws. All bounds/defaults mirror the JS module registry in
// server/functions-server/creatorSpec.mjs (stereoDelay v1) — a JS test reads
// these literals and fails if they drift.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lk::creator {

inline constexpr float kDelayTimeMinMs = 1.0f;
inline constexpr float kDelayTimeMaxMs = 2000.0f;
inline constexpr float kDelayTimeDefaultMs = 375.0f;
inline constexpr float kDelayFeedbackMin = 0.0f;
inline constexpr float kDelayFeedbackMax = 0.95f;
inline constexpr float kDelayFeedbackDefault = 0.35f;
inline constexpr float kDelayMixMin = 0.0f;
inline constexpr float kDelayMixMax = 1.0f;
inline constexpr float kDelayMixDefault = 0.25f;

enum class DelayParam : int {
  TimeMs = 0,
  Feedback = 1,
  Mix = 2,
  Bypass = 3,
};

class StereoDelay {
 public:
  static constexpr int kMaxChannels = 2;
  static constexpr double kMinSampleRate = 8000.0;
  static constexpr double kMaxSampleRate = 192000.0;

  // Sample rate + channel count: pass once before processing. Allocates the
  // delay lines. Returns false on an unsupported configuration; the previous
  // prepared state is kept (or the object stays unprepared).
  bool prepare(double sampleRate, int numChannels = kMaxChannels);

  // Clears the delay lines and snaps smoothed values to their targets.
  void reset() noexcept;

  // RT-safe: clamps to the registry range, ignores non-finite values.
  void setParameter(DelayParam param, float value) noexcept;
  void setBypass(bool bypass) noexcept;

  // Audio: planar buffers, `numChannels` channels, `numFrames` frames.
  // Never allocates. Extra channels beyond the prepared count pass through dry.
  void process(const float* const* input, float* const* output, int numChannels, int numFrames) noexcept;

  float currentValue(DelayParam param) const noexcept;
  bool isPrepared() const noexcept { return prepared_; }
  double sampleRate() const noexcept { return sampleRate_; }
  int numChannels() const noexcept { return numChannels_; }
  // Delay module reports zero samples of latency.
  int latencySamples() const noexcept { return 0; }

 private:
  void snapSmoothers() noexcept;

  bool prepared_ = false;
  double sampleRate_ = 0.0;
  int numChannels_ = 0;
  size_t bufferSize_ = 0;   // power of two
  size_t bufferMask_ = 0;
  size_t writeIndex_ = 0;
  std::vector<float> buffers_[kMaxChannels];

  // Targets written by the control thread, read once per block.
  std::atomic<float> targetTimeMs_{kDelayTimeDefaultMs};
  std::atomic<float> targetFeedback_{kDelayFeedbackDefault};
  std::atomic<float> targetMix_{kDelayMixDefault};
  std::atomic<float> targetBypass_{0.0f};

  // Audio-thread state.
  float curTimeMs_ = kDelayTimeDefaultMs;
  float curFeedback_ = kDelayFeedbackDefault;
  float curMix_ = kDelayMixDefault;
  float curBypass_ = 0.0f;

  float timeCoeff_ = 1.0f;
  float gainCoeff_ = 1.0f;
  float bypassCoeff_ = 1.0f;
};

}  // namespace lk::creator
