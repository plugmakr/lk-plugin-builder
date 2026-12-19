// LoopKit Creator — effect chain DSP core implementation.
//
// Hand-written, dependency-free DSP: every effect is a small, deterministic
// class. Bounds/defaults live in the ParamDef tables below and are mirrored
// in server/functions-server/creatorSpec.mjs MODULES (asserted by test).
#include "lk/creator_chain.h"

#include "lk/creator_delay.h"
#include "lk/creator_seq.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace lk::creator {

namespace {

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kDenormalFloor = 1e-25f;

inline float clampf(float v, float lo, float hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

inline float sanitize(float x) noexcept {
  if (!std::isfinite(x)) return 0.0f;
  if (x > 16.0f) return 16.0f;
  if (x < -16.0f) return -16.0f;
  return x;
}

inline float flushDenormal(float x) noexcept {
  return (x > -kDenormalFloor && x < kDenormalFloor) ? 0.0f : x;
}

inline float dbToLin(float db) noexcept { return std::pow(10.0f, db * 0.05f); }

inline float linToDb(float x) noexcept {
  return 20.0f * std::log10(std::max(x, 1e-9f));
}

// Power-of-two circular delay line with fractional (linear) read.
class DelayLine {
 public:
  void init(size_t minSize) {
    size_t n = 1;
    while (n < minSize) n <<= 1;
    buf_.assign(n, 0.0f);
    mask_ = n - 1;
    w_ = 0;
  }
  void clear() noexcept {
    std::fill(buf_.begin(), buf_.end(), 0.0f);
    w_ = 0;
  }
  size_t size() const noexcept { return buf_.size(); }
  inline float readFrac(float delay) const noexcept {
    const float n = static_cast<float>(buf_.size());
    if (delay < 1.0f) delay = 1.0f;
    if (delay > n - 2.0f) delay = n - 2.0f;
    float rp = static_cast<float>(w_) - delay;
    while (rp < 0.0f) rp += n;
    const size_t i0 = static_cast<size_t>(rp) & mask_;
    const size_t i1 = (i0 + 1) & mask_;
    const float f = rp - std::floor(rp);
    return flushDenormal(buf_[i0] + (buf_[i1] - buf_[i0]) * f);
  }
  inline void write(float v) noexcept {
    buf_[w_] = v;
    w_ = (w_ + 1) & mask_;
  }

 private:
  std::vector<float> buf_;
  size_t mask_ = 0;
  size_t w_ = 0;
};

// RBJ cookbook biquad, transposed direct form II, a0 normalized to 1.
struct Biquad {
  float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
  float z1 = 0.0f, z2 = 0.0f;

  void clear() noexcept { z1 = 0.0f; z2 = 0.0f; }
  inline float process(float x) noexcept {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return flushDenormal(y);
  }
  void setLowShelf(float sr, float f, float db) noexcept {
    const float A = std::pow(10.0f, db / 40.0f);
    const float w0 = 2.0f * kPi * clampf(f, 10.0f, sr * 0.45f) / sr;
    const float cw = std::cos(w0), sw = std::sin(w0);
    const float alpha = sw / (2.0f * 0.70710678f);
    const float sq = 2.0f * std::sqrt(A) * alpha;
    const float a0 = (A + 1) + (A - 1) * cw + sq;
    b0 = A * ((A + 1) - (A - 1) * cw + sq) / a0;
    b1 = 2 * A * ((A - 1) - (A + 1) * cw) / a0;
    b2 = A * ((A + 1) - (A - 1) * cw - sq) / a0;
    a1 = -2 * ((A - 1) + (A + 1) * cw) / a0;
    a2 = ((A + 1) + (A - 1) * cw - sq) / a0;
  }
  void setHighShelf(float sr, float f, float db) noexcept {
    const float A = std::pow(10.0f, db / 40.0f);
    const float w0 = 2.0f * kPi * clampf(f, 10.0f, sr * 0.45f) / sr;
    const float cw = std::cos(w0), sw = std::sin(w0);
    const float alpha = sw / (2.0f * 0.70710678f);
    const float sq = 2.0f * std::sqrt(A) * alpha;
    const float a0 = (A + 1) - (A - 1) * cw + sq;
    b0 = A * ((A + 1) + (A - 1) * cw + sq) / a0;
    b1 = -2 * A * ((A - 1) + (A + 1) * cw) / a0;
    b2 = A * ((A + 1) + (A - 1) * cw - sq) / a0;
    a1 = 2 * ((A - 1) - (A + 1) * cw) / a0;
    a2 = ((A + 1) - (A - 1) * cw - sq) / a0;
  }
  void setPeak(float sr, float f, float q, float db) noexcept {
    const float A = std::pow(10.0f, db / 40.0f);
    const float w0 = 2.0f * kPi * clampf(f, 10.0f, sr * 0.45f) / sr;
    const float cw = std::cos(w0), sw = std::sin(w0);
    const float alpha = sw / (2.0f * q);
    const float a0 = 1 + alpha / A;
    b0 = (1 + alpha * A) / a0;
    b1 = (-2 * cw) / a0;
    b2 = (1 - alpha * A) / a0;
    a1 = (-2 * cw) / a0;
    a2 = (1 - alpha / A) / a0;
  }
  void setLowPass(float sr, float f, float q) noexcept {
    const float w0 = 2.0f * kPi * clampf(f, 10.0f, sr * 0.45f) / sr;
    const float cw = std::cos(w0), sw = std::sin(w0);
    const float alpha = sw / (2.0f * q);
    const float a0 = 1 + alpha;
    b0 = ((1 - cw) * 0.5f) / a0;
    b1 = (1 - cw) / a0;
    b2 = ((1 - cw) * 0.5f) / a0;
    a1 = (-2 * cw) / a0;
    a2 = (1 - alpha) / a0;
  }
};

// Shared scaffolding: parameter smoothing (per 256-frame chunk), uniform bypass
// crossfade on the LAST parameter of every effect, in-place chunked render.
class BaseEffect : public Effect {
 public:
  BaseEffect(const ParamDef* defs, int n) : defs_(defs), n_(n) {
    for (int i = 0; i < n_; ++i) {
      target_[i] = defs_[i].def;
      cur_[i] = defs_[i].def;
    }
  }
  bool prepare(double sampleRate) override {
    if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) return false;
    sr_ = sampleRate;
    for (int i = 0; i < n_; ++i) {
      target_[i] = defs_[i].def;
      cur_[i] = defs_[i].def;
    }
    dryL_.assign(kChunk, 0.0f);
    dryR_.assign(kChunk, 0.0f);
    onReset();
    if (!onPrepare()) return false;
    prepared_ = true;
    return true;
  }
  void reset() noexcept override {
    for (int i = 0; i < n_; ++i) cur_[i] = target_[i];
    onReset();
  }
  int paramCount() const noexcept override { return n_; }
  const ParamDef* paramDefs() const noexcept override { return defs_; }
  void setParam(int index, float value) noexcept override {
    if (index < 0 || index >= n_ || !std::isfinite(value)) return;
    target_[index] = defs_[index].isBool ? (value >= 0.5f ? 1.0f : 0.0f)
                                         : clampf(value, defs_[index].min, defs_[index].max);
  }
  float getParam(int index) const noexcept override {
    if (index < 0 || index >= n_) return 0.0f;
    return defs_[index].isBool ? target_[index] : cur_[index];
  }
  void process(float* l, float* r, int frames) noexcept override {
    if (!prepared_ || !l || !r || frames <= 0) return;
    int offset = 0;
    while (offset < frames) {
      const int chunk = std::min(kChunk, frames - offset);
      const float k = 1.0f - std::exp(-static_cast<float>(chunk) / static_cast<float>(sr_ * 0.02));
      for (int i = 0; i < n_; ++i) {
        if (defs_[i].isBool) {
          cur_[i] = target_[i];
        } else {
          cur_[i] += (target_[i] - cur_[i]) * k;
          const float tol = 1e-6f * std::max(1.0f, std::fabs(target_[i]));
          if (std::fabs(target_[i] - cur_[i]) < tol) cur_[i] = target_[i];
        }
      }
      float* L = l + offset;
      float* R = r + offset;
      const float bypass = cur_[n_ - 1];
      if (bypass < 0.9999f) {
        const bool crossfade = bypass > 0.0001f;
        if (crossfade) {
          std::memcpy(dryL_.data(), L, static_cast<size_t>(chunk) * sizeof(float));
          std::memcpy(dryR_.data(), R, static_cast<size_t>(chunk) * sizeof(float));
        }
        render(L, R, chunk);
        if (crossfade) {
          for (int i = 0; i < chunk; ++i) {
            L[i] = L[i] * (1.0f - bypass) + dryL_[i] * bypass;
            R[i] = R[i] * (1.0f - bypass) + dryR_[i] * bypass;
          }
        }
        for (int i = 0; i < chunk; ++i) {
          if (!std::isfinite(L[i])) L[i] = 0.0f;
          if (!std::isfinite(R[i])) R[i] = 0.0f;
        }
      }
      offset += chunk;
    }
  }

 protected:
  static constexpr int kChunk = 256;
  virtual void onReset() noexcept {}
  virtual bool onPrepare() { return true; }
  virtual void render(float* l, float* r, int n) noexcept = 0;
  double sr_ = 48000.0;
  bool prepared_ = false;
  const ParamDef* defs_;
  int n_;
  float target_[kMaxParamsPerEffect] = {};
  float cur_[kMaxParamsPerEffect] = {};
  std::vector<float> dryL_, dryR_;
};

// ── stereoDelay ────────────────────────────────────────────────────────────
const ParamDef kDelayDefs[] = {
    {"timeMs", 1, 2000, 375, false},
    {"feedback", 0, 0.95f, 0.35f, false},
    {"mix", 0, 1, 0.25f, false},
    {"bypass", 0, 1, 0, true},
};
class DelayEffect : public BaseEffect {
 public:
  DelayEffect() : BaseEffect(kDelayDefs, 4) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::StereoDelay); }

 protected:
  bool onPrepare() override { return inner_.prepare(sr_, 2); }
  void onReset() noexcept override {
    // Push the settled values into the wrapped StereoDelay BEFORE its reset so
    // its smoothers snap to the values the rest of the engine sees.
    apply();
    inner_.reset();
  }
  void render(float* l, float* r, int n) noexcept override {
    apply();
    const float* in[2] = {l, r};
    float* out[2] = {l, r};
    inner_.process(in, out, 2, n);
  }

 private:
  void apply() noexcept {
    inner_.setParameter(DelayParam::TimeMs, cur_[0]);
    inner_.setParameter(DelayParam::Feedback, cur_[1]);
    inner_.setParameter(DelayParam::Mix, cur_[2]);
    inner_.setBypass(false);
  }
  StereoDelay inner_;
};

