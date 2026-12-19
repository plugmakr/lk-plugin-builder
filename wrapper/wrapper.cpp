// LoopKit Creator — minimal custom VST3 wrapper (no JUCE, no VSTGUI).
//
// Implements one LoopKit Creator project as a VST3 "single component"
// plug-in: the same object is IComponent + IAudioProcessor + IEditController.
// All project-specific data (name, vendor, class id, module chain, parameter
// table, plugin kind / engine) comes from the generated header
// "lk_generated_config.h".
//
// Two plugin kinds share this file (compile-time selected in the generated
// header):
//   LKC_PLUGIN_KIND == 0  effect (existing behaviour): stereo audio in/out,
//                         DSP chain from lk/creator_chain.h.
//   LKC_PLUGIN_KIND == 1  instrument: MIDI event in + stereo audio out,
//                         LKC_ENGINE == 0 -> lk::creator::PolySynth,
//                         LKC_ENGINE == 1 -> lk::creator::SamplePlayer
//                         (embedded WAV sample from lk_sample_data.h).
//
// process() is real-time safe: no allocation, no locks, no i/o.

// MUST be the first VST3 SDK header: it renames the edit-controller state
// methods so that IComponent::setState/getState and the controller's state
// methods can coexist (same pattern as the SDK's own "again-simple" sample).
#include "public.sdk/source/vst/vstsinglecomponenteffect.h"

#include "lk_generated_config.h"

#ifndef LKC_PLUGIN_KIND
#define LKC_PLUGIN_KIND 0
#endif
#ifndef LKC_ENGINE
#define LKC_ENGINE 0
#endif

#if LKC_PLUGIN_KIND
#include "lk/creator_sampler.h"
#include "lk/creator_synth.h"
#if LKC_ENGINE == 0
#include "lk/creator_arp.h"
#endif
#if (LKC_ENGINE == 1) && defined(LKC_SAMPLE_EMBEDDED)
#include "lk_sample_data.h"
#endif
#else
#include "lk/creator_chain.h"
#endif

#include "public.sdk/source/main/pluginfactory.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

constexpr uint32 kStateMagic = 0x31434B4Cu;            // "LKC1" little-endian (effect)
constexpr uint32 kInstrumentStateMagic = 0x31494B4Cu;  // "LKI1" little-endian (instrument)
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

  bool enginePrepared_ = false;
  double engineSr_ = 0.0;
  double norm_[lk::gen::kParamCount > 0 ? lk::gen::kParamCount : 1] = {};

  // Scratch stereo block (planar float). Resized only in initialize() and
  // setupProcessing(); process() chunks to this capacity and never allocates.
  std::vector<float> scratchL_;
  std::vector<float> scratchR_;

#if LKC_PLUGIN_KIND
  #if LKC_ENGINE == 0
  lk::creator::PolySynth synth_;
  lk::creator::CreatorArp arp_;
  bool arpOn_ = false;
  float arpVelocity_ = 1.0f;
  void renderSynthChunk(float* l, float* r, int n) noexcept;
  #else
  lk::creator::SamplePlayer sampler_;
  #endif
  void resetEngine() noexcept;
  void renderEngine(float* l, float* r, int n) noexcept;
  int activeVoices() const noexcept;
  void handleInstrumentEvent(const Event& e) noexcept;
  template <typename Sample>
  bool renderInstrumentBlock(ProcessData& data, Sample** out, int32 nch) noexcept;
#else
  lk::creator::Engine engine_;
  int nodeSlot_[lk::gen::kNodeCount > 0 ? lk::gen::kNodeCount : 1] = {};
#endif
};

//------------------------------------------------------------------------
LkCreatorPlugin::LkCreatorPlugin() {
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    norm_[i] = normFromPlain(lk::gen::kParams[i], lk::gen::kParams[i].def);
  }
#if !LKC_PLUGIN_KIND
  for (int n = 0; n < lk::gen::kNodeCount; ++n) nodeSlot_[n] = -1;
#endif
}

LkCreatorPlugin::~LkCreatorPlugin() = default;

