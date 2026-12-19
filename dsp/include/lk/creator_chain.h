// LoopKit Creator — effect chain DSP core (framework-agnostic, RT-safe).
//
// One Engine instance holds an ordered chain of up to kMaxNodes effects and
// processes stereo buffers in place. prepare()/addNode() allocate; process()
// never allocates, locks, logs or throws.
//
// Every effect declares a ParamDef table: name, min, max, default, boolean.
// The table order IS the canonical parameter index used by the C ABI bridge
// and matches the key order in server/functions-server/creatorSpec.mjs
// MODULES (enforced by creator/wasm/creator-dsp.test.mjs via --dump-registry).
#pragma once

#include <cstddef>
#include <memory>

namespace lk::creator {

enum class ModuleCode : int {
  StereoDelay = 1,
  ToneEQ = 2,
  LowPass = 3,
  Saturator = 4,
  Compressor = 5,
  Limiter = 6,
  Reverb = 7,
  Chorus = 8,
  Widener = 9,
  BitCrusher = 10,
  NoiseGate = 11,
  Tremolo = 12,
  GateSeq = 13,
};

// Number of registered effect module codes (1..kEffectModuleCount).
inline constexpr int kEffectModuleCount = 13;

inline constexpr int kMaxNodes = 12;
inline constexpr int kMaxParamsPerEffect = 8;
inline constexpr double kMinSampleRate = 8000.0;
inline constexpr double kMaxSampleRate = 192000.0;

struct ParamDef {
  const char* name;
  float min;
  float max;
  float def;
  bool isBool;
};

class Effect {
 public:
  virtual ~Effect() = default;
  virtual bool prepare(double sampleRate) = 0;
  virtual void reset() noexcept = 0;
  virtual int paramCount() const noexcept = 0;
  virtual const ParamDef* paramDefs() const noexcept = 0;
  // Index in the effect's ParamDef table. Clamped; non-finite ignored.
  virtual void setParam(int index, float value) noexcept = 0;
  virtual float getParam(int index) const noexcept = 0;
  // In-place stereo block. Never allocates.
  virtual void process(float* l, float* r, int frames) noexcept = 0;
  virtual int moduleCode() const noexcept = 0;
};

// Creates an effect for a module code, or nullptr for an unknown code.
// The effect is not prepared yet.
std::unique_ptr<Effect> createEffect(int moduleCode);

// Writes the registry (all effect module codes, names, param bounds) as JSON
// to stdout. Used by the native test binary (--dump-registry) so the JS test
// can assert that C++ and creatorSpec.mjs agree.
void dumpRegistryJson();

class Engine {
 public:
  bool prepare(double sampleRate);
  void reset() noexcept;
  int addNode(int moduleCode);  // returns slot index, or -1 (full/unknown/unprepared)
  void clearNodes() noexcept;
  void setParam(int slot, int index, float value) noexcept;
  float getParam(int slot, int index) const noexcept;
  void process(float* l, float* r, int frames) noexcept;
  int nodeCount() const noexcept { return count_; }
  int moduleCode(int slot) const noexcept;

 private:
  double sampleRate_ = 0.0;
  bool prepared_ = false;
  std::unique_ptr<Effect> nodes_[kMaxNodes];
  int count_ = 0;
};

}  // namespace lk::creator