// ── toneEQ ─────────────────────────────────────────────────────────────────
const ParamDef kToneEQDefs[] = {
    {"lowDb", -18, 18, 0, false},
    {"midDb", -18, 18, 0, false},
    {"midFreq", 200, 6000, 1000, false},
    {"highDb", -18, 18, 0, false},
    {"bypass", 0, 1, 0, true},
};
class ToneEQEffect : public BaseEffect {
 public:
  ToneEQEffect() : BaseEffect(kToneEQDefs, 5) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::ToneEQ); }

 protected:
  void onReset() noexcept override {
    for (int c = 0; c < 2; ++c)
      for (int b = 0; b < 3; ++b) bq_[c][b].clear();
  }
  void render(float* l, float* r, int n) noexcept override {
    const float sr = static_cast<float>(sr_);
    for (int c = 0; c < 2; ++c) {
      bq_[c][0].setLowShelf(sr, 200.0f, cur_[0]);
      bq_[c][1].setPeak(sr, cur_[2], 1.0f, cur_[1]);
      bq_[c][2].setHighShelf(sr, 4000.0f, cur_[3]);
      float* x = c == 0 ? l : r;
      for (int i = 0; i < n; ++i) {
        x[i] = sanitize(bq_[c][2].process(bq_[c][1].process(bq_[c][0].process(sanitize(x[i])))));
      }
    }
  }

 private:
  Biquad bq_[2][3];
};