//------------------------------------------------------------------------
tresult PLUGIN_API LkCreatorPlugin::initialize(FUnknown* context) {
  tresult result = SingleComponentEffect::initialize(context);
  if (result != kResultOk) return result;

#if LKC_PLUGIN_KIND
  // Instrument: MIDI event input + one stereo audio output, no audio input.
  addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
  addEventInput(STR16("MIDI In"), 16);
#else
  addAudioInput(STR16("Stereo In"), SpeakerArr::kStereo);
  addAudioOutput(STR16("Stereo Out"), SpeakerArr::kStereo);
#endif

  // One automatable VST3 parameter per generated parameter, in the
  // generated canonical order (tag == index in kParams).
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    const lk::gen::ParamSpec& spec = lk::gen::kParams[i];
    String128 title128 = {};
    UString(title128, str16BufferSize(String128)).fromAscii(spec.title ? spec.title : "");
    String128 units128 = {};
    if (spec.units && spec.units[0]) {
      UString(units128, str16BufferSize(String128)).fromAscii(spec.units);
    }
    const int32 stepCount = spec.isBool ? kStepCountToggle
                                        : (spec.steps > 0 ? spec.steps : kStepCountContinuous);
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
#if LKC_PLUGIN_KIND
  enginePrepared_ = false;
#else
  engine_.clearNodes();
  enginePrepared_ = false;
#endif
  return SingleComponentEffect::terminate();
}

//------------------------------------------------------------------------
void LkCreatorPlugin::rebuildEngine(double sampleRate) {
#if LKC_PLUGIN_KIND
  double sr = sampleRate;
  if (!(sr >= 8000.0 && sr <= 192000.0)) sr = 48000.0;
  #if LKC_ENGINE == 0
  enginePrepared_ = synth_.prepare(sr);
  if (enginePrepared_) arp_.prepare(sr);
  #else
  enginePrepared_ = sampler_.prepare(sr);
  #ifdef LKC_SAMPLE_EMBEDDED
  lk::creator::SampleBuffer sb;
  sb.data = lk::gen::kSampleData;
  sb.frames = lk::gen::kSampleFrames;
  sb.sampleRate = lk::gen::kSampleRate;
  sampler_.setSample(sb);
  #endif
  #endif
  engineSr_ = sr;
  if (!enginePrepared_) return;
  for (int i = 0; i < lk::gen::kParamCount; ++i) pushToEngine(i);
  resetEngine();
#else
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
#endif
}

void LkCreatorPlugin::pushToEngine(int tag) noexcept {
  if (!enginePrepared_ || tag < 0 || tag >= lk::gen::kParamCount) return;
  const lk::gen::ParamSpec& spec = lk::gen::kParams[tag];
#if LKC_PLUGIN_KIND
  const float plain = plainFromNorm(spec, norm_[tag]);
  const int idx = spec.paramIndex;
  #if LKC_ENGINE == 0
  // ARPEGGIATOR parameters use indices offset by lk::gen::kArpParamBase:
  // base+0 = ARP ON toggle (wrapper), base+1..4 = ArpParam Pattern/RateHz/Octaves/Gate.
  if (idx >= lk::gen::kArpParamBase && idx < lk::gen::kArpParamBase + 5) {
    const int aidx = idx - lk::gen::kArpParamBase;
    if (aidx == 0) {
      const bool on = plain >= 0.5f;
      if (on != arpOn_) {
        if (arpOn_ && !on) {
          const int sounding = arp_.currentNote();
          if (sounding >= 0) synth_.noteOff(sounding);
        }
        arp_.reset();
        arpOn_ = on;
      }
    } else {
      arp_.setParam(static_cast<lk::creator::ArpParam>(aidx - 1), plain);
    }
    return;
  }
  if (idx < 0 || idx >= lk::creator::kSynthParamCount) return;
  synth_.setParam(static_cast<lk::creator::SynthParam>(idx), plain);
  #else
  if (idx < 0 || idx >= lk::creator::kSamplerParamCount) return;
  sampler_.setParam(static_cast<lk::creator::SamplerParam>(idx), plain);
  #endif
#else
  if (spec.slot < 0 || spec.slot >= lk::gen::kNodeCount) return;
  const int slot = nodeSlot_[spec.slot];
  if (slot < 0) return;
  engine_.setParam(slot, spec.paramIndex, plainFromNorm(spec, norm_[tag]));
#endif
}

