// LoopKit Creator — minimal VST3 load test host.
//
// Loads a built .vst3 directly with LoadLibrary + GetPluginFactory (no VSTGUI,
// no hosting framework), instantiates the plug-in class, drives it through the
// real VST3 call path (initialize -> setupProcessing -> setActive ->
// setProcessing -> process -> state save/load) and reports pass/fail.
//
// Usage: lk_vst3_loadtest.exe <path-to-inner-or-bundle .vst3> [--json] [--instrument] [--arp]
//   (effect mode by default: stereo in/out, DSP chain active + non-silent tail)
//   (--instrument: MIDI event in + stereo out, note-on non-silent, note-off decay + silence flags)
//   (--arp: require the arpeggiator check; in instrument mode it also runs automatically
//    when the plug-in exposes an "ARP ON" parameter: enable ARP, hold one key, assert
//    non-silent arpeggiated output, then NoteOff and assert decay to silence)

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/base/ipluginbase.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

int gFailures = 0;

void check(bool cond, const char* what) {
  std::printf("  [%s] %s\n", cond ? "OK" : "FAIL", what);
  if (!cond) ++gFailures;
}

std::string tcharToAscii(const TChar* s) {
  std::string out;
  if (!s) return out;
  for (int i = 0; i < 128 && s[i] != 0; ++i) {
    const unsigned c = static_cast<unsigned>(s[i]);
    out.push_back(c < 128 ? static_cast<char>(c) : '?');
  }
  return out;
}

class MemStream : public IBStream {
 public:
  std::vector<uint8_t> data;
  size_t pos = 0;

  tresult PLUGIN_API queryInterface(const TUID, void**) override { return kNoInterface; }
  uint32 PLUGIN_API addRef() override { return 1; }
  uint32 PLUGIN_API release() override { return 1; }

  tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) override {
    const size_t avail = pos < data.size() ? data.size() - pos : 0;
    const size_t n = std::min<size_t>(avail, static_cast<size_t>(numBytes > 0 ? numBytes : 0));
    if (n) std::memcpy(buffer, data.data() + pos, n);
    pos += n;
    if (numBytesRead) *numBytesRead = static_cast<int32>(n);
    return kResultOk;
  }

  tresult PLUGIN_API write(void* buffer, int32 numBytes, int32* numBytesWritten) override {
    if (numBytes <= 0) return kResultOk;
    if (pos + static_cast<size_t>(numBytes) > data.size()) {
      data.resize(pos + static_cast<size_t>(numBytes));
    }
    std::memcpy(data.data() + pos, buffer, static_cast<size_t>(numBytes));
    pos += static_cast<size_t>(numBytes);
    if (numBytesWritten) *numBytesWritten = numBytes;
    return kResultOk;
  }

  tresult PLUGIN_API seek(int64 newPos, int32 mode, int64* result) override {
    int64 base = 0;
    if (mode == kIBSeekCur) base = static_cast<int64>(pos);
    else if (mode == kIBSeekEnd) base = static_cast<int64>(data.size());
    int64 np = base + newPos;
    if (np < 0) np = 0;
    pos = static_cast<size_t>(np);
    if (result) *result = np;
    return kResultOk;
  }

  tresult PLUGIN_API tell(int64* p) override {
    if (p) *p = static_cast<int64>(pos);
    return kResultOk;
  }
};

std::wstring widen(const std::string& s) {
  std::wstring w;
  for (unsigned char c : s) w.push_back(static_cast<wchar_t>(c));
  return w;
}

struct RmsResult {
  double rms = 0.0;
  bool finite = true;
  double peak = 0.0;
};