// ── lowPass ────────────────────────────────────────────────────────────────
const ParamDef kLowPassDefs[] = {
    {"cutoffHz", 20, 20000, 8000, false},
    {"resonance", 0.5f, 12, 0.707f, false},
    {"bypass", 0, 1, 0, true},
};
class LowPassEffect : public BaseEffect {
 public:
  LowPassEffect() : BaseEffect(kLowPassDefs, 3) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::LowPass); }

 protected:
  void onReset() noexcept override { bq_[0].clear(); bq_[1].clear(); }
  void render(float* l, float* r, int n) noexcept override {
    const float sr = static_cast<float>(sr_);
    bq_[0].setLowPass(sr, cur_[0], cur_[1]);
    bq_[1].setLowPass(sr, cur_[0], cur_[1]);
    for (int i = 0; i < n; ++i) {
      l[i] = sanitize(bq_[0].process(sanitize(l[i])));
      r[i] = sanitize(bq_[1].process(sanitize(r[i])));
    }
  }

 private:
  Biquad bq_[2];
};

// ── saturator ──────────────────────────────────────────────────────────────
const ParamDef kSaturatorDefs[] = {
    {"driveDb", 0, 30, 6, false},
    {"tone", 0, 1, 0.5f, false},
    {"mix", 0, 1, 1, false},
    {"bypass", 0, 1, 0, true},
};
class SaturatorEffect : public BaseEffect {
 public:
  SaturatorEffect() : BaseEffect(kSaturatorDefs, 4) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Saturator); }

 protected:
  void onReset() noexcept override {
    lp_[0] = lp_[1] = 0.0f;
  }
  void render(float* l, float* r, int n) noexcept override {
    const float g = 1.0f + cur_[0] * 0.1f;          // 1..4
    const float comp = 1.0f / std::sqrt(g);          // keeps level sane as drive rises
    const float tone = cur_[1];
    const float mix = cur_[2];
    const float lpC = 1.0f - std::exp(-2.0f * kPi * 800.0f / static_cast<float>(sr_));
    for (int i = 0; i < n; ++i) {
      const float dl = sanitize(l[i]);
      const float dr = sanitize(r[i]);
      const float sl = std::tanh(dl * g) * comp;
      const float sr2 = std::tanh(dr * g) * comp;
      lp_[0] += lpC * (sl - lp_[0]);
      lp_[1] += lpC * (sr2 - lp_[1]);
      // tone: 0 = dark (low-passed only), 0.5 = neutral, 1 = bright (adds highs)
      const float tl = lp_[0] + (sl - lp_[0]) * (2.0f * tone);
      const float tr = lp_[1] + (sr2 - lp_[1]) * (2.0f * tone);
      l[i] = dl + (tl - dl) * mix;
      r[i] = dr + (tr - dr) * mix;
    }
  }

 private:
  float lp_[2] = {0.0f, 0.0f};
};

