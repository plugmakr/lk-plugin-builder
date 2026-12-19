// LoopKit Creator — shared ADSR envelope (framework-agnostic, RT-safe, header-only).
//
// Used by both instrument engines (PolySynth, SamplePlayer). Linear attack;
// exponential decay / sustain-approach / release (time constant sized so that
// the nominal stage time covers ~99% of the distance). next() advances one
// sample and returns the new level. Once release completes the stage becomes
// Idle and the level is exactly 0 — no denormal tails.
//
// All methods are allocation-free and branch-predictable enough for the audio
// path; setParams() only recomputes coefficients when a value actually changes.
#pragma once

#include <cmath>

namespace lk::creator {

class AdsrEnvelope {
 public:
  enum class Stage : int { Idle = 0, Attack = 1, Decay = 2, Sustain = 3, Release = 4 };

  struct Params {
    float attack = 0.005f;   // seconds
    float decay = 0.1f;      // seconds
    float sustain = 0.7f;    // 0..1
    float release = 0.1f;    // seconds
  };

  static constexpr float kMaxTimeSeconds = 10.0f;

  static float clampTime(float seconds) noexcept {
    if (!std::isfinite(seconds)) return 0.0f;
    if (seconds < 0.0f) return 0.0f;
    if (seconds > kMaxTimeSeconds) return kMaxTimeSeconds;
    return seconds;
  }

  static float clampUnit(float v) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
  }

  static Params clampParams(const Params& p) noexcept {
    Params c;
    c.attack = clampTime(p.attack);
    c.decay = clampTime(p.decay);
    c.sustain = clampUnit(p.sustain);
    c.release = clampTime(p.release);
    return c;
  }

  AdsrEnvelope() noexcept { recompute(); }

  void prepare(double sampleRate) noexcept {
    sampleRate_ = (sampleRate > 0.0 && std::isfinite(sampleRate)) ? sampleRate : 48000.0;
    recompute();
    reset();
  }

  // Clamps to [0, kMaxTimeSeconds] / [0, 1] and ignores nothing silently: a
  // non-finite value is treated as 0 (the calling engine filters bad input
  // before it reaches the envelope).
  void setParams(const Params& p) noexcept {
    const Params c = clampParams(p);
    if (c.attack == params_.attack && c.decay == params_.decay &&
        c.sustain == params_.sustain && c.release == params_.release) {
      return;
    }
    params_ = c;
    recompute();
  }

  const Params& params() const noexcept { return params_; }

  // Start (or retrigger) the attack from the current level.
  void noteOn() noexcept { stage_ = Stage::Attack; }

  // Release from the current level. Ignored when idle or already releasing.
  void noteOff() noexcept {
    if (stage_ == Stage::Idle || stage_ == Stage::Release) return;
    stage_ = Stage::Release;
  }

  void reset() noexcept {
    stage_ = Stage::Idle;
    level_ = 0.0f;
  }

  // Advance one sample and return the new envelope level in [0, 1].
  float next() noexcept {
    switch (stage_) {
      case Stage::Idle:
        return 0.0f;
      case Stage::Attack:
        level_ += attackInc_;
        if (level_ >= 1.0f) {
          level_ = 1.0f;
          stage_ = Stage::Decay;
        }
        break;
      case Stage::Decay:
        level_ = approach(level_, params_.sustain, decayCoeff_);
        if (level_ <= params_.sustain + 1e-4f) {
          level_ = params_.sustain;
          if (level_ <= 0.0f) {
            level_ = 0.0f;
            stage_ = Stage::Idle;
          } else {
            stage_ = Stage::Sustain;
          }
        }
        break;
      case Stage::Sustain:
        level_ = approach(level_, params_.sustain, decayCoeff_);
        if (params_.sustain <= 0.0f && level_ <= 0.0f) {
          level_ = 0.0f;
          stage_ = Stage::Idle;
        }
        break;
      case Stage::Release:
        level_ = approach(level_, 0.0f, releaseCoeff_);
        if (level_ <= kReleaseEnd) {
          level_ = 0.0f;
          stage_ = Stage::Idle;
        }
        break;
    }
    return level_;
  }

  Stage stage() const noexcept { return stage_; }
  float level() const noexcept { return level_; }
  bool isActive() const noexcept { return stage_ != Stage::Idle; }
  bool isReleasing() const noexcept { return stage_ == Stage::Release; }
  double sampleRate() const noexcept { return sampleRate_; }

 private:
  static constexpr float kReleaseEnd = 1e-4f;
  // exp(-4.6) ~= 0.01: the nominal stage time covers ~99% of the travel.
  static constexpr double kDecayTau = 4.6;

  static float approach(float level, float target, float coeff) noexcept {
    const float next = level + (target - level) * coeff;
    const float diff = next - target;
    if (diff > -1e-6f && diff < 1e-6f) return target;
    return next;
  }

  static float coeffFor(float seconds, double sr) noexcept {
    if (seconds <= 0.0f) return 1.0f;
    return static_cast<float>(1.0 - std::exp(-kDecayTau / (static_cast<double>(seconds) * sr)));
  }

  void recompute() noexcept {
    const double aSamples = static_cast<double>(params_.attack) * sampleRate_;
    attackInc_ = (aSamples < 1.0) ? 1.0f : static_cast<float>(1.0 / aSamples);
    decayCoeff_ = coeffFor(params_.decay, sampleRate_);
    releaseCoeff_ = coeffFor(params_.release, sampleRate_);
  }

  Params params_{};
  double sampleRate_ = 48000.0;
  float attackInc_ = 1.0f;
  float decayCoeff_ = 1.0f;
  float releaseCoeff_ = 1.0f;
  float level_ = 0.0f;
  Stage stage_ = Stage::Idle;
};

}  // namespace lk::creator
