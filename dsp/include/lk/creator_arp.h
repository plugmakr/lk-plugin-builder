// LoopKit Creator — arpeggiator engine (framework-agnostic, RT-safe).
//
// The arpeggiator holds a set of held MIDI notes (at most kMaxHeld, sorted
// ascending) and steps through them at RateHz steps per second. Patterns:
//   Up     0, 1, ... N-1
//   Down   N-1, ... 0
//   UpDown 0, 1, ... N-1, N-2, ... 1 (period 2N-2, N = held * octaves)
//   Random uniform pick among N using a seeded xorshift32 PRNG
// where expanded index p maps to held[p % heldCount] + 12 * (p / heldCount).
//
// Host usage:
//   arp.prepare(sampleRate);
//   arp.noteOn(60); arp.noteOff(64);                 // control thread
//   arp.setParam(ArpParam::RateHz, 8.0f);
//   // per audio block:
//   ArpEvent ev[64];
//   int n = arp.process(frames, ev, 64);              // timestamps are offsets
//                                                     // in [0, frames)
//   for (int i = 0; i < n; ++i) {
//     // schedule ev[i].on ? synth.noteOn(ev[i].midi) : synth.noteOff(ev[i].midi)
//     // at block offset ev[i].frame
//   }
//
// Timing model: step boundaries and gate note-offs are sample exact when
// step length is integral (e.g. 48 kHz / 4 Hz = 12000 frames). Gate is a 0..1
// fraction of the step: a noteOn is emitted at the step start and its noteOff
// at stepStart + Gate * stepFrames. Gate == 1 holds the note until the next
// step boundary (off and next on at the same frame, off first). Gate == 0
// emits on and off at the same frame.
//
// Held-note changes:
//   - noteOn on an already-held note is a no-op.
//   - Adding/removing notes while any note is held keeps the current step
//     playing; the new held set is used from the next step boundary.
//   - Releasing the last held note emits noteOff for the sounding arp note at
//     frame 0 of the next process() call and stops the clock.
//   - When the first note of a new chord is held after being idle, the
//     sequence restarts at base step 0 at frame 0 of the next process() call
//     (stepCounter() resets to 0 only via reset() / allNotesOff()/idle stop).
//
// Contract: prepare() and setSeed() are control-thread calls. noteOn, noteOff,
// allNotesOff, setParam, process never allocate, lock, log or throw.
// process() writes at most maxEvents events; extra events are dropped but the
// clock/state still advances. process() returns 0 for frames <= 0 or null out.
#pragma once

#include <cstdint>

namespace lk::creator {

enum class ArpPattern : int { Up = 0, Down = 1, UpDown = 2, Random = 3 };

// Canonical parameter index order.
enum class ArpParam : int {
  Pattern = 0,  // ArpPattern 0..3 (integer, default Up)
  RateHz = 1,   // steps per second, 0.1..40 (default 4)
  Octaves = 2,  // octave range 1..4 (integer, default 1)
  Gate = 3,     // note length as fraction of step, 0..1 (default 0.5)
  Count = 4,
};

inline constexpr int kArpParamCount = static_cast<int>(ArpParam::Count);

enum class ArpEventType : int { NoteOn = 1, NoteOff = 0 };

struct ArpEvent {
  int frame = 0;   // offset within the process() block, 0 <= frame < frames
  int midi = 0;    // MIDI note 0..127
  bool on = false; // true = noteOn, false = noteOff
};

class CreatorArp {
 public:
  static constexpr int kMaxHeld = 16;
  static constexpr double kMinSampleRate = 8000.0;
  static constexpr double kMaxSampleRate = 192000.0;

  CreatorArp() noexcept;

  // Sets the sample rate, clears held notes / clock / step counter and
  // restores the RNG to the current seed. Returns false (keeping previous
  // state) on an unsupported sample rate. Allocates nothing.
  bool prepare(double sampleRate) noexcept;

  // Full reset: clears held notes, stops the clock, resets the base step
  // counter to 0 and restores the RNG to seed(). Keeps params and seed.
  void reset() noexcept;

  // RT-safe. Clamps to range; discrete params rounded; non-finite ignored.
  void setParam(ArpParam param, float value) noexcept;
  float getParam(ArpParam param) const noexcept;

  // Deterministic seed for ArpPattern::Random (0 is remapped to 1).
  // Does not reset the clock; restores rng immediately. reset()/prepare()
  // re-seed from this value.
  void setSeed(uint32_t seed) noexcept;
  uint32_t seed() const noexcept { return seed_; }

  // RT-safe held-note set (midi clamped to 0..127). Safe to call any time;
  // events are produced only by process().
  void noteOn(int midi) noexcept;
  void noteOff(int midi) noexcept;
  void allNotesOff() noexcept;

  // Advances the arpeggiator by `frames` frames. Writes timestamped events
  // (frame offsets relative to the start of this call) into out[0..maxEvents).
  // Returns the number of events written. Never allocates.
  int process(int frames, ArpEvent* out, int maxEvents) noexcept;

  bool isPrepared() const noexcept { return prepared_; }
  double sampleRate() const noexcept { return sampleRate_; }
  // Base step counter: total number of steps started since reset (or since
  // the last time all notes were released).
  uint64_t stepCounter() const noexcept { return stepCounter_; }
  int heldCount() const noexcept { return heldCount_; }
  int heldNote(int index) const noexcept;  // sorted ascending, -1 if invalid
  // MIDI note currently held on by the arp (between on and gate off), or -1.
  int currentNote() const noexcept { return noteActive_ ? activeNote_ : -1; }
  bool isRunning() const noexcept { return running_; }

 private:
  uint32_t nextRandom() noexcept;

  bool prepared_ = false;
  double sampleRate_ = 48000.0;

  float params_[kArpParamCount] = {};

  int held_[kMaxHeld] = {};
  int heldCount_ = 0;

  uint32_t seed_ = 0x9E3779B9u;
  uint32_t rng_ = 0x9E3779B9u;

  bool running_ = false;
  bool noteActive_ = false;
  bool gateDone_ = true;
  bool stopPending_ = false;
  bool needStep_ = false;
  int activeNote_ = -1;
  double stepPos_ = 0.0;   // frames elapsed since the current step started
  double stepFrames_ = 12000.0;
  uint64_t stepCounter_ = 0;
};

}  // namespace lk::creator
