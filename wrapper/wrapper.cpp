// LoopKit Creator — minimal custom VST3 wrapper (no JUCE, no VSTGUI).
//
// Implements one LoopKit Creator effect project as a VST3 "single component"
// effect: the same object is IComponent + IAudioProcessor + IEditController.
// All project-specific data (name, vendor, class id, module chain, parameter
// table) comes from the generated header "lk_generated_config.h".
//
// The DSP itself lives in creator/dsp (framework-agnostic C++17). This file
// only translates VST3 parameter/audio/state calls into lk::creator::Engine
// calls. process() is real-time safe: no allocation, no locks, no i/o.

// MUST be the first VST3 SDK header: it renames the edit-controller state
// methods so that IComponent::setState/getState and the controller's state
// methods can coexist (same pattern as the SDK's own "again-simple" sample).
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"

#include "lk_generated_config.h"

#include "lk/creator_chain.h"

#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

constexpr uint32 kStateMagic = 0x31434B4Cu;  // "LKC1" little-endian
constexpr uint32 kStateVersion = 1u;

inline float sanitizeInput(float x) noexcept {
  if (!std::isfinite(x)) return 0.0f;
  if (x > 16.0f) return 16.0f;
  if (x < -16.0f) return -16.0f;
  return x;
}

template <typename Sample>
inline float readInputSample(const Sample* p, int i) noexcept {
  if (!p) return 0.0f;
  return sanitizeInput(static_cast<float>(p[i]));
}

inline double clamp01(double v) noexcept {
  if (!(v == v)) return 0.0;  // NaN
  if (v < 0.0) return 0.0;
  if (v > 1.0) return 1.0;
  return v;
}

inline double normFromPlain(const lk::gen::ParamSpec& p, float plain) noexcept {
  if (p.isBool) return plain >= 0.5f ? 1.0 : 0.0;
  if (!(p.max > p.min)) return 0.0;
  return clamp01((static_cast<double>(plain) - p.min) / (static_cast<double>(p.max) - p.min));
}

inline float plainFromNorm(const lk::gen::ParamSpec& p, double norm) noexcept {
  const double n = clamp01(norm);
  if (p.isBool) return n >= 0.5 ? 1.0f : 0.0f;
  return static_cast<float>(static_cast<double>(p.min) +
                            n * (static_cast<double>(p.max) - static_cast<double>(p.min)));
}

bool readExact(IBStream* s, void* dst, int32 bytes) noexcept {
  if (!s || bytes <= 0) return false;
  int32 done = 0;
  const tresult r = s->read(dst, bytes, &done);
  return r == kResultOk && done == bytes;
}

bool writeExact(IBStream* s, const void* src, int32 bytes) noexcept {
  if (!s || bytes <= 0) return false;
  int32 done = 0;
  const tresult r = s->write(const_cast<void*>(src), bytes, &done);
  return r == kResultOk && done == bytes;
}

}  // namespace

//------------------------------------------------------------------------
// LkCreatorPlugin
//------------------------------------------------------------------------
class LkCreatorPlugin : public SingleComponentEffect {
 public:
  LkCreatorPlugin();
  ~LkCreatorPlugin() override;

  static FUnknown* createInstance(void* /*context*/) {
    return static_cast<IAudioProcessor*>(new LkCreatorPlugin());
  }

  // IPluginBase
  tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE;
  tresult PLUGIN_API terminate() SMTG_OVERRIDE;

  // IComponent
  tresult PLUGIN_API setActive(TBool state) SMTG_OVERRIDE;
  tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE;
  tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE;

  // IAudioProcessor
  tresult PLUGIN_API setupProcessing(ProcessSetup& newSetup) SMTG_OVERRIDE;
  tresult PLUGIN_API setProcessing(TBool state) SMTG_OVERRIDE;
  tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE;
  tresult PLUGIN_API canProcessSampleSize(int32 symbolicSampleSize) SMTG_OVERRIDE;

  // IEditController
  tresult PLUGIN_API setParamNormalized(ParamID tag, ParamValue value) SMTG_OVERRIDE;
  tresult PLUGIN_API setComponentState(IBStream* state) SMTG_OVERRIDE;
  tresult PLUGIN_API setEditorState(IBStream* state) SMTG_OVERRIDE;
  tresult PLUGIN_API getEditorState(IBStream* state) SMTG_OVERRIDE;
  tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs, int32 numIns,
                                        SpeakerArrangement* outputs, int32 numOuts) SMTG_OVERRIDE;
  IPlugView* PLUGIN_API createView(const char* name) SMTG_OVERRIDE;

 private:
  void rebuildEngine(double sampleRate);
  void pushToEngine(int tag) noexcept;
  tresult loadState(IBStream* state);
  tresult saveState(IBStream* state);

  lk::creator::Engine engine_;
  bool enginePrepared_ = false;
  double engineSr_ = 0.0;
  int nodeSlot_[lk::gen::kNodeCount > 0 ? lk::gen::kNodeCount : 1] = {};
  double norm_[lk::gen::kParamCount > 0 ? lk::gen::kParamCount : 1] = {};

  // Scratch stereo block (planar float). Resized only in initialize() and
  // setupProcessing(); process() chunks to this capacity and never allocates.
  std::vector<float> scratchL_;
  std::vector<float> scratchR_;
};