//------------------------------------------------------------------------
tresult PLUGIN_API LkCreatorPlugin::setActive(TBool state) {
#if LKC_PLUGIN_KIND
  if (state) resetEngine();
  else resetEngine();
#else
  if (state) engine_.reset();
#endif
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
#if LKC_PLUGIN_KIND
  // Instrument: no audio input, one stereo audio output.
  if (numIns != 0 || numOuts != 1) return kResultFalse;
  if (!outputs || SpeakerArr::getChannelCount(outputs[0]) != 2) return kResultFalse;
  return SingleComponentEffect::setBusArrangements(inputs, numIns, outputs, numOuts);
#else
  // Stereo in, stereo out only.
  if (numIns != 1 || numOuts != 1) return kResultFalse;
  if (SpeakerArr::getChannelCount(inputs[0]) != 2 ||
      SpeakerArr::getChannelCount(outputs[0]) != 2) {
    return kResultFalse;
  }
  return SingleComponentEffect::setBusArrangements(inputs, numIns, outputs, numOuts);
#endif
}

//------------------------------------------------------------------------
#if LKC_PLUGIN_KIND
void LkCreatorPlugin::resetEngine() noexcept {
  if (!enginePrepared_) return;
  #if LKC_ENGINE == 0
  synth_.reset();
  arp_.reset();
  #else
  sampler_.reset();
  #endif
}

#if LKC_ENGINE == 0
// Renders one synth chunk, splitting at arpeggiator event frames when ARP ON
// so arp note-on/note-off land on their exact sample offsets. When ARP OFF
// this is a plain synth_.render() call (bit-identical to the pre-arp build).
void LkCreatorPlugin::renderSynthChunk(float* l, float* r, int n) noexcept {
  if (!arpOn_ || n <= 0) {
    synth_.render(l, r, n);
    return;
  }
  lk::creator::ArpEvent evs[64];
  const int nev = arp_.process(n, evs, 64);
  int pos = 0;
  int ei = 0;
  while (pos < n) {
    while (ei < nev && evs[ei].frame <= pos) {
      if (evs[ei].on) synth_.noteOn(evs[ei].midi, arpVelocity_);
      else synth_.noteOff(evs[ei].midi);
      ++ei;
    }
    int next = (ei < nev) ? evs[ei].frame : n;
    if (next < pos) next = pos;
    if (next > n) next = n;
    const int seg = next - pos;
    if (seg > 0) {
      synth_.render(l + pos, r + pos, seg);
      pos = next;
    } else if (ei >= nev) {
      break;
    }
  }
}
#endif

void LkCreatorPlugin::renderEngine(float* l, float* r, int n) noexcept {
  #if LKC_ENGINE == 0
  renderSynthChunk(l, r, n);
  #else
  sampler_.render(l, r, n);
  #endif
}

int LkCreatorPlugin::activeVoices() const noexcept {
  #if LKC_ENGINE == 0
  return synth_.activeVoices();
  #else
  return sampler_.activeVoices();
  #endif
}