RmsResult measure(const float* l, const float* r, int n) {
  RmsResult out;
  double sum = 0.0;
  for (int i = 0; i < n; ++i) {
    for (float v : {l[i], r[i]}) {
      if (!std::isfinite(v)) out.finite = false;
      sum += static_cast<double>(v) * static_cast<double>(v);
      const double a = std::fabs(static_cast<double>(v));
      if (a > out.peak) out.peak = a;
    }
  }
  out.rms = std::sqrt(sum / static_cast<double>(n * 2));
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: lk_vst3_loadtest <plugin .vst3 path> [--json] [--instrument] [--arp]\n");
    return 2;
  }
  bool instrumentMode = false;
  bool requireArp = false;
  std::string target;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--instrument") instrumentMode = true;
    else if (a == "--arp") { requireArp = true; instrumentMode = true; }
    else if (a == "--json") { /* accepted for compatibility */ }
    else if (target.empty()) target = a;
  }
  if (target.empty()) {
    std::fprintf(stderr, "usage: lk_vst3_loadtest <plugin .vst3 path> [--json] [--instrument] [--arp]\n");
    return 2;
  }
  std::printf("== LoopKit VST3 load test ==\n");
  std::printf("target: %s\n", target.c_str());
  std::printf("mode: %s\n", instrumentMode ? "instrument" : "effect");

  HMODULE mod = LoadLibraryW(widen(target).c_str());
  if (!mod) {
    std::printf("LoadLibrary failed: error %lu\n", static_cast<unsigned long>(GetLastError()));
    return 1;
  }

  using GetFactoryFn = IPluginFactory*(PLUGIN_API*)();
  using InitDllFn = bool(PLUGIN_API*)();
  using ExitDllFn = bool(PLUGIN_API*)();

  auto getFactory = reinterpret_cast<GetFactoryFn>(
      reinterpret_cast<void*>(GetProcAddress(mod, "GetPluginFactory")));
  auto initDll = reinterpret_cast<InitDllFn>(
      reinterpret_cast<void*>(GetProcAddress(mod, "InitDll")));
  auto exitDll = reinterpret_cast<ExitDllFn>(
      reinterpret_cast<void*>(GetProcAddress(mod, "ExitDll")));
  std::printf("exports: GetPluginFactory=%d InitDll=%d ExitDll=%d\n",
              getFactory != nullptr, initDll != nullptr, exitDll != nullptr);
  if (!getFactory) {
    std::printf("RESULT: FAIL (no GetPluginFactory export)\n");
    return 1;
  }
  if (initDll) initDll();

  IPluginFactory* factory = getFactory();
  if (!factory) {
    std::printf("GetPluginFactory returned null\nRESULT: FAIL\n");
    return 1;
  }

  PFactoryInfo finfo{};
  factory->getFactoryInfo(&finfo);
  const int32 classCount = factory->countClasses();
  std::printf("factory: vendor=\"%s\" url=\"%s\" email=\"%s\" classes=%d\n",
              finfo.vendor, finfo.url, finfo.email, classCount);

  IPluginFactory2* factory2 = nullptr;
  factory->queryInterface(IPluginFactory2::iid, reinterpret_cast<void**>(&factory2));
  PClassInfo2 cinfo{};
  if (classCount < 1) {
    std::printf("factory has no classes\nRESULT: FAIL\n");
    return 1;
  }
  if (factory2) {
    if (factory2->getClassInfo2(0, &cinfo) != kResultOk) {
      std::printf("getClassInfo2(0) failed\nRESULT: FAIL\n");
      return 1;
    }
  } else {
    PClassInfo c1{};
    if (factory->getClassInfo(0, &c1) != kResultOk) {
      std::printf("getClassInfo(0) failed\nRESULT: FAIL\n");
      return 1;
    }
    std::memcpy(cinfo.cid, c1.cid, sizeof(TUID));
    std::strncpy(cinfo.name, c1.name, sizeof(cinfo.name) - 1);
    std::strncpy(cinfo.category, c1.category, sizeof(cinfo.category) - 1);
    std::strncpy(cinfo.subCategories, "Fx", sizeof(cinfo.subCategories) - 1);
  }
  char cidStr[40];
  {
    std::snprintf(cidStr, sizeof(cidStr), "%02X%02X%02X%02X-%02X%02X%02X%02X-%02X%02X%02X%02X-%02X%02X%02X%02X",
                  (unsigned char)cinfo.cid[0], (unsigned char)cinfo.cid[1], (unsigned char)cinfo.cid[2], (unsigned char)cinfo.cid[3],
                  (unsigned char)cinfo.cid[4], (unsigned char)cinfo.cid[5], (unsigned char)cinfo.cid[6], (unsigned char)cinfo.cid[7],
                  (unsigned char)cinfo.cid[8], (unsigned char)cinfo.cid[9], (unsigned char)cinfo.cid[10], (unsigned char)cinfo.cid[11],
                  (unsigned char)cinfo.cid[12], (unsigned char)cinfo.cid[13], (unsigned char)cinfo.cid[14], (unsigned char)cinfo.cid[15]);
  }
  std::printf("class[0]: name=\"%s\" category=\"%s\" sub=\"%s\" version=\"%s\" vendor=\"%s\" cid=%s\n",
              cinfo.name, cinfo.category, cinfo.subCategories, cinfo.version, cinfo.vendor, cidStr);
  check(std::string(cinfo.category) == "Audio Module Class", "class category is Audio Module Class");
  if (instrumentMode) {
    check(std::string(cinfo.subCategories).find("Instrument") != std::string::npos,
          "class subcategory contains Instrument (AU music device)");
  } else {
    check(std::string(cinfo.subCategories).find("Fx") != std::string::npos, "class subcategory contains Fx");
  }

  // --- createInstance + interfaces ---
  void* obj = nullptr;
  FIDString cid = cinfo.cid;
  tresult r = factory->createInstance(cid, IComponent::iid, &obj);
  check(r == kResultOk && obj != nullptr, "factory->createInstance(IComponent)");
  if (!obj) { std::printf("RESULT: FAIL\n"); return 1; }
  IComponent* comp = static_cast<IComponent*>(obj);

  IAudioProcessor* proc = nullptr;
  IEditController* ctrl = nullptr;
  const tresult rp = comp->queryInterface(IAudioProcessor::iid, reinterpret_cast<void**>(&proc));
  const tresult rc = comp->queryInterface(IEditController::iid, reinterpret_cast<void**>(&ctrl));
  check(rp == kResultOk && proc != nullptr, "QueryInterface IAudioProcessor");
  check(rc == kResultOk && ctrl != nullptr, "QueryInterface IEditController (single component)");
  if (!proc || !ctrl) { std::printf("RESULT: FAIL\n"); return 1; }

  r = comp->initialize(nullptr);
  check(r == kResultOk, "IComponent::initialize(nullptr)");
  if (r != kResultOk) { std::printf("RESULT: FAIL\n"); return 1; }

  // --- buses ---
  int32 inBuses = comp->getBusCount(kAudio, kInput);
  int32 outBuses = comp->getBusCount(kAudio, kOutput);
  int32 eventIn = comp->getBusCount(kEvent, kInput);
  BusInfo busInfo{};
  comp->getBusInfo(kAudio, kInput, 0, busInfo);
  const int32 inCh = inBuses > 0 ? busInfo.channelCount : 0;
  int32 outCh = 0;
  if (outBuses > 0) {
    BusInfo ob{};
    comp->getBusInfo(kAudio, kOutput, 0, ob);
    outCh = ob.channelCount;
  }
  if (instrumentMode) {
    std::printf("buses: audioIn=%d (%d ch) audioOut=%d (%d ch) eventIn=%d\n",
                inBuses, inCh, outBuses, outCh, eventIn);
    check(inBuses == 0 && outBuses == 1 && outCh == 2,
          "instrument: no audio input + 1 stereo audio output");
    check(eventIn >= 1, "instrument: has MIDI event input bus");
  } else {
    std::printf("buses: audioIn=%d (%d ch) audioOut=%d (%d ch)\n", inBuses, inCh, outBuses, outCh);
    check(inBuses == 1 && outBuses == 1 && inCh == 2 && outCh == 2, "1 stereo audio in + 1 stereo audio out");
  }

  // --- parameters ---
  const int32 paramCount = ctrl->getParameterCount();
  std::printf("parameters: %d\n", paramCount);
  check(paramCount > 0, "plugin exposes parameters");
  ParamID firstParamTag = 0;
  ParamValue firstParamDefault = 0.0;
  ParamID arpOnTag = 0;
  ParamValue arpOnDefault = 0.0;
  bool hasArpParam = false;
  for (int32 i = 0; i < paramCount; ++i) {
    ParameterInfo pi{};
    if (ctrl->getParameterInfo(i, pi) != kResultOk) continue;
    String128 valStr = {};
    ctrl->getParamStringByValue(pi.id, pi.defaultNormalizedValue, valStr);
    std::printf("  [%d] tag=%u title=\"%s\" units=\"%s\" steps=%d flags=0x%x defaultNorm=%.6f default=\"%s\"\n",
                i, pi.id, tcharToAscii(pi.title).c_str(), tcharToAscii(pi.units).c_str(),
                pi.stepCount, pi.flags, pi.defaultNormalizedValue, tcharToAscii(valStr).c_str());
    if (i == 0) { firstParamTag = pi.id; firstParamDefault = pi.defaultNormalizedValue; }
    if (tcharToAscii(pi.title) == "ARP ON") {
      hasArpParam = true;
      arpOnTag = pi.id;
      arpOnDefault = pi.defaultNormalizedValue;
    }
  }

  // --- process (32-bit) ---
  ProcessSetup setup{};
  setup.processMode = kRealtime;
  setup.symbolicSampleSize = kSample32;
  setup.maxSamplesPerBlock = 512;
  setup.sampleRate = 48000.0;
  r = proc->setupProcessing(setup);
  check(r == kResultOk, "setupProcessing(sr=48000, block=512, kSample32)");
  check(comp->setActive(true) == kResultOk, "setActive(true)");
  check(proc->setProcessing(true) == kResultOk, "setProcessing(true)");
  check(proc->canProcessSampleSize(kSample32) == kResultOk, "canProcessSampleSize(kSample32)");
  check(proc->canProcessSampleSize(kSample64) == kResultOk, "canProcessSampleSize(kSample64)");

  const int kBlock = 512;
  float inL[kBlock], inR[kBlock], outL[kBlock], outR[kBlock];
  float* inChans[2] = {inL, inR};
  float* outChans[2] = {outL, outR};

  ProcessData data{};
  data.processMode = kRealtime;
  data.symbolicSampleSize = kSample32;
  data.numSamples = kBlock;
  data.numInputs = instrumentMode ? 0 : 1;
  data.numOutputs = 1;
  AudioBusBuffers inBus{}, outBus{};
  inBus.numChannels = 2;
  inBus.channelBuffers32 = inChans;
  outBus.numChannels = 2;
  outBus.channelBuffers32 = outChans;
  data.inputs = instrumentMode ? nullptr : &inBus;
  data.outputs = &outBus;

  int sampleIndex = 0;
  const double twoPi = 6.28318530717958647692;
  auto fillSine = [&](int n) {
    for (int i = 0; i < n; ++i) {
      const double t = static_cast<double>(sampleIndex + i) / 48000.0;
      const float s = static_cast<float>(0.5 * std::sin(twoPi * 220.0 * t));
      inL[i] = s;
      inR[i] = s;
    }
    sampleIndex += n;
  };

  if (instrumentMode) {
    // Instrument: MIDI note-on -> non-silent stereo output; note-off -> decay
    // to near-silence and report silence flags once no voices remain.
    EventList events(8);
    double lSumSq = 0.0, rSumSq = 0.0, peak = 0.0;
    long long frames = 0;
    bool finite = true;
    const int kOnBlocks = 47;  // 47 * 512 = 24064 frames (~0.50 s at 48 kHz)
    for (int b = 0; b < kOnBlocks; ++b) {
      events.clear();
      if (b == 0) {
        Event ev{};
        ev.busIndex = 0;
        ev.sampleOffset = 0;
        ev.type = Event::kNoteOnEvent;
        ev.noteOn.channel = 0;
        ev.noteOn.pitch = 60;
        ev.noteOn.velocity = 1.0f;
        ev.noteOn.noteId = -1;
        events.addEvent(ev);
      }
      data.inputEvents = &events;
      std::memset(outL, 0, sizeof(outL));
      std::memset(outR, 0, sizeof(outR));
      const tresult pr = proc->process(data);
      if (pr != kResultOk) { finite = false; break; }
      for (int i = 0; i < kBlock; ++i) {
        if (!std::isfinite(outL[i]) || !std::isfinite(outR[i])) finite = false;
        lSumSq += static_cast<double>(outL[i]) * outL[i];
        rSumSq += static_cast<double>(outR[i]) * outR[i];
        peak = std::max(peak, static_cast<double>(std::max(std::fabs(outL[i]), std::fabs(outR[i]))));
      }
      frames += kBlock;
    }
    data.inputEvents = nullptr;
    const double rmsL = frames > 0 ? std::sqrt(lSumSq / static_cast<double>(frames)) : 0.0;
    const double rmsR = frames > 0 ? std::sqrt(rSumSq / static_cast<double>(frames)) : 0.0;
    std::printf("instrument note-on: midi=60 vel=1.0, %d blocks (%lld frames ~%.2fs), rmsL=%.6f rmsR=%.6f peak=%.6f finite=%d\n",
                kOnBlocks, frames, static_cast<double>(frames) / 48000.0, rmsL, rmsR, peak, finite ? 1 : 0);
    check(finite, "instrument process(kSample32) output finite");
    check(rmsL > 1e-4 && rmsR > 1e-4, "instrument note-on produces non-silent stereo output");

    const int kOffBlocks = 141;  // 1.5 s release window
    const int kTailBlocks = 12;  // measure the last ~0.128 s
    double tailSumSq = 0.0;
    long long tailSamples = 0;
    bool relFinite = true;
    uint32 lastSilence = 0;
    for (int b = 0; b < kOffBlocks; ++b) {
      events.clear();
      if (b == 0) {
        Event off{};
        off.busIndex = 0;
        off.sampleOffset = 0;
        off.type = Event::kNoteOffEvent;
        off.noteOff.channel = 0;
        off.noteOff.pitch = 60;
        off.noteOff.velocity = 0.0f;
        off.noteOff.noteId = -1;
        events.addEvent(off);
      }
      data.inputEvents = &events;
      outBus.silenceFlags = 0;
      std::memset(outL, 0, sizeof(outL));
      std::memset(outR, 0, sizeof(outR));
      const tresult pr = proc->process(data);
      if (pr != kResultOk) { relFinite = false; break; }
      const RmsResult m = measure(outL, outR, kBlock);
      if (!m.finite) relFinite = false;
      if (b >= kOffBlocks - kTailBlocks) {
        tailSumSq += m.rms * m.rms * kBlock * 2;
        tailSamples += kBlock * 2;
      }
      lastSilence = outBus.silenceFlags;
    }
    data.inputEvents = nullptr;
    const double tailRms = tailSamples > 0 ? std::sqrt(tailSumSq / static_cast<double>(tailSamples)) : 1.0;
    std::printf("instrument note-off: %d blocks (~%.2fs), tailRms=%.8f silenceFlags=0x%x finite=%d\n",
                kOffBlocks, static_cast<double>(kOffBlocks * kBlock) / 48000.0, tailRms, lastSilence,
                relFinite ? 1 : 0);
    check(relFinite, "instrument release processing stays finite");
    check(tailRms < 1e-4, "instrument decays to near-silence after note-off");
    check(lastSilence != 0, "instrument reports silence flags once voices are inactive");

    // --- arpeggiator check (auto when ARP ON is exposed, or --arp) ---
    if (requireArp) check(hasArpParam, "arpeggiator: plug-in exposes ARP ON parameter");
    if (hasArpParam) {
      ctrl->setParamNormalized(arpOnTag, 1.0);
      double arpSumSq = 0.0;
      long long arpFrames = 0;
      bool arpFinite = true;
      const int kArpOnBlocks = 94;  // 94 * 512 = 48128 frames (~1.00 s at 48 kHz)
      for (int b = 0; b < kArpOnBlocks; ++b) {
        events.clear();
        if (b == 0) {
          Event ev{};
          ev.busIndex = 0;
          ev.sampleOffset = 0;
          ev.type = Event::kNoteOnEvent;
          ev.noteOn.channel = 0;
          ev.noteOn.pitch = 60;
          ev.noteOn.velocity = 1.0f;
          ev.noteOn.noteId = -1;
          events.addEvent(ev);
        }
        data.inputEvents = &events;
        std::memset(outL, 0, sizeof(outL));
        std::memset(outR, 0, sizeof(outR));
        const tresult pr = proc->process(data);
        if (pr != kResultOk) { arpFinite = false; break; }
        for (int i = 0; i < kBlock; ++i) {
          if (!std::isfinite(outL[i]) || !std::isfinite(outR[i])) arpFinite = false;
          arpSumSq += static_cast<double>(outL[i]) * outL[i] +
                      static_cast<double>(outR[i]) * outR[i];
        }
        arpFrames += kBlock;
      }
      data.inputEvents = nullptr;
      const double arpRms = arpFrames > 0 ? std::sqrt(arpSumSq / static_cast<double>(arpFrames * 2)) : 0.0;
      std::printf("instrument arp on: midi=60 held, %d blocks (~%.2fs), rms=%.6f finite=%d\n",
                  kArpOnBlocks, static_cast<double>(kArpOnBlocks * kBlock) / 48000.0, arpRms,
                  arpFinite ? 1 : 0);
      check(arpFinite, "arp process(kSample32) output finite");
      check(arpRms > 1e-4, "arp ARP ON: held key produces non-silent arpeggiated output");

      double arpTailSumSq = 0.0;
      long long arpTailSamples = 0;
      bool arpRelFinite = true;
      uint32 arpLastSilence = 0;
      for (int b = 0; b < kOffBlocks; ++b) {
        events.clear();
        if (b == 0) {
          Event off{};
          off.busIndex = 0;
          off.sampleOffset = 0;
          off.type = Event::kNoteOffEvent;
          off.noteOff.channel = 0;
          off.noteOff.pitch = 60;
          off.noteOff.velocity = 0.0f;
          off.noteOff.noteId = -1;
          events.addEvent(off);
        }
        data.inputEvents = &events;
        outBus.silenceFlags = 0;
        std::memset(outL, 0, sizeof(outL));
        std::memset(outR, 0, sizeof(outR));
        const tresult pr = proc->process(data);
        if (pr != kResultOk) { arpRelFinite = false; break; }
        const RmsResult m = measure(outL, outR, kBlock);
        if (!m.finite) arpRelFinite = false;
        if (b >= kOffBlocks - kTailBlocks) {
          arpTailSumSq += m.rms * m.rms * kBlock * 2;
          arpTailSamples += kBlock * 2;
        }
        arpLastSilence = outBus.silenceFlags;
      }
      data.inputEvents = nullptr;
      const double arpTailRms = arpTailSamples > 0 ? std::sqrt(arpTailSumSq / static_cast<double>(arpTailSamples)) : 1.0;
      std::printf("instrument arp off: %d blocks (~%.2fs), tailRms=%.8f silenceFlags=0x%x finite=%d\n",
                  kOffBlocks, static_cast<double>(kOffBlocks * kBlock) / 48000.0, arpTailRms, arpLastSilence,
                  arpRelFinite ? 1 : 0);
      check(arpRelFinite, "arp release processing stays finite");
      check(arpTailRms < 1e-4, "arp NoteOff decays to near-silence");
      check(arpLastSilence != 0, "arp reports silence flags once released");
      // Restore ARP ON default so later checks see the original routing.
      ctrl->setParamNormalized(arpOnTag, arpOnDefault);
    }
  } else {
  bool procFinite = true;
  double procPeak = 0.0;
  double procSumSq = 0.0;
  long long procSamples = 0;
  const int kBlocks = 60;
  for (int b = 0; b < kBlocks; ++b) {
    fillSine(kBlock);
    std::memset(outL, 0, sizeof(outL));
    std::memset(outR, 0, sizeof(outR));
    const tresult pr = proc->process(data);
    if (pr != kResultOk) { procFinite = false; break; }
    const RmsResult m = measure(outL, outR, kBlock);
    if (!m.finite) procFinite = false;
    if (m.peak > procPeak) procPeak = m.peak;
    procSumSq += m.rms * m.rms * kBlock * 2;
    procSamples += kBlock * 2;
  }
  const double procRms = std::sqrt(procSumSq / static_cast<double>(procSamples));
  std::printf("process32: %d blocks x %d frames, rms=%.6f peak=%.6f finite=%d\n",
              kBlocks, kBlock, procRms, procPeak, procFinite ? 1 : 0);
  check(procFinite, "process(kSample32) output finite");
  check(procRms > 1e-4, "process(kSample32) output non-silent");

  // Tail test: feed silence, a delay/reverb should still ring out. A pure
  // pass-through would output exact zeros here.
  double tailSumSq = 0.0;
  long long tailSamples = 0;
  bool tailFinite = true;
  for (int b = 0; b < 12; ++b) {
    std::memset(inL, 0, sizeof(inL));
    std::memset(inR, 0, sizeof(inR));
    std::memset(outL, 0, sizeof(outL));
    std::memset(outR, 0, sizeof(outR));
    proc->process(data);
    const RmsResult m = measure(outL, outR, kBlock);
    if (!m.finite) tailFinite = false;
    tailSumSq += m.rms * m.rms * kBlock * 2;
    tailSamples += kBlock * 2;
  }
  const double tailRms = std::sqrt(tailSumSq / static_cast<double>(tailSamples));
  std::printf("tail: 12 silent blocks, rms=%.8f finite=%d\n", tailRms, tailFinite ? 1 : 0);
  check(tailFinite, "silence-input processing stays finite");
  check(tailRms > 1e-6, "processing engine is active (non-zero tail on silent input)");
  }

  // --- state round-trip ---
  MemStream saved;
  r = comp->getState(&saved);
  std::printf("state: getState=%s bytes=%zu\n", r == kResultOk ? "OK" : "FAIL", saved.data.size());
  check(r == kResultOk && saved.data.size() > 8, "getState() produced state bytes");

  // Mutate parameter 0 via the controller, then restore the saved state.
  ctrl->setParamNormalized(firstParamTag, 0.5);
  const ParamValue mutated = ctrl->getParamNormalized(firstParamTag);
  MemStream loadCopy;
  loadCopy.data = saved.data;
  r = comp->setState(&loadCopy);
  check(r == kResultOk, "setState() accepts saved state");
  const ParamValue restored = ctrl->getParamNormalized(firstParamTag);
  std::printf("state: param0 default=%.6f mutated=%.6f restored=%.6f\n",
              firstParamDefault, mutated, restored);
  check(std::fabs(restored - firstParamDefault) < 1e-5, "setState() restores parameter values");

  MemStream savedAgain;
  comp->getState(&savedAgain);
  check(savedAgain.data == saved.data, "getState() after setState() is byte-identical");

  // --- parameter automation through process() ---
  {
    ParameterChanges changes(4);
    int32 qIndex = 0;
    IParamValueQueue* q = changes.addParameterData(firstParamTag, qIndex);
    int32 ptIndex = 0;
    if (q) q->addPoint(0, 0.0, ptIndex);
    data.inputParameterChanges = &changes;
    std::memset(inL, 0, sizeof(inL));
    std::memset(inR, 0, sizeof(inR));
    proc->process(data);
    data.inputParameterChanges = nullptr;
    const ParamValue after = ctrl->getParamNormalized(firstParamTag);
    std::printf("automation: param0 before=%.6f after=%.6f\n", firstParamDefault, after);
    check(std::fabs(after - 0.0) < 1e-6, "process inputParameterChanges drives parameter value");
  }

  // --- process (64-bit) ---
  comp->setActive(false);
  setup.symbolicSampleSize = kSample64;
  r = proc->setupProcessing(setup);
  check(r == kResultOk, "setupProcessing(kSample64)");
  comp->setActive(true);
  proc->setProcessing(true);
  {
    double inL64[kBlock], inR64[kBlock], outL64[kBlock], outR64[kBlock];
    double* in64[2] = {inL64, inR64};
    double* out64[2] = {outL64, outR64};
    ProcessData d64{};
    d64.processMode = kRealtime;
    d64.symbolicSampleSize = kSample64;
    d64.numSamples = kBlock;
    d64.numInputs = instrumentMode ? 0 : 1;
    d64.numOutputs = 1;
    AudioBusBuffers ib64{}, ob64{};
    ib64.numChannels = 2;
    ib64.channelBuffers64 = in64;
    ob64.numChannels = 2;
    ob64.channelBuffers64 = out64;
    d64.inputs = instrumentMode ? nullptr : &ib64;
    d64.outputs = &ob64;
    EventList ev64(8);
    double sumSq = 0.0;
    bool finite = true;
    int idx = 0;
    for (int b = 0; b < 5; ++b) {
      if (instrumentMode) {
        ev64.clear();
        if (b == 0) {
          Event ev{};
          ev.busIndex = 0;
          ev.sampleOffset = 0;
          ev.type = Event::kNoteOnEvent;
          ev.noteOn.channel = 0;
          ev.noteOn.pitch = 60;
          ev.noteOn.velocity = 1.0f;
          ev.noteOn.noteId = -1;
          ev64.addEvent(ev);
        }
        d64.inputEvents = &ev64;
      }
      for (int i = 0; i < kBlock; ++i) {
        const double t = static_cast<double>(idx + i) / 48000.0;
        const double s = 0.5 * std::sin(twoPi * 220.0 * t);
        inL64[i] = s;
        inR64[i] = s;
        outL64[i] = outR64[i] = 0.0;
      }
      idx += kBlock;
      proc->process(d64);
      for (int i = 0; i < kBlock; ++i) {
        if (!std::isfinite(outL64[i]) || !std::isfinite(outR64[i])) finite = false;
        sumSq += outL64[i] * outL64[i] + outR64[i] * outR64[i];
      }
    }
    d64.inputEvents = nullptr;
    const double rms = std::sqrt(sumSq / static_cast<double>(5 * kBlock * 2));
    std::printf("process64: 5 blocks x %d frames, rms=%.6f finite=%d\n", kBlock, rms, finite ? 1 : 0);
    check(finite, "process(kSample64) output finite");
    check(rms > 1e-4, "process(kSample64) output non-silent");
  }

  comp->setActive(false);

  // --- teardown ---
  proc->release();
  ctrl->release();
  comp->terminate();
  comp->release();
  factory->release();
  if (exitDll) exitDll();
  FreeLibrary(mod);

  std::printf("RESULT: %s (%d failure%s)\n", gFailures == 0 ? "PASS" : "FAIL", gFailures,
              gFailures == 1 ? "" : "s");
  return gFailures == 0 ? 0 : 1;
}