//------------------------------------------------------------------------
LkCreatorPlugin::LkCreatorPlugin() {
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    norm_[i] = normFromPlain(lk::gen::kParams[i], lk::gen::kParams[i].def);
  }
  for (int n = 0; n < lk::gen::kNodeCount; ++n) nodeSlot_[n] = -1;
}

LkCreatorPlugin::~LkCreatorPlugin() = default;

//------------------------------------------------------------------------
tresult PLUGIN_API LkCreatorPlugin::initialize(FUnknown* context) {
  tresult result = SingleComponentEffect::initialize(context);
  if (result != kResultOk) return result;

  addAudioInput(STR16("Stereo In"), SpeakerArr::kStereo);
  addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);

  // One automatable VST3 parameter per effect-node parameter, in the
  // generated canonical order (tag == index in kParams).
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    const lk::gen::ParamSpec& spec = lk::gen::kParams[i];
    String128 title128 = {};
    UString(title128, str16BufferSize(String128)).fromAscii(spec.title ? spec.title : "");
    String128 units128 = {};
    if (spec.units && spec.units[0]) {
      UString(units128, str16BufferSize(String128)).fromAscii(spec.units);
    }
    const int32 stepCount = spec.isBool ? kStepCountToggle : kStepCountContinuous;
    auto* param = new RangeParameter(title128, static_cast<ParamID>(spec.tag),
                                     spec.units && spec.units[0] ? units128 : nullptr,
                                     spec.min, spec.max, spec.def, stepCount,
                                     ParameterInfo::kCanAutomate);
    parameters.addParameter(param);
  }

  // Pull the authoritative default normalized values back from the
  // controller parameters so both sides start perfectly in sync.
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    if (Parameter* p = parameters.getParameterByIndex(i)) {
      norm_[i] = clamp01(p->getNormalized());
    }
  }

  scratchL_.assign(1024, 0.0f);
  scratchR_.assign(1024, 0.0f);
  rebuildEngine(processSetup.sampleRate);
  return result;
}

tresult PLUGIN_API LkCreatorPlugin::terminate() {
  engine_.clearNodes();
  enginePrepared_ = false;
  return SingleComponentEffect::terminate();
}

//------------------------------------------------------------------------
void LkCreatorPlugin::rebuildEngine(double sampleRate) {
  enginePrepared_ = engine_.prepare(sampleRate);
  engineSr_ = sampleRate;
  for (int n = 0; n < lk::gen::kNodeCount; ++n) nodeSlot_[n] = -1;
  if (!enginePrepared_) return;
  for (int n = 0; n < lk::gen::kNodeCount; ++n) {
    nodeSlot_[n] = engine_.addNode(lk::gen::kNodes[n].code);
  }
  for (int i = 0; i < lk::gen::kParamCount; ++i) pushToEngine(i);
  // Snap smoothers / bypass crossfades to the restored values.
  engine_.reset();
}

void LkCreatorPlugin::pushToEngine(int tag) noexcept {
  if (!enginePrepared_ || tag < 0 || tag >= lk::gen::kParamCount) return;
  const lk::gen::ParamSpec& spec = lk::gen::kParams[tag];
  if (spec.slot < 0 || spec.slot >= lk::gen::kNodeCount) return;
  const int slot = nodeSlot_[spec.slot];
  if (slot < 0) return;
  engine_.setParam(slot, spec.paramIndex, plainFromNorm(spec, norm_[tag]));
}

//------------------------------------------------------------------------
tresult PLUGIN_API LkCreatorPlugin::setActive(TBool state) {
  if (state) engine_.reset();
  return kResultOk;
}

tresult PLUGIN_API LkCreatorPlugin::setupProcessing(ProcessSetup& newSetup) {
  const tresult r = SingleComponentEffect::setupProcessing(newSetup);
  if (r != kResultOk) return r;

  const int want = newSetup.maxSamplesPerBlock > 0 ? newSetup.maxSamplesPerBlock : 1024;
  if (static_cast<int>(scratchL_.size()) != want) {
    scratchL_.assign(static_cast<size_t>(want), 0.0f);
    scratchR_.assign(static_cast<size_t>(want), 0.0f);
  }
  if (!enginePrepared_ || engineSr_ != newSetup.sampleRate) rebuildEngine(newSetup.sampleRate);
  return kResultOk;
}

