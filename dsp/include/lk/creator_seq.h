// LoopKit Creator — 16-step rhythmic gate step-sequencer effect engine.
//
// Trance-gate style rhythmic amplitude gate over stereo audio. The sequencer
// advances through `length` steps (1..16) at `rateHz` steps per second; the
// `pattern` bitmask selects which steps are open (1) or closed (0), LSB =
// step 0. A closed step attenuates the signal by `depth` (gain 1 - depth);
// `depth` 1 fully mutes closed steps, `depth` 0 is bypass-transparent.
//
// `smoothMs` applies a linear attack/release ramp (in ms) between the current
// gain and the target gain of the current step, guaranteeing click-free
// transitions. smoothMs 0 snaps immediately (sample-exact gating).
//
// Output is stereo-linked (the same gate gain is applied to left and right).
//
// Two render entry points share the same clock state:
//   process(l, r, frames)                  in-place: x * ((1 - mix) + mix * g)
//   processAdditive(l, r, outL, outR, n)   out += x * (mix * g)   (wet add)
// where g in [0, 1] is the smoothed gate gain. When mix <= 0 or depth <= 0
// process() is an exact bit-identical passthrough (the step clock still
// advances so timing stays consistent if parameters are raised later).
//
// Contract: prepare() allocates nothing; setParam/reset/process never
// allocate, lock, log or throw. Denormal-safe (gate gain is bounded and the
// output is flushed to exact zero at tiny magnitudes).
#pragma once

#include <atomic>
#include <cstdint>

namespace lk::creator {

enum class SeqParam : int {
  RateHz = 0,   // steps per second, 0.1..40 (default 4)
  Length = 1,   // number of active steps, 1..16 integer (default 16)
  Pattern = 2,  // 16-bit step bitmask, LSB = step 0, 0..65535 (default 4369 = 0x1111)
  SmoothMs = 3, // attack/release ramp in ms, 0..50 (default 5)
  Depth = 4,    // 0..1 (closed-step attenuation; 1 = full mute, default 1)
  Mix = 5,      // 0..1 (default 1)
  Count = 6,
};

inline constexpr int kSeqParamCount = static_cast<int>(SeqParam::Count);
inline constexpr int kSeqMaxSteps = 16;
inline constexpr float kSeqRateHzMin = 0.1f;
inline constexpr float kSeqRateHzMax = 40.0f;
inline constexpr float kSeqRateHzDefault = 4.0f;
inline constexpr int kSeqLengthDefault = 16;
inline constexpr int kSeqPatternDefault = 4369;  // 0x1111
inline constexpr float kSeqSmoothMsMin = 0.0f;
inline constexpr float kSeqSmoothMsMax = 50.0f;
inline constexpr float kSeqSmoothMsDefault = 5.0f;
inline constexpr float kSeqDepthDefault = 1.0f;
inline constexpr float kSeqMixDefault = 1.0f;

struct SeqParamDef {
  const char* name;
  float min;
  float max;
  float def;
  bool isBool;
};

class StepSequencer {
 public:
  static constexpr double kMinSampleRate = 8000.0;
  static constexpr double kMaxSampleRate = 192000.0;

  StepSequencer() noexcept;

  // Pass once before processing. Returns false (previous state kept) on an
  // unsupported sample rate. Allocates nothing.
  bool prepare(double sampleRate) noexcept;
  // Clears the gate clock, resets step index to 0 and snaps gain to 1.
  // Keeps parameter values.
  void reset() noexcept;

  static int paramCount() noexcept { return kSeqParamCount; }
  static const SeqParamDef* paramDefs() noexcept;

  // RT-safe: clamps to range, rounds discrete params, ignores non-finite.
  void setParam(SeqParam param, float value) noexcept;
  void setParam(int index, float value) noexcept;
  float getParam(SeqParam param) const noexcept;
  float getParam(int index) const noexcept;

  // In-place stereo block: L/R = input * ((1 - mix) + mix * smoothed gate).
  // Pass-through (bit-identical) when unprepared, null, or mix/depth 0.
  void process(float* l, float* r, int frames) noexcept;

  // Additive variant: outL/outR += input * (mix * smoothed gate).
  // Input buffers are not modified; outL/outR must not alias l/r.
  void processAdditive(const float* l, const float* r, float* outL, float* outR,
                       int frames) noexcept;

  bool isPrepared() const noexcept { return prepared_; }
  double sampleRate() const noexcept { return sampleRate_; }
  int stepIndex() const noexcept { return stepIndex_; }
  float currentGain() const noexcept { return gain_; }
  int latencySamples() const noexcept { return 0; }

 private:
  void advanceClock(double frames) noexcept;

  bool prepared_ = false;
  double sampleRate_ = 48000.0;
  std::atomic<float> params_[kSeqParamCount];

  // Audio-thread state.
  double stepPos_ = 0.0;  // frames elapsed in the current step
  int stepIndex_ = 0;
  float gain_ = 1.0f;     // smoothed gate gain in [0, 1]
};

}  // namespace lk::creator