void LkCreatorPlugin::handleInstrumentEvent(const Event& e) noexcept {
#if LKC_ENGINE == 0
  // ARP ON: held keys feed CreatorArp; arp.process() in renderSynthChunk()
  // drives synth noteOn/noteOff at event frames. ARP OFF keeps the original
  // direct-to-synth behaviour bit-identical.
  if (arpOn_) {
    if (e.type == Event::kNoteOnEvent) {
      const int note = e.noteOn.pitch;
      const float vel = e.noteOn.velocity;
      if (vel <= 0.0f) {
        arp_.noteOff(note);
      } else {
        if (std::isfinite(vel)) arpVelocity_ = vel > 1.0f ? 1.0f : vel;
        arp_.noteOn(note);
      }
    } else if (e.type == Event::kNoteOffEvent) {
      arp_.noteOff(e.noteOff.pitch);
    } else if (e.type == Event::kDataEvent) {
      const uint8* b = e.data.bytes;
      if (!b || e.data.size < 2) return;
      const uint8 status = static_cast<uint8>(b[0] & 0xF0);
      if (status == 0xB0) {
        if (b[1] == 120 || b[1] == 123) {
          arp_.allNotesOff();
          synth_.allNotesOff();
        }
      } else if (e.data.size >= 3 && (status == 0x90 || status == 0x80)) {
        const int note = b[1] & 0x7F;
        const float vel = static_cast<float>(b[2] & 0x7F) / 127.0f;
        if (status == 0x90 && vel > 0.0f) {
          arpVelocity_ = vel;
          arp_.noteOn(note);
        } else {
          arp_.noteOff(note);
        }
      }
    }
    return;
  }
#endif
  if (e.type == Event::kNoteOnEvent) {
    const int note = e.noteOn.pitch;
    const float vel = e.noteOn.velocity;
    if (vel <= 0.0f) {
      #if LKC_ENGINE == 0
      synth_.noteOff(note);
      #else
      sampler_.noteOff(note);
      #endif
    } else {
      #if LKC_ENGINE == 0
      synth_.noteOn(note, vel);
      #else
      sampler_.noteOn(note, vel);
      #endif
    }
  } else if (e.type == Event::kNoteOffEvent) {
    const int note = e.noteOff.pitch;
    #if LKC_ENGINE == 0
    synth_.noteOff(note);
    #else
    sampler_.noteOff(note);
    #endif
  } else if (e.type == Event::kDataEvent) {
    // Fallback for hosts that pass raw MIDI bytes: note on/off and
    // CC 120 (all sound off) / CC 123 (all notes off).
    const uint8* b = e.data.bytes;
    if (!b || e.data.size < 2) return;
    const uint8 status = static_cast<uint8>(b[0] & 0xF0);
    if (status == 0xB0) {
      if (b[1] == 120 || b[1] == 123) {
        #if LKC_ENGINE == 0
        synth_.allNotesOff();
        #else
        sampler_.stopAll();
        #endif
      }
    } else if (e.data.size >= 3 && (status == 0x90 || status == 0x80)) {
      const int note = b[1] & 0x7F;
      const float vel = static_cast<float>(b[2] & 0x7F) / 127.0f;
      if (status == 0x90 && vel > 0.0f) {
        #if LKC_ENGINE == 0
        synth_.noteOn(note, vel);
        #else
        sampler_.noteOn(note, vel);
        #endif
      } else {
        #if LKC_ENGINE == 0
        synth_.noteOff(note);
        #else
        sampler_.noteOff(note);
        #endif
      }
    }
  }
}

template <typename Sample>
bool LkCreatorPlugin::renderInstrumentBlock(ProcessData& data, Sample** out, int32 nch) noexcept {
  const int cap = static_cast<int>(scratchL_.size());
  const int32 numSamples = data.numSamples;
  bool anyNonZero = false;

  auto renderRange = [&](int32 start, int32 count) {
    for (int32 off = 0; off < count; off += cap) {
      const int n = std::min<int32>(cap, count - off);
      renderEngine(scratchL_.data(), scratchR_.data(), n);
      const int32 base = start + off;
      Sample* ol = (out && nch >= 1) ? out[0] : nullptr;
      Sample* orr = (out && nch >= 2) ? out[1] : nullptr;
      for (int i = 0; i < n; ++i) {
        const float l = scratchL_[i];
        const float r = scratchR_[i];
        if (l != 0.0f || r != 0.0f) anyNonZero = true;
        if (ol) ol[base + i] = static_cast<Sample>(l);
        if (orr) orr[base + i] = static_cast<Sample>(r);
      }
    }
  };

  int32 cursor = 0;
  IEventList* events = data.inputEvents;
  const int32 evCount = events ? events->getEventCount() : 0;
  for (int32 ei = 0; ei < evCount; ++ei) {
    Event e{};
    if (events->getEvent(ei, e) != kResultTrue) continue;
    int32 off = e.sampleOffset;
    if (off < 0) off = 0;
    if (off > numSamples) off = numSamples;
    if (off > cursor) {
      renderRange(cursor, off - cursor);
      cursor = off;
    }
    handleInstrumentEvent(e);
  }
  if (cursor < numSamples) renderRange(cursor, numSamples - cursor);
  return anyNonZero;
}
#endif  // LKC_PLUGIN_KIND