tresult PLUGIN_API LkCreatorPlugin::setProcessing(TBool /*state*/) {
  return kResultOk;
}

tresult PLUGIN_API LkCreatorPlugin::canProcessSampleSize(int32 symbolicSampleSize) {
  if (symbolicSampleSize == kSample32 || symbolicSampleSize == kSample64) return kResultTrue;
  return kResultFalse;
}

tresult PLUGIN_API LkCreatorPlugin::setBusArrangements(SpeakerArrangement* inputs, int32 numIns,
                                                       SpeakerArrangement* outputs, int32 numOuts) {
  // Stereo in, stereo out only.
  if (numIns != 1 || numOuts != 1) return kResultFalse;
  if (SpeakerArr::getChannelCount(inputs[0]) != 2 ||
      SpeakerArr::getChannelCount(outputs[0]) != 2) {
    return kResultFalse;
  }
  return SingleComponentEffect::setBusArrangements(inputs, numIns, outputs, numOuts);
}

//------------------------------------------------------------------------
tresult PLUGIN_API LkCreatorPlugin::process(ProcessData& data) {
  // 1) Parameter automation: apply the last point of each queue before the
  //    block. (Sample-accurate per-sample automation is not implemented in v1;
  //    the engine's own 20 ms smoothers keep transitions click-free.)
  if (IParameterChanges* changes = data.inputParameterChanges) {
    const int32 count = changes->getParameterCount();
    for (int32 i = 0; i < count; ++i) {
      IParamValueQueue* q = changes->getParameterData(i);
      if (!q) continue;
      const ParamID id = q->getParameterId();
      const int32 points = q->getPointCount();
      if (points <= 0 || id >= static_cast<ParamID>(lk::gen::kParamCount)) continue;
      int32 sampleOffset = 0;
      ParamValue value = 0.0;
      if (q->getPoint(points - 1, sampleOffset, value) == kResultTrue) {
        setParamNormalized(id, value);
      }
    }
  }

  // 2) Audio: copy into scratch, run the chain, copy out.
  if (data.numSamples <= 0 || data.numInputs <= 0 || data.numOutputs <= 0) return kResultOk;

  AudioBusBuffers& inBus = data.inputs[0];
  AudioBusBuffers& outBus = data.outputs[0];
  const int32 nch = std::min(inBus.numChannels, outBus.numChannels);
  if (nch < 1) return kResultOk;
  outBus.silenceFlags = 0;

  const int cap = static_cast<int>(scratchL_.size());
  if (cap <= 0) return kResultOk;
  const int32 numSamples = data.numSamples;
  float* const l = scratchL_.data();
  float* const r = scratchR_.data();

  if (data.symbolicSampleSize == kSample32) {
    Sample32** in = inBus.channelBuffers32;
    Sample32** out = outBus.channelBuffers32;
    for (int32 pos = 0; pos < numSamples; pos += cap) {
      const int n = std::min<int32>(cap, numSamples - pos);
      const Sample32* il = (in && in[0]) ? in[0] + pos : nullptr;
      const Sample32* ir = (nch >= 2 && in && in[1]) ? in[1] + pos : il;
      for (int i = 0; i < n; ++i) {
        const float a = readInputSample(il, i);
        l[i] = a;
        r[i] = ir ? readInputSample(ir, i) : a;
      }
      engine_.process(l, r, n);
      if (out) {
        Sample32* ol = out[0] ? out[0] + pos : nullptr;
        Sample32* orr = (nch >= 2 && out[1]) ? out[1] + pos : nullptr;
        for (int i = 0; i < n; ++i) {
          if (ol) ol[i] = l[i];
          if (orr) orr[i] = r[i];
        }
      }
    }
  } else if (data.symbolicSampleSize == kSample64) {
    Sample64** in = inBus.channelBuffers64;
    Sample64** out = outBus.channelBuffers64;
    for (int32 pos = 0; pos < numSamples; pos += cap) {
      const int n = std::min<int32>(cap, numSamples - pos);
      const Sample64* il = (in && in[0]) ? in[0] + pos : nullptr;
      const Sample64* ir = (nch >= 2 && in && in[1]) ? in[1] + pos : il;
      for (int i = 0; i < n; ++i) {
        const float a = readInputSample(il, i);
        l[i] = a;
        r[i] = ir ? readInputSample(ir, i) : a;
      }
      engine_.process(l, r, n);
      if (out) {
        Sample64* ol = out[0] ? out[0] + pos : nullptr;
        Sample64* orr = (nch >= 2 && out[1]) ? out[1] + pos : nullptr;
        for (int i = 0; i < n; ++i) {
          if (ol) ol[i] = static_cast<Sample64>(l[i]);
          if (orr) orr[i] = static_cast<Sample64>(r[i]);
        }
      }
    }
  } else {
    return kResultOk;
  }
  return kResultOk;
}