// ── compressor ─────────────────────────────────────────────────────────────
const ParamDef kCompressorDefs[] = {
    {"thresholdDb", -60, 0, -18, false},
    {"ratio", 1, 20, 4, false},
    {"attackMs", 0.1f, 100, 10, false},
    {"releaseMs", 5, 2000, 120, false},
    {"makeupDb", 0, 24, 0, false},
    {"bypass", 0, 1, 0, true},
};
class CompressorEffect : public BaseEffect {
 public:
  CompressorEffect() : BaseEffect(kCompressorDefs, 6) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Compressor); }

 protected:
  void onReset() noexcept override { env_ = 0.0f; }
  void render(float* l, float* r, int n) noexcept override {
    const float sr = static_cast<float>(sr_);
    const float thr = cur_[0];
    const float ratio = cur_[1];
    const float aC = 1.0f - std::exp(-1.0f / (sr * std::max(cur_[2], 0.05f) * 0.001f));
    const float rC = 1.0f - std::exp(-1.0f / (sr * std::max(cur_[3], 1.0f) * 0.001f));
    const float makeupDb = cur_[4];
    const float slope = 1.0f - 1.0f / ratio;
    const float knee = 6.0f;
    float env = env_;
    for (int i = 0; i < n; ++i) {
      const float dl = sanitize(l[i]);
      const float dr = sanitize(r[i]);
      const float peak = std::max(std::fabs(dl), std::fabs(dr));
      env += (peak > env ? aC : rC) * (peak - env);
      const float over = linToDb(env) - thr;
      float gr = 0.0f;
      if (over > knee * 0.5f) gr = over * slope;
      else if (over > -knee * 0.5f) {
        const float t = over + knee * 0.5f;
        gr = (t * t / (2.0f * knee)) * slope;
      }
      const float gain = dbToLin(makeupDb - gr);
      l[i] = dl * gain;
      r[i] = dr * gain;
    }
    env_ = env;
  }

 private:
  float env_ = 0.0f;
};

// ── limiter (zero-latency peak limiter, guaranteed ceiling) ─────────────────
const ParamDef kLimiterDefs[] = {
    {"ceilingDb", -12, 0, -0.3f, false},
    {"releaseMs", 10, 1000, 80, false},
    {"bypass", 0, 1, 0, true},
};
class LimiterEffect : public BaseEffect {
 public:
  LimiterEffect() : BaseEffect(kLimiterDefs, 3) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Limiter); }

 protected:
  void onReset() noexcept override { gain_ = 1.0f; }
  void render(float* l, float* r, int n) noexcept override {
    const float ceiling = dbToLin(cur_[0]);
    const float rC = 1.0f - std::exp(-1.0f / (static_cast<float>(sr_) * std::max(cur_[1], 1.0f) * 0.001f));
    float gain = gain_;
    for (int i = 0; i < n; ++i) {
      const float dl = sanitize(l[i]);
      const float dr = sanitize(r[i]);
      const float peak = std::max(std::fabs(dl), std::fabs(dr));
      const float need = peak > ceiling ? ceiling / peak : 1.0f;
      if (need < gain) gain = need;                                   // instant attack
      else gain = std::min(need, gain + (1.0f - gain) * rC);          // smooth release
      l[i] = dl * gain;
      r[i] = dr * gain;
    }
    gain_ = gain;
  }

 private:
  float gain_ = 1.0f;
};

