// LoopKit Creator — arpeggiator engine implementation.
#include "lk/creator_arp.h"

#include <cmath>
#include <cstdint>

namespace lk::creator {
namespace {

struct ArpParamSpec {
  float min;
  float max;
  float def;
  bool discrete;
};

constexpr ArpParamSpec kArpSpecs[kArpParamCount] = {
    /* Pattern */ {0.0f, 3.0f, 0.0f, true},
    /* RateHz  */ {0.1f, 40.0f, 4.0f, false},
    /* Octaves */ {1.0f, 4.0f, 1.0f, true},
    /* Gate    */ {0.0f, 1.0f, 0.5f, false},
};

inline float clampRange(float v, float lo, float hi) noexcept {
  return v < lo ? lo : (v > hi ? hi : v);
}

}  // namespace

CreatorArp::CreatorArp() noexcept {
  for (int i = 0; i < kArpParamCount; ++i) params_[i] = kArpSpecs[i].def;
  rng_ = seed_;
}

bool CreatorArp::prepare(double sampleRate) noexcept {
  if (!(sampleRate >= kMinSampleRate && sampleRate <= kMaxSampleRate)) return false;
  sampleRate_ = sampleRate;
  prepared_ = true;
  reset();
  return true;
}

void CreatorArp::reset() noexcept {
  heldCount_ = 0;
  running_ = false;
  noteActive_ = false;
  gateDone_ = true;
  stopPending_ = false;
  needStep_ = false;
  activeNote_ = -1;
  stepPos_ = 0.0;
  stepFrames_ = sampleRate_ / static_cast<double>(params_[1]);
  stepCounter_ = 0;
  rng_ = seed_;
}

void CreatorArp::setParam(ArpParam param, float value) noexcept {
  const int idx = static_cast<int>(param);
  if (idx < 0 || idx >= kArpParamCount) return;
  if (!std::isfinite(value)) return;
  const ArpParamSpec& s = kArpSpecs[idx];
  float v = clampRange(value, s.min, s.max);
  if (s.discrete) v = std::round(v);
  params_[idx] = v;
}

float CreatorArp::getParam(ArpParam param) const noexcept {
  const int idx = static_cast<int>(param);
  if (idx < 0 || idx >= kArpParamCount) return 0.0f;
  return params_[idx];
}

void CreatorArp::setSeed(uint32_t seed) noexcept {
  seed_ = seed ? seed : 1u;
  rng_ = seed_;
}

uint32_t CreatorArp::nextRandom() noexcept {
  uint32_t x = rng_;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  if (x == 0u) x = 0x9E3779B9u;
  rng_ = x;
  return x;
}

void CreatorArp::noteOn(int midi) noexcept {
  if (midi < 0) midi = 0;
  if (midi > 127) midi = 127;
  for (int i = 0; i < heldCount_; ++i) {
    if (held_[i] == midi) return;  // already held
  }
  if (heldCount_ >= kMaxHeld) return;  // full
  int pos = heldCount_;
  while (pos > 0 && held_[pos - 1] > midi) {
    held_[pos] = held_[pos - 1];
    --pos;
  }
  held_[pos] = midi;
  ++heldCount_;
  if (heldCount_ == 1) {
    stopPending_ = false;
    if (!running_) {
      // Fresh start: sequence begins at base step 0 on the next process call.
      stepCounter_ = 0;
      stepPos_ = 0.0;
    }
  }
}

void CreatorArp::noteOff(int midi) noexcept {
  int found = -1;
  for (int i = 0; i < heldCount_; ++i) {
    if (held_[i] == midi) {
      found = i;
      break;
    }
  }
  if (found < 0) return;
  for (int i = found; i < heldCount_ - 1; ++i) held_[i] = held_[i + 1];
  --heldCount_;
  if (heldCount_ == 0 && running_) stopPending_ = true;
}

void CreatorArp::allNotesOff() noexcept {
  heldCount_ = 0;
  if (running_) stopPending_ = true;
}

int CreatorArp::heldNote(int index) const noexcept {
  if (index < 0 || index >= heldCount_) return -1;
  return held_[index];
}

int CreatorArp::process(int frames, ArpEvent* out, int maxEvents) noexcept {
  if (!prepared_ || frames <= 0) return 0;
  const bool hasOut = out != nullptr && maxEvents > 0;
  if (!hasOut && heldCount_ == 0 && !running_) return 0;

  const int pattern = static_cast<int>(params_[static_cast<int>(ArpParam::Pattern)]);
  const int octaves = static_cast<int>(params_[static_cast<int>(ArpParam::Octaves)]);
  const double rateHz = static_cast<double>(params_[static_cast<int>(ArpParam::RateHz)]);
  const float gate = params_[static_cast<int>(ArpParam::Gate)];

  const double newStepFrames = sampleRate_ / (rateHz > 0.0 ? rateHz : 1.0);
  if (newStepFrames != stepFrames_) {
    stepFrames_ = newStepFrames;
    if (stepPos_ > stepFrames_) stepPos_ = std::fmod(stepPos_, stepFrames_);
  }

  int count = 0;
  auto emit = [&](int frame, int midi, bool on) {
    if (hasOut && count < maxEvents) {
      out[count].frame = frame;
      out[count].midi = midi;
      out[count].on = on;
    }
    ++count;
  };

  // Held-note set became empty: release the sounding note at frame 0 and stop.
  if (stopPending_ && heldCount_ == 0) {
    if (noteActive_) {
      emit(0, activeNote_, false);
      noteActive_ = false;
    }
    running_ = false;
    stopPending_ = false;
    gateDone_ = true;
    needStep_ = false;
    stepPos_ = 0.0;
    stepCounter_ = 0;
  }

  if (heldCount_ > 0 && !running_) {
    running_ = true;
    needStep_ = true;
    stepPos_ = 0.0;
  }

  if (!running_) return count < maxEvents ? count : maxEvents;

  const double gateFrames = static_cast<double>(gate) * stepFrames_;

  for (int i = 0; i < frames; ++i) {
    if (needStep_) {
      needStep_ = false;
      stepPos_ = 0.0;
      // Release the previous step's note before the new noteOn (off first).
      if (noteActive_) {
        emit(i, activeNote_, false);
        noteActive_ = false;
      }

      int midi = -1;
      if (heldCount_ > 0) {
        const int total = heldCount_ * octaves;
        int p = 0;
        if (pattern == static_cast<int>(ArpPattern::Down)) {
          p = total - 1 - static_cast<int>(stepCounter_ % static_cast<uint64_t>(total));
        } else if (pattern == static_cast<int>(ArpPattern::UpDown)) {
          if (total <= 1) {
            p = 0;
          } else {
            const int period = 2 * total - 2;
            const int t = static_cast<int>(stepCounter_ % static_cast<uint64_t>(period));
            p = t < total ? t : period - t;
          }
        } else if (pattern == static_cast<int>(ArpPattern::Random)) {
          p = static_cast<int>(nextRandom() % static_cast<uint32_t>(total));
        } else {  // Up
          p = static_cast<int>(stepCounter_ % static_cast<uint64_t>(total));
        }
        midi = held_[p % heldCount_] + 12 * (p / heldCount_);
        if (midi > 127) midi = 127;
      }
      ++stepCounter_;

      if (midi >= 0) {
        emit(i, midi, true);
        noteActive_ = true;
        activeNote_ = midi;
        gateDone_ = false;
        if (gate <= 0.0f) {
          emit(i, midi, false);
          noteActive_ = false;
          gateDone_ = true;
        }
      }
    }

    if (noteActive_ && !gateDone_ && stepPos_ >= gateFrames) {
      emit(i, activeNote_, false);
      noteActive_ = false;
      gateDone_ = true;
    }

    stepPos_ += 1.0;
    if (stepPos_ >= stepFrames_) needStep_ = true;
  }

  return count < maxEvents ? count : maxEvents;
}

}  // namespace lk::creator