//------------------------------------------------------------------------
// Parameters
//------------------------------------------------------------------------
tresult PLUGIN_API LkCreatorPlugin::setParamNormalized(ParamID tag, ParamValue value) {
  if (tag < static_cast<ParamID>(lk::gen::kParamCount)) {
    const double v = clamp01(value);
    const tresult r = SingleComponentEffect::setParamNormalized(tag, v);
    norm_[tag] = v;
    pushToEngine(static_cast<int>(tag));
    return r;
  }
  return SingleComponentEffect::setParamNormalized(tag, value);
}

//------------------------------------------------------------------------
// State: versioned little-endian binary
//   uint32 magic 'LKC1' | uint32 version(1) | int32 nodeCount
//   per node: int32 moduleCode | int32 paramCount | float32 norm[paramCount]
// Values are normalized controller values (float32).
//------------------------------------------------------------------------
tresult LkCreatorPlugin::saveState(IBStream* state) {
  if (!state) return kInvalidArgument;
  uint32 magic = kStateMagic;
  uint32 version = kStateVersion;
  int32 nodeCount = lk::gen::kNodeCount;
  if (!writeExact(state, &magic, sizeof(magic)) ||
      !writeExact(state, &version, sizeof(version)) ||
      !writeExact(state, &nodeCount, sizeof(nodeCount))) {
    return kResultFalse;
  }
  for (int n = 0; n < lk::gen::kNodeCount; ++n) {
    const int32 code = lk::gen::kNodes[n].code;
    const int32 pc = lk::gen::kNodes[n].paramCount;
    if (!writeExact(state, &code, sizeof(code)) || !writeExact(state, &pc, sizeof(pc))) {
      return kResultFalse;
    }
    const int first = lk::gen::kNodes[n].firstParam;
    for (int k = 0; k < pc; ++k) {
      const float v = static_cast<float>(norm_[first + k]);
      if (!writeExact(state, &v, sizeof(v))) return kResultFalse;
    }
  }
  return kResultOk;
}

tresult LkCreatorPlugin::loadState(IBStream* state) {
  if (!state) return kInvalidArgument;
  uint32 magic = 0;
  uint32 version = 0;
  int32 nodeCount = 0;
  if (!readExact(state, &magic, sizeof(magic)) || !readExact(state, &version, sizeof(version)) ||
      !readExact(state, &nodeCount, sizeof(nodeCount))) {
    return kResultFalse;
  }
  if (magic != kStateMagic || version != kStateVersion || nodeCount != lk::gen::kNodeCount) {
    return kResultFalse;
  }
  float values[lk::gen::kParamCount > 0 ? lk::gen::kParamCount : 1] = {};
  for (int n = 0; n < lk::gen::kNodeCount; ++n) {
    int32 code = 0;
    int32 pc = 0;
    if (!readExact(state, &code, sizeof(code)) || !readExact(state, &pc, sizeof(pc))) {
      return kResultFalse;
    }
    if (code != lk::gen::kNodes[n].code || pc != lk::gen::kNodes[n].paramCount) {
      return kResultFalse;
    }
    const int first = lk::gen::kNodes[n].firstParam;
    for (int k = 0; k < pc; ++k) {
      float v = 0.0f;
      if (!readExact(state, &v, sizeof(v))) return kResultFalse;
      values[first + k] = (v == v) ? v : 0.0f;
    }
  }
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    setParamNormalized(lk::gen::kParams[i].tag, clamp01(static_cast<double>(values[i])));
  }
  engine_.reset();
  return kResultOk;
}

tresult PLUGIN_API LkCreatorPlugin::getState(IBStream* state) { return saveState(state); }
tresult PLUGIN_API LkCreatorPlugin::setState(IBStream* state) { return loadState(state); }
tresult PLUGIN_API LkCreatorPlugin::setComponentState(IBStream* state) { return loadState(state); }
tresult PLUGIN_API LkCreatorPlugin::setEditorState(IBStream* state) { return loadState(state); }
tresult PLUGIN_API LkCreatorPlugin::getEditorState(IBStream* state) { return saveState(state); }

IPlugView* PLUGIN_API LkCreatorPlugin::createView(const char* /*name*/) {
  return nullptr;  // hasEditor = false (host uses its generic parameter list)
}

//------------------------------------------------------------------------
// Plug-in factory
//------------------------------------------------------------------------
BEGIN_FACTORY(lk::gen::kVendor, "", "", PFactoryInfo::kNoFlags)

DEF_CLASS2(LK_PLUGIN_UID, PClassInfo::kManyInstances, kVstAudioEffectClass,
           lk::gen::kPluginName, 0 /*classFlags*/, "Fx", lk::gen::kVersion,
           kVstVersionString, LkCreatorPlugin::createInstance)

END_FACTORY