// ── reverb (4 damped feedback combs + 2 allpasses per channel) ─────────────
const ParamDef kReverbDefs[] = {
    {"size", 0, 1, 0.6f, false},
    {"decay", 0, 0.95f, 0.6f, false},
    {"damping", 0, 1, 0.4f, false},
    {"predelayMs", 0, 200, 20, false},
    {"mix", 0, 1, 0.25f, false},
    {"bypass", 0, 1, 0, true},
};
class ReverbEffect : public BaseEffect {
 public:
  ReverbEffect() : BaseEffect(kReverbDefs, 6) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Reverb); }

 protected:
  static constexpr int kCombs = 4;
  static constexpr int kAllpasses = 2;
  static constexpr float kCombBase[kCombs] = {1116.0f, 1188.0f, 1277.0f, 1356.0f};
  static constexpr float kApBase[kAllpasses] = {556.0f, 441.0f};

  bool onPrepare() override {
    const double scale = sr_ / 44100.0;
    for (int c = 0; c < 2; ++c) {
      predelay_[c].init(static_cast<size_t>(sr_ * 0.21) + 16);
      for (int k = 0; k < kCombs; ++k) {
        combs_[c][k].init(static_cast<size_t>(kCombBase[k] * 1.45 * scale) + 16);
      }
      for (int k = 0; k < kAllpasses; ++k) {
        aps_[c][k].init(static_cast<size_t>(kApBase[k] * 1.45 * scale) + 16);
      }
    }
    return true;
  }
  void onReset() noexcept override {
    for (int c = 0; c < 2; ++c) {
      predelay_[c].clear();
      for (int k = 0; k < kCombs; ++k) {
        combs_[c][k].clear();
        lpC_[c][k] = 0.0f;
      }
      for (int k = 0; k < kAllpasses; ++k) aps_[c][k].clear();
    }
  }
  void render(float* l, float* r, int n) noexcept override {
    const double scale = sr_ / 44100.0;
    const float size = cur_[0];
    const float g = std::min(0.985f, 0.70f + 0.30f * cur_[1]);
    const float damping = cur_[2];
    const float predelay = cur_[3] * 0.001f * static_cast<float>(sr_);
    const float mix = cur_[4];
    const float fc = 8000.0f * (1.0f - 0.85f * damping) + 300.0f;
    const float dampC = 1.0f - std::exp(-2.0f * kPi * fc / static_cast<float>(sr_));
    const float lenScale = (0.4f + 1.0f * size) * static_cast<float>(scale);
    float* chans[2] = {l, r};
    for (int i = 0; i < n; ++i) {
      const float inL = sanitize(l[i]);
      const float inR = sanitize(r[i]);
      // predelay
      predelay_[0].write(inL);
      predelay_[1].write(inR);
      const float pL = predelay_[0].readFrac(predelay + 1.0f);
      const float pR = predelay_[1].readFrac(predelay + 1.0f);
      const float in[2] = {pL + 0.25f * pR, pR + 0.25f * pL};
      for (int c = 0; c < 2; ++c) {
        const float spread = c == 1 ? 23.0f : 0.0f;
        float acc = 0.0f;
        for (int k = 0; k < kCombs; ++k) {
          const float d = std::max(8.0f, kCombBase[k] * lenScale + spread);
          const float y = combs_[c][k].readFrac(d);
          lpC_[c][k] += dampC * (y - lpC_[c][k]);
          combs_[c][k].write(sanitize(in[c] + g * lpC_[c][k]));
          acc += y;
        }
        float out = acc * 0.25f;
        for (int k = 0; k < kAllpasses; ++k) {
          const float d = std::max(4.0f, kApBase[k] * lenScale + spread);
          const float delayed = aps_[c][k].readFrac(d);
          const float y = delayed - 0.5f * out;
          aps_[c][k].write(sanitize(out + 0.5f * y));
          out = y;
        }
        chans[c][i] = chans[c][i] * (1.0f - mix) + out * mix;
      }
    }
  }

 private:
  DelayLine predelay_[2];
  DelayLine combs_[2][kCombs];
  DelayLine aps_[2][kAllpasses];
  float lpC_[2][kCombs] = {};
};

// ── chorus ─────────────────────────────────────────────────────────────────
const ParamDef kChorusDefs[] = {
    {"rateHz", 0.05f, 8, 0.6f, false},
    {"depthMs", 0, 20, 6, false},
    {"mix", 0, 1, 0.4f, false},
    {"bypass", 0, 1, 0, true},
};
class ChorusEffect : public BaseEffect {
 public:
  ChorusEffect() : BaseEffect(kChorusDefs, 4) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Chorus); }

 protected:
  static constexpr float kBaseMs = 12.0f;
  bool onPrepare() override {
    for (int c = 0; c < 2; ++c) line_[c].init(static_cast<size_t>(sr_ * 0.04) + 16);
    return true;
  }
  void onReset() noexcept override {
    for (int c = 0; c < 2; ++c) {
      line_[c].clear();
      phase_[c] = c == 0 ? 0.0f : 0.25f;
    }
  }
  void render(float* l, float* r, int n) noexcept override {
    const float sr = static_cast<float>(sr_);
    const float inc = cur_[0] / sr;
    const float depth = cur_[1] * 0.001f * sr;  // samples
    const float base = kBaseMs * 0.001f * sr;
    const float mix = cur_[2];
    float* chans[2] = {l, r};
    for (int i = 0; i < n; ++i) {
      for (int c = 0; c < 2; ++c) {
        const float x = sanitize(chans[c][i]);
        line_[c].write(x);
        const float lfo = std::sin(2.0f * kPi * phase_[c]);
        const float d = base + depth * 0.5f * lfo;
        const float wet = line_[c].readFrac(d + 1.0f);
        chans[c][i] = x * (1.0f - mix) + wet * mix;
        phase_[c] += inc;
        if (phase_[c] >= 1.0f) phase_[c] -= 1.0f;
      }
    }
  }

 private:
  DelayLine line_[2];
  float phase_[2] = {0.0f, 0.25f};
};