tresult PLUGIN_API LkCreatorPlugin::process(ProcessData& data) {
#if LKC_PLUGIN_KIND
  // 1) Parameter automation: apply the last point of each queue before the
  //    block.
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

  if (data.numSamples <= 0) return kResultOk;
  if (scratchL_.empty()) return kResultOk;

  AudioBusBuffers* outBus = data.numOutputs > 0 ? &data.outputs[0] : nullptr;
  const int32 nch = outBus ? outBus->numChannels : 0;
  if (outBus) outBus->silenceFlags = 0;

  bool anyNonZero = false;
  if (data.symbolicSampleSize == kSample32) {
    Sample32** out = (outBus && outBus->channelBuffers32) ? outBus->channelBuffers32 : nullptr;
    anyNonZero = renderInstrumentBlock<Sample32>(data, out, nch);
  } else if (data.symbolicSampleSize == kSample64) {
    Sample64** out = (outBus && outBus->channelBuffers64) ? outBus->channelBuffers64 : nullptr;
    anyNonZero = renderInstrumentBlock<Sample64>(data, out, nch);
  } else {
    return kResultOk;
  }

  if (outBus && !anyNonZero) {
    const uint32 chans = nch > 0 && nch < 32 ? static_cast<uint32>(nch) : 0u;
    outBus->silenceFlags = chans ? ((1u << chans) - 1u) : 0u;
  }
  return kResultOk;
#else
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
#endif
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
// State
//------------------------------------------------------------------------
#if LKC_PLUGIN_KIND
// Instrument state: versioned little-endian binary
//   uint32 magic 'LKI1' | uint32 version(1) | int32 paramCount
//   float32 plain[paramCount]
tresult LkCreatorPlugin::saveState(IBStream* state) {
  if (!state) return kInvalidArgument;
  uint32 magic = kInstrumentStateMagic;
  uint32 version = kStateVersion;
  int32 paramCount = lk::gen::kParamCount;
  if (!writeExact(state, &magic, sizeof(magic)) ||
      !writeExact(state, &version, sizeof(version)) ||
      !writeExact(state, &paramCount, sizeof(paramCount))) {
    return kResultFalse;
  }
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    const float v = plainFromNorm(lk::gen::kParams[i], norm_[i]);
    if (!writeExact(state, &v, sizeof(v))) return kResultFalse;
  }
  return kResultOk;
}

tresult LkCreatorPlugin::loadState(IBStream* state) {
  if (!state) return kInvalidArgument;
  uint32 magic = 0;
  uint32 version = 0;
  int32 paramCount = 0;
  if (!readExact(state, &magic, sizeof(magic)) ||
      !readExact(state, &version, sizeof(version)) ||
      !readExact(state, &paramCount, sizeof(paramCount))) {
    return kResultFalse;
  }
  if (magic != kInstrumentStateMagic || version != kStateVersion ||
      paramCount != lk::gen::kParamCount) {
    return kResultFalse;
  }
  float values[lk::gen::kParamCount > 0 ? lk::gen::kParamCount : 1] = {};
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    float v = 0.0f;
    if (!readExact(state, &v, sizeof(v))) return kResultFalse;
    values[i] = (v == v) ? v : lk::gen::kParams[i].def;
  }
  for (int i = 0; i < lk::gen::kParamCount; ++i) {
    setParamNormalized(lk::gen::kParams[i].tag,
                       normFromPlain(lk::gen::kParams[i], values[i]));
  }
  resetEngine();
  return kResultOk;
}
#else
// Effect state: versioned little-endian binary
//   uint32 magic 'LKC1' | uint32 version(1) | int32 nodeCount
//   per node: int32 moduleCode | int32 paramCount | float32 norm[paramCount]
// Values are normalized controller values (float32).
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
#endif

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
#if LKC_PLUGIN_KIND
#define LKC_SUBCATEGORIES "Instrument|Synth"
#else
#define LKC_SUBCATEGORIES "Fx"
#endif

BEGIN_FACTORY(lk::gen::kVendor, "", "", PFactoryInfo::kNoFlags)

DEF_CLASS2(LK_PLUGIN_UID, PClassInfo::kManyInstances, kVstAudioEffectClass,
           lk::gen::kPluginName, 0 /*classFlags*/, LKC_SUBCATEGORIES, lk::gen::kVersion,
           kVstVersionString, LkCreatorPlugin::createInstance)

END_FACTORY