// ── widener (mid/side) ─────────────────────────────────────────────────────
const ParamDef kWidenerDefs[] = {
    {"width", 0, 2, 1.4f, false},
    {"mix", 0, 1, 1, false},
    {"bypass", 0, 1, 0, true},
};
class WidenerEffect : public BaseEffect {
 public:
  WidenerEffect() : BaseEffect(kWidenerDefs, 3) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Widener); }

 protected:
  void render(float* l, float* r, int n) noexcept override {
    const float width = cur_[0];
    const float mix = cur_[1];
    for (int i = 0; i < n; ++i) {
      const float dl = sanitize(l[i]);
      const float dr = sanitize(r[i]);
      const float mid = (dl + dr) * 0.5f;
      const float side = (dl - dr) * 0.5f * width;
      const float wl = mid + side;
      const float wr = mid - side;
      l[i] = dl + (wl - dl) * mix;
      r[i] = dr + (wr - dr) * mix;
    }
  }
};

// ── bitCrusher (lo-fi) ─────────────────────────────────────────────────────
const ParamDef kBitCrusherDefs[] = {
    {"bits", 2, 16, 8, false},
    {"downsample", 1, 64, 8, false},
    {"mix", 0, 1, 1, false},
    {"bypass", 0, 1, 0, true},
};
class BitCrusherEffect : public BaseEffect {
 public:
  BitCrusherEffect() : BaseEffect(kBitCrusherDefs, 4) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::BitCrusher); }

 protected:
  void onReset() noexcept override {
    holdL_ = holdR_ = 0.0f;
    counter_ = 0;
  }
  void render(float* l, float* r, int n) noexcept override {
    const float bits = clampf(std::floor(cur_[0] + 0.5f), 2.0f, 16.0f);
    const float levels = std::pow(2.0f, bits - 1.0f);
    const int step = std::max(1, static_cast<int>(std::floor(cur_[1] + 0.5f)));
    const float mix = cur_[2];
    for (int i = 0; i < n; ++i) {
      const float dl = sanitize(l[i]);
      const float dr = sanitize(r[i]);
      if (counter_ <= 0) {
        holdL_ = std::floor(dl * levels + 0.5f) / levels;
        holdR_ = std::floor(dr * levels + 0.5f) / levels;
        counter_ = step;
      }
      --counter_;
      l[i] = dl + (holdL_ - dl) * mix;
      r[i] = dr + (holdR_ - dr) * mix;
    }
  }

 private:
  float holdL_ = 0.0f, holdR_ = 0.0f;
  int counter_ = 0;
};

// ── noiseGate ──────────────────────────────────────────────────────────────
const ParamDef kNoiseGateDefs[] = {
    {"thresholdDb", -80, 0, -45, false},
    {"rangeDb", 0, 80, 40, false},
    {"attackMs", 0.1f, 50, 2, false},
    {"releaseMs", 10, 1000, 150, false},
    {"bypass", 0, 1, 0, true},
};
class NoiseGateEffect : public BaseEffect {
 public:
  NoiseGateEffect() : BaseEffect(kNoiseGateDefs, 5) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::NoiseGate); }

 protected:
  void onReset() noexcept override {
    env_ = 0.0f;
    gain_ = 1.0f;
    open_ = false;
  }
  void render(float* l, float* r, int n) noexcept override {
    const float sr = static_cast<float>(sr_);
    const float thr = cur_[0];
    const float floorGain = dbToLin(-cur_[1]);
    const float aC = 1.0f - std::exp(-1.0f / (sr * std::max(cur_[2], 0.05f) * 0.001f));
    const float rC = 1.0f - std::exp(-1.0f / (sr * std::max(cur_[3], 1.0f) * 0.001f));
    const float envC = 1.0f - std::exp(-1.0f / (sr * 0.001f));  // 1 ms detector
    float env = env_;
    float gain = gain_;
    bool open = open_;
    for (int i = 0; i < n; ++i) {
      const float dl = sanitize(l[i]);
      const float dr = sanitize(r[i]);
      const float peak = std::max(std::fabs(dl), std::fabs(dr));
      env += envC * (peak - env);
      const float lvl = linToDb(env);
      if (!open && lvl > thr) open = true;
      else if (open && lvl < thr - 3.0f) open = false;
      const float target = open ? 1.0f : floorGain;
      gain += (target > gain ? aC : rC) * (target - gain);
      l[i] = dl * gain;
      r[i] = dr * gain;
    }
    env_ = env;
    gain_ = gain;
    open_ = open;
  }

 private:
  float env_ = 0.0f;
  float gain_ = 1.0f;
  bool open_ = false;
};

// ── tremolo ────────────────────────────────────────────────────────────────
const ParamDef kTremoloDefs[] = {
    {"rateHz", 0.1f, 20, 4, false},
    {"depth", 0, 1, 0.5f, false},
    {"spread", 0, 1, 0, true},
    {"bypass", 0, 1, 0, true},
};
class TremoloEffect : public BaseEffect {
 public:
  TremoloEffect() : BaseEffect(kTremoloDefs, 4) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::Tremolo); }

 protected:
  void onReset() noexcept override { phase_ = 0.0f; }
  void render(float* l, float* r, int n) noexcept override {
    const float inc = cur_[0] / static_cast<float>(sr_);
    const float depth = cur_[1];
    const float offset = cur_[2] >= 0.5f ? 0.25f : 0.0f;
    for (int i = 0; i < n; ++i) {
      const float lfoL = std::sin(2.0f * kPi * phase_);
      const float lfoR = std::sin(2.0f * kPi * (phase_ + offset));
      const float gl = 1.0f - depth * 0.5f * (1.0f + lfoL);
      const float gr = 1.0f - depth * 0.5f * (1.0f + lfoR);
      l[i] = sanitize(l[i]) * gl;
      r[i] = sanitize(r[i]) * gr;
      phase_ += inc;
      if (phase_ >= 1.0f) phase_ -= 1.0f;
    }
  }

 private:
  float phase_ = 0.0f;
};

// ── gateSeq ────────────────────────────────────────────────────────────────
// 16-step rhythmic gate wrapping StepSequencer (lk/creator_seq.h). ParamDef
// table mirrors StepSequencer::paramDefs() exactly (asserted by test_chain);
// there is no separate bypass param: mix 0 is a bit-exact passthrough.
const ParamDef kGateSeqDefs[] = {
    {"rateHz", kSeqRateHzMin, kSeqRateHzMax, kSeqRateHzDefault, false},
    {"length", 1, static_cast<float>(kSeqMaxSteps), static_cast<float>(kSeqLengthDefault), false},
    {"pattern", 0, 65535, static_cast<float>(kSeqPatternDefault), false},
    {"smoothMs", kSeqSmoothMsMin, kSeqSmoothMsMax, kSeqSmoothMsDefault, false},
    {"depth", 0, 1, kSeqDepthDefault, false},
    {"mix", 0, 1, kSeqMixDefault, false},
};
class GateSeqEffect : public BaseEffect {
 public:
  GateSeqEffect() : BaseEffect(kGateSeqDefs, kSeqParamCount) {}
  int moduleCode() const noexcept override { return static_cast<int>(ModuleCode::GateSeq); }

 protected:
  bool onPrepare() override {
    if (!inner_.prepare(sr_)) return false;
    apply();
    return true;
  }
  void onReset() noexcept override {
    apply();
    inner_.reset();
  }
  void render(float* l, float* r, int n) noexcept override { (void)l; (void)r; (void)n; }
  // BaseEffect::process treats the LAST param as a bypass crossfade, but the
  // last gateSeq param is mix which StepSequencer applies itself; override
  // process() so mix is applied exactly once.
  void process(float* l, float* r, int frames) noexcept override {
    if (!prepared_ || !l || !r || frames <= 0) return;
    const float k = 1.0f - std::exp(-static_cast<float>(frames) / static_cast<float>(sr_ * 0.02));
    for (int i = 0; i < n_; ++i) {
      cur_[i] += (target_[i] - cur_[i]) * k;
      const float tol = 1e-6f * std::max(1.0f, std::fabs(target_[i]));
      if (std::fabs(target_[i] - cur_[i]) < tol) cur_[i] = target_[i];
    }
    apply();
    inner_.process(l, r, frames);
    for (int i = 0; i < frames; ++i) {
      if (!std::isfinite(l[i])) l[i] = 0.0f;
      if (!std::isfinite(r[i])) r[i] = 0.0f;
    }
  }

 private:
  void apply() noexcept {
    inner_.setParam(SeqParam::RateHz, cur_[0]);
    inner_.setParam(SeqParam::Length, cur_[1]);
    inner_.setParam(SeqParam::Pattern, cur_[2]);
    inner_.setParam(SeqParam::SmoothMs, cur_[3]);
    inner_.setParam(SeqParam::Depth, cur_[4]);
    inner_.setParam(SeqParam::Mix, cur_[5]);
  }
  StepSequencer inner_;
};

}  // namespace

std::unique_ptr<Effect> createEffect(int moduleCode) {
  switch (static_cast<ModuleCode>(moduleCode)) {
    case ModuleCode::StereoDelay: return std::unique_ptr<Effect>(new DelayEffect());
    case ModuleCode::ToneEQ: return std::unique_ptr<Effect>(new ToneEQEffect());
    case ModuleCode::LowPass: return std::unique_ptr<Effect>(new LowPassEffect());
    case ModuleCode::Saturator: return std::unique_ptr<Effect>(new SaturatorEffect());
    case ModuleCode::Compressor: return std::unique_ptr<Effect>(new CompressorEffect());
    case ModuleCode::Limiter: return std::unique_ptr<Effect>(new LimiterEffect());
    case ModuleCode::Reverb: return std::unique_ptr<Effect>(new ReverbEffect());
    case ModuleCode::Chorus: return std::unique_ptr<Effect>(new ChorusEffect());
    case ModuleCode::Widener: return std::unique_ptr<Effect>(new WidenerEffect());
    case ModuleCode::BitCrusher: return std::unique_ptr<Effect>(new BitCrusherEffect());
    case ModuleCode::NoiseGate: return std::unique_ptr<Effect>(new NoiseGateEffect());
    case ModuleCode::Tremolo: return std::unique_ptr<Effect>(new TremoloEffect());
    case ModuleCode::GateSeq: return std::unique_ptr<Effect>(new GateSeqEffect());
  }
  return nullptr;
}

void dumpRegistryJson() {
  struct ModEntry { int code; const char* id; };
  static const ModEntry kModules[] = {
      {1, "stereoDelay"}, {2, "toneEQ"},   {3, "lowPass"},   {4, "saturator"},
      {5, "compressor"},  {6, "limiter"},  {7, "reverb"},    {8, "chorus"},
      {9, "widener"},     {10, "bitCrusher"}, {11, "noiseGate"}, {12, "tremolo"},
      {13, "gateSeq"},
  };
  std::printf("{\"modules\":[");
  bool firstModule = true;
  for (const ModEntry& m : kModules) {
    std::unique_ptr<Effect> eff = createEffect(m.code);
    if (!eff) continue;
    if (!firstModule) std::printf(",");
    firstModule = false;
    std::printf("{\"code\":%d,\"id\":\"%s\",\"params\":[", m.code, m.id);
    const ParamDef* defs = eff->paramDefs();
    for (int i = 0; i < eff->paramCount(); ++i) {
      if (i) std::printf(",");
      if (defs[i].isBool) {
        std::printf("{\"name\":\"%s\",\"type\":\"boolean\",\"min\":0,\"max\":1,\"default\":%s}",
                    defs[i].name, defs[i].def >= 0.5f ? "true" : "false");
      } else {
        std::printf("{\"name\":\"%s\",\"type\":\"number\",\"min\":%.9g,\"max\":%.9g,\"default\":%.9g}",
                    defs[i].name, static_cast<double>(defs[i].min), static_cast<double>(defs[i].max),
                    static_cast<double>(defs[i].def));
      }
    }
    std::printf("]}");
  }
  std::printf("]}\n");
}

bool Engine::prepare(double sampleRate) {
  clearNodes();
  if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) {
    prepared_ = false;
    return false;
  }
  sampleRate_ = sampleRate;
  prepared_ = true;
  return true;
}

void Engine::reset() noexcept {
  for (int i = 0; i < count_; ++i) {
    if (nodes_[i]) nodes_[i]->reset();
  }
}

int Engine::addNode(int moduleCode) {
  if (!prepared_ || count_ >= kMaxNodes) return -1;
  std::unique_ptr<Effect> eff = createEffect(moduleCode);
  if (!eff) return -1;
  if (!eff->prepare(sampleRate_)) return -1;
  nodes_[count_].reset(eff.release());
  return count_++;
}

void Engine::clearNodes() noexcept {
  for (int i = 0; i < kMaxNodes; ++i) nodes_[i].reset();
  count_ = 0;
}

void Engine::setParam(int slot, int index, float value) noexcept {
  if (slot < 0 || slot >= count_ || !nodes_[slot]) return;
  nodes_[slot]->setParam(index, value);
}

float Engine::getParam(int slot, int index) const noexcept {
  if (slot < 0 || slot >= count_ || !nodes_[slot]) return 0.0f;
  return nodes_[slot]->getParam(index);
}

int Engine::moduleCode(int slot) const noexcept {
  if (slot < 0 || slot >= count_ || !nodes_[slot]) return 0;
  return nodes_[slot]->moduleCode();
}

void Engine::process(float* l, float* r, int frames) noexcept {
  if (!prepared_ || !l || !r || frames <= 0) return;
  for (int i = 0; i < count_; ++i) {
    if (nodes_[i]) nodes_[i]->process(l, r, frames);
  }
}

}  // namespace lk::creator
