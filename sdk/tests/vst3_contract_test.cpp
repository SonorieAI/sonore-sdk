// SPDX-License-Identifier: Apache-2.0
// What the VST3 wrapper promises a host, asked of the wrapper itself: each of
// these was broken in a way that none of the example plugins would have shown.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>

#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

/** Channels of a key nobody declared that the DSP could see. */
static size_t g_undeclaredKey = 0;

struct SonoreDsp {
  std::vector<int> tuned; // the keys that were
  std::vector<int> notesOff;
  int prepares = 0;
  std::vector<int> bends; // where the wheel was, 0 to 16383
  int latency = 0;
  int latencySamples() const { return latency; }
  void prepare(const sonore::ProcessSpec&) { ++prepares; }
  void process(sonore::ProcessContext& ctx, const float*) {
    g_undeclaredKey += ctx.sidechain.getNumChannels();
    for (const auto& e : ctx.midi)
      if (e.message.isNoteOff()) notesOff.push_back(e.message.getNoteNumber());
      else if (e.message.isPitchWheel()) bends.push_back(e.message.getPitchWheelValue());
    if (ctx.expression)
      for (const auto& e : *ctx.expression) tuned.push_back(e.key);
  }
};

#define SONORE_NUM_PARAMS 1
static const char* const kSizes[] = {"Klein", "Gr\xc3\xb6\xc3\x9f" "er"};
static const float kValues[2][1] = {{0.0f}, {1.0f}};
static const sonore::Preset kPresets[] = {{"Init", kValues[0], 1}, {"Caf\xc3\xa9", kValues[1], 1}};
static sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"size", "Size", "", 0.0f, 1.0f, 0.0f, 2}};
static sonore::PluginDescriptor describe() {
  kParamTable[0].valueNames = kSizes;
  kParamTable[0].numValueNames = 2;
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.contract";
  d.name = "Contract";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.presets = kPresets;
  d.numPresets = 2;
  d.isInstrument = true;
  d.supportsMpe = true;
  d.producesMidi = true;
  d.editorLimits.minWidth = 400;
  d.editorLimits.minHeight = 300;
  d.editorLimits.maxWidth = 900;
  d.editorLimits.maxHeight = 700;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#include <sonore/preset_file.h>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

/** A handler that counts who is holding it, as one that deletes itself would. */
struct Handler {
  Steinberg_Vst_IComponentHandlerVtbl* lpVtbl;
  int refs = 1;
  int latencyRestarts = 0;
};
static Steinberg_tresult SMTG_STDMETHODCALLTYPE noInterface(void*, const Steinberg_TUID, void** o) {
  if (o) *o = nullptr;
  return Steinberg_kNoInterface;
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE hold(void* self) {
  return (Steinberg_uint32) ++((Handler*) self)->refs;
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE letGo(void* self) {
  return (Steinberg_uint32) --((Handler*) self)->refs;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE edit(void*, Steinberg_Vst_ParamID) { return Steinberg_kResultOk; }
static Steinberg_tresult SMTG_STDMETHODCALLTYPE perform(void*, Steinberg_Vst_ParamID, Steinberg_Vst_ParamValue) {
  return Steinberg_kResultOk;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE restart(void* self, Steinberg_int32 flags) {
  if (flags & Steinberg_Vst_RestartFlags_kLatencyChanged) ++((Handler*) self)->latencyRestarts;
  return Steinberg_kResultOk;
}
static Steinberg_Vst_IComponentHandlerVtbl g_handler = {noInterface, hold, letGo, edit, perform, edit, restart};

struct EventList {
  Steinberg_Vst_IEventListVtbl* lpVtbl;
  std::vector<Steinberg_Vst_Event> events;
};
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE oneRef(void*) { return 1; }
static Steinberg_int32 SMTG_STDMETHODCALLTYPE countEvents(void* self) {
  return (Steinberg_int32) ((EventList*) self)->events.size();
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE getEvent(void* self, Steinberg_int32 i, Steinberg_Vst_Event* e) {
  *e = ((EventList*) self)->events[(size_t) i];
  return Steinberg_kResultOk;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE refuseEvent(void*, Steinberg_Vst_Event*) { return Steinberg_kResultFalse; }
static Steinberg_Vst_IEventListVtbl g_eventList = {noInterface, oneRef,   oneRef,
                                                   countEvents, getEvent, refuseEvent};

/** One parameter's changes in a block, all of them at its start. */
struct Changes {
  Steinberg_Vst_IParameterChangesVtbl* lpVtbl;
  struct Queue {
    Steinberg_Vst_IParamValueQueueVtbl* lpVtbl;
    Steinberg_Vst_ParamID id;
    std::vector<double> points;
  } queue;
};
static Steinberg_int32 SMTG_STDMETHODCALLTYPE oneQueue(void*) { return 1; }
static Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE theQueue(void* self, Steinberg_int32) {
  return (Steinberg_Vst_IParamValueQueue*) &((Changes*) self)->queue;
}
static Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE noQueue(void*, const Steinberg_Vst_ParamID*, Steinberg_int32*) {
  return nullptr;
}
static Steinberg_Vst_ParamID SMTG_STDMETHODCALLTYPE queueId(void* self) { return ((Changes::Queue*) self)->id; }
static Steinberg_int32 SMTG_STDMETHODCALLTYPE queuePoints(void* self) {
  return (Steinberg_int32) ((Changes::Queue*) self)->points.size();
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE queuePoint(void* self, Steinberg_int32 i, Steinberg_int32* at,
                                                           Steinberg_Vst_ParamValue* v) {
  *at = 0;
  *v = ((Changes::Queue*) self)->points[(size_t) i];
  return Steinberg_kResultOk;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE noPoint(void*, Steinberg_int32, Steinberg_Vst_ParamValue, Steinberg_int32*) {
  return Steinberg_kResultFalse;
}
static Steinberg_Vst_IParameterChangesVtbl g_changes = {noInterface, oneRef, oneRef, oneQueue, theQueue, noQueue};
static Steinberg_Vst_IParamValueQueueVtbl g_queue = {noInterface, oneRef, oneRef, queueId, queuePoints, queuePoint, noPoint};

/** A host's stream of `size` zeros, or of zeros without end, which then has
 *  no end to seek to either. */
struct ZeroStream {
  Steinberg_IBStreamVtbl* lpVtbl = nullptr;
  int64_t size = -1, at = 0, given = 0;
};

static void testLargeState() {
  static Steinberg_IBStreamVtbl vtbl{};
  vtbl.read = [](void* self, void* out, Steinberg_int32 n, Steinberg_int32* got) -> Steinberg_tresult {
    auto* s = (ZeroStream*) self;
    if (s->size >= 0 && s->size - s->at < n) n = (Steinberg_int32) (s->size - s->at);
    std::memset(out, 0, (size_t) n);
    s->at += n;
    s->given += n;
    *got = n;
    return Steinberg_kResultOk;
  };
  vtbl.tell = [](void* self, Steinberg_int64* pos) -> Steinberg_tresult {
    *pos = ((ZeroStream*) self)->at;
    return Steinberg_kResultOk;
  };
  vtbl.seek = [](void* self, Steinberg_int64 pos, Steinberg_int32 mode, Steinberg_int64* to) -> Steinberg_tresult {
    auto* s = (ZeroStream*) self;
    if (s->size < 0) return Steinberg_kNotImplemented;
    s->at = mode == Steinberg_IBStream_IStreamSeekMode_kIBSeekEnd ? s->size + pos : pos;
    *to = s->at;
    return Steinberg_kResultOk;
  };
  constexpr int64_t kLimit = (int64_t) 256 << 20;
  const auto readBack = [&](int64_t size, int64_t* given) {
    ZeroStream stream;
    stream.lpVtbl = &vtbl;
    stream.size = size;
    std::vector<uint8_t> bytes;
    vst3::readWholeStream((Steinberg_IBStream*) &stream, bytes);
    *given = stream.given;
    return (int64_t) bytes.size();
  };
  int64_t given = 0;
  check(readBack(kLimit + 5000, &given) == kLimit + 5000 && given == kLimit + 5000,
        "a session of more than 256 MB is read to its end");
  check(readBack(kLimit, &given) == kLimit, "...and one of just that");
  check(readBack(-1, &given) <= kLimit + 4096, "a stream without an end is not read for ever");

  const std::string path = "vst3_contract_large.vstpreset", id(32, 'A');
  std::remove(path.c_str());
  std::vector<uint8_t> state((size_t) kLimit); // no room for the header round it
  bool there = writeVstPreset(path.c_str(), id, state);
  if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
    there = true;
    std::fclose(f);
    std::remove(path.c_str());
  }
  check(!there, "a .vstpreset too large to be opened again is not written");
  state.resize((size_t) kLimit - 76); // the largest there is
  Vst3PresetFile back;
  check(writeVstPreset(path.c_str(), id, state) && readVstPreset(path.c_str(), &back) &&
            back.componentState.size() == state.size(),
        "...and the largest that can be is, and opens");
  std::remove(path.c_str());
}

int main() {
  std::printf("-- what VST3 is promised --\n");
  testLargeState();
  vst3::Plugin* plugin = vst3::createPlugin();
  auto* component = (Steinberg_Vst_IComponent*) &plugin->component;
  auto* processor = (Steinberg_Vst_IAudioProcessor*) &plugin->processor;
  auto* controller = (Steinberg_Vst_IEditController*) &plugin->controller;
  component->lpVtbl->initialize(component, nullptr);

  for (const auto direction : {Steinberg_Vst_BusDirections_kInput, Steinberg_Vst_BusDirections_kOutput}) {
    Steinberg_Vst_BusInfo bus{};
    component->lpVtbl->getBusInfo(component, Steinberg_Vst_MediaTypes_kEvent, direction, 0, &bus);
    check(bus.channelCount == 16, direction == Steinberg_Vst_BusDirections_kInput
                                      ? "MIDI comes in on sixteen channels"
                                      : "...and goes out on as many");
  }

  // Everything a parameter shows can be typed back.
  const auto comesBack = [&](Steinberg_Vst_ParamID id, double value) {
    Steinberg_Vst_String128 shown{};
    double typed = -1.0;
    return controller->lpVtbl->getParamStringByValue(controller, id, value, shown) == Steinberg_kResultOk &&
           controller->lpVtbl->getParamValueByString(controller, id, shown, &typed) == Steinberg_kResultOk &&
           typed == value;
  };
  check(comesBack(0, 0.0) && comesBack(0, 1.0), "a choice is typed as it is shown, accents and all");
  check(comesBack(vst3::kProgramParamId, 0.0) && comesBack(vst3::kProgramParamId, 1.0),
        "and a preset by its name");
  Steinberg_Vst_String128 nonsense{};
  vst3::toString128("No such preset", nonsense);
  double value = -1.0;
  check(controller->lpVtbl->getParamValueByString(controller, vst3::kProgramParamId, nonsense, &value) !=
            Steinberg_kResultOk && value == -1.0,
        "...if there is one");

  // The limits are in the plugin's own units, and a host asks in the screen's.
  {
    Steinberg_IPlugView* view = controller->lpVtbl->createView(controller, "editor");
    Steinberg_IPlugViewContentScaleSupport* scale = nullptr;
    view->lpVtbl->queryInterface(view, Steinberg_IPlugViewContentScaleSupport_iid, (void**) &scale);
    const auto allowed = [&](Steinberg_int32 side, Steinberg_int32 w, Steinberg_int32 h) {
      Steinberg_ViewRect asked{10, 20, 10 + side, 20 + side}, got{};
      if (view->lpVtbl->checkSizeConstraint(view, &asked) != Steinberg_kResultTrue) return false;
      view->lpVtbl->onSize(view, &asked);
      view->lpVtbl->getSize(view, &got);
      return asked.right - asked.left == w && asked.bottom - asked.top == h && got.right == w &&
             got.bottom == h;
    };
    check(allowed(5000, 900, 700) && allowed(5, 400, 300) && allowed(-5, 400, 300),
          "a window can be as large and as small as the plugin says");
#if defined(__APPLE__)
    // Where a window is measured in points, and the pixels are the system's.
    check(scale && scale->lpVtbl->setContentScaleFactor(scale, 2.0f) != Steinberg_kResultOk &&
              allowed(5000, 900, 700),
          "...on a screen with twice the pixels as well");
#else
    check(scale && scale->lpVtbl->setContentScaleFactor(scale, 2.0f) == Steinberg_kResultOk &&
              allowed(5000, 1800, 1400) && allowed(5, 800, 600) && allowed(1000, 1000, 1000),
          "...on a screen with twice the pixels as well");
#endif
    if (scale) scale->lpVtbl->release(scale);
    view->lpVtbl->release(view);
  }

  Handler first{&g_handler}, second{&g_handler};
  const auto give = [&](Handler* h) {
    controller->lpVtbl->setComponentHandler(controller, (Steinberg_Vst_IComponentHandler*) h);
  };
  give(&first);
  check(first.refs == 2, "a handler is held for as long as it is used");
  give(&first);
  check(first.refs == 2, "...once, however often it is given");
  give(&second);
  check(first.refs == 1 && second.refs == 2, "...and let go for another");

  // A host that lists the parameters before it has activated a plugin with
  // latency was asked by each one for a restart, as the project opened.
  plugin->shared.dsp.latency = 64;
  controller->lpVtbl->getParamNormalized(controller, 0);
  controller->lpVtbl->setParamNormalized(controller, 0, 0.0);
  check(second.latencyRestarts == 0, "a latency the host has yet to read is no reason to restart");

  // 130 notes, none let go, in a map with room for 128: the last two take the
  // place of the first two. Then a whole tone up, for every one of them.
  Steinberg_Vst_ProcessSetup setup{};
  setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  setup.maxSamplesPerBlock = 64;
  setup.sampleRate = 48000.0;
  processor->lpVtbl->setupProcessing(processor, &setup);
  component->lpVtbl->setActive(component, 1);
  controller->lpVtbl->getParamNormalized(controller, 0);
  check(second.latencyRestarts == 0, "...nor one it read as it activated the plugin");
  static float memory[2][64];
  float* channels[2] = {memory[0], memory[1]};
  Steinberg_Vst_AudioBusBuffers out{};
  out.numChannels = 2;
  out.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = channels;
  EventList list{&g_eventList, {}};
  Steinberg_Vst_ProcessData data{};
  data.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  data.numSamples = 64;
  data.numOutputs = 1;
  data.outputs = &out;
  data.inputEvents = (Steinberg_Vst_IEventList*) &list;
  for (int i = 0; i < 130; ++i) {
    Steinberg_Vst_Event e{};
    e.type = Steinberg_Vst_Event_EventTypes_kNoteOnEvent;
    e.Steinberg_Vst_Event_noteOn.channel = (Steinberg_int16) (i / 100);
    e.Steinberg_Vst_Event_noteOn.pitch = (Steinberg_int16) (i % 100);
    e.Steinberg_Vst_Event_noteOn.velocity = 0.5f;
    e.Steinberg_Vst_Event_noteOn.noteId = 1000 + i;
    list.events.push_back(e);
  }
  processor->lpVtbl->process(processor, &data);
  list.events.clear();
  plugin->shared.dsp.tuned.clear();
  for (int i = 0; i < 130; ++i) {
    Steinberg_Vst_Event e{};
    e.type = Steinberg_Vst_Event_EventTypes_kNoteExpressionValueEvent;
    e.Steinberg_Vst_Event_noteExpressionValue.typeId = Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID;
    e.Steinberg_Vst_Event_noteExpressionValue.noteId = 1000 + i;
    e.Steinberg_Vst_Event_noteExpressionValue.value = 0.5 + 2.0 / 240.0;
    list.events.push_back(e);
  }
  processor->lpVtbl->process(processor, &data);
  const std::vector<int>& tuned = plugin->shared.dsp.tuned;
  check(tuned.size() == 128 && tuned.front() == 2 && tuned.back() == 29,
        "when more notes sound than can be told apart, the oldest is forgotten");

  // A host goes on bending a note in its release: Cubase draws one, a finger
  // slides as the key comes up. The id was forgotten with the note-off.
  {
    const auto off = [&](int id, int pitch) {
      Steinberg_Vst_Event e{};
      e.type = Steinberg_Vst_Event_EventTypes_kNoteOffEvent;
      e.Steinberg_Vst_Event_noteOff.pitch = (Steinberg_int16) pitch;
      e.Steinberg_Vst_Event_noteOff.noteId = id;
      list.events.push_back(e);
    };
    const auto on = [&](int id, int pitch) {
      Steinberg_Vst_Event e{};
      e.type = Steinberg_Vst_Event_EventTypes_kNoteOnEvent;
      e.Steinberg_Vst_Event_noteOn.pitch = (Steinberg_int16) pitch;
      e.Steinberg_Vst_Event_noteOn.velocity = 0.5f;
      e.Steinberg_Vst_Event_noteOn.noteId = id;
      list.events.push_back(e);
    };
    const auto bent = [&](std::vector<int> ids) {
      for (int id : ids) {
        Steinberg_Vst_Event e{};
        e.type = Steinberg_Vst_Event_EventTypes_kNoteExpressionValueEvent;
        e.Steinberg_Vst_Event_noteExpressionValue.typeId = Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID;
        e.Steinberg_Vst_Event_noteExpressionValue.noteId = id;
        e.Steinberg_Vst_Event_noteExpressionValue.value = 0.5;
        list.events.push_back(e);
      }
      plugin->shared.dsp.tuned.clear();
      processor->lpVtbl->process(processor, &data);
      list.events.clear();
      return plugin->shared.dsp.tuned;
    };
    list.events.clear();
    off(1010, 10);
    off(1020, 20);
    check(bent({1010, 1020}) == std::vector<int>({10, 20}), "a note is bent in its release as well");
    on(2000, 100);
    check(bent({1010, 1020, 2000, 1002}) == std::vector<int>({20, 100, 2}),
          "...and when there is room for no more, the one let go longest ago is forgotten first");
    on(1020, 101);
    on(2001, 102);
    check(bent({1020, 2001, 1002, 1003}) == std::vector<int>({101, 102, 3}),
          "...but not one struck again under its old name");
    on(2002, 110);
    processor->lpVtbl->process(processor, &data);
    list.events.clear();
    off(2002, -1);
    processor->lpVtbl->process(processor, &data);
    list.events.clear();
    plugin->shared.dsp.notesOff.clear();
    off(2002, -1);
    processor->lpVtbl->process(processor, &data);
    list.events.clear();
    check(plugin->shared.dsp.notesOff.empty(), "...and a note is let go by its name once");
  }

  // A controller is a parameter here, and a host can send one that is no number.
  {
    const Steinberg_Vst_ParamID wheel = vst3::midiCcParamId(0, Steinberg_Vst_ControllerNumbers_kPitchBend);
    const auto at = [&] { return controller->lpVtbl->getParamNormalized(controller, wheel); };
    controller->lpVtbl->setParamNormalized(controller, wheel, 0.75);
    check(at() == 0.75 && controller->lpVtbl->setParamNormalized(controller, wheel, std::nan("")) != Steinberg_kResultOk &&
              at() == 0.75,
          "a wheel moved to what is no number stays where it is");
    list.events.clear();
    plugin->shared.dsp.bends.clear();
    Changes changes{&g_changes, {&g_queue, wheel, {0.5, std::nan(""), 1.0}}};
    data.inputParameterChanges = (Steinberg_Vst_IParameterChanges*) &changes;
    processor->lpVtbl->process(processor, &data);
    data.inputParameterChanges = nullptr;
    check(plugin->shared.dsp.bends == std::vector<int>({8192, 16383}) && at() == 1.0,
          "...while it plays as well, and is not bent down");
    Steinberg_Vst_String128 text{};
    controller->lpVtbl->getParamStringByValue(controller, wheel, std::nan(""), text);
    check(vst3::utf16ToUtf8(text, 128) == "0", "...and is shown as one");
    double typed = -1.0;
    vst3::toString128("up", text);
    check(controller->lpVtbl->getParamValueByString(controller, wheel, text, &typed) != Steinberg_kResultOk && typed == -1.0,
          "...and what is typed has to be one");
    // A German DAW, where the C library's own point is a comma.
    const std::string locale = std::setlocale(LC_NUMERIC, nullptr);
    if (std::setlocale(LC_NUMERIC, "de-DE") || std::setlocale(LC_NUMERIC, "de_DE.UTF-8")) {
      double point = -1.0, comma = -1.0;
      vst3::toString128("8191.5", text);
      controller->lpVtbl->getParamValueByString(controller, wheel, text, &point);
      vst3::toString128(" 8191,5", text);
      controller->lpVtbl->getParamValueByString(controller, wheel, text, &comma);
      check(point == comma && std::fabs(point * 16383.0 - 8191.5) < 1e-6,
            "...with a point or a comma, in whatever locale the host is");
      std::setlocale(LC_NUMERIC, locale.c_str());
    } else {
      std::printf("  ---- no comma locale on this machine: typing in one did not run ----\n");
    }
  }

  // A look-ahead turned on the plugin's own face, in a host that does not poll
  // its parameters: the open editor's clock is the only main-thread call left.
  second.latencyRestarts = 0;
  plugin->shared.dsp.latency = 128;
  vst3::viewTick(plugin);
  vst3::viewTick(plugin);
  check(second.latencyRestarts == 1, "a latency that moved is told to the host from the page's clock, once");
  vst3::prepareNativeEditor(nullptr, plugin);
  plugin->shared.dsp.latency = 0;
  if (plugin->shared.nativeEditor.onClock) plugin->shared.nativeEditor.onClock();
  check(second.latencyRestarts == 2, "...and from the native editor's");

  const int before = plugin->shared.dsp.prepares;
  processor->lpVtbl->setProcessing(processor, 0);
  processor->lpVtbl->setProcessing(processor, 1);
  check(plugin->shared.dsp.prepares == before + 1, "stopped and started, it forgets what it played");
  processor->lpVtbl->setProcessing(processor, 0);
  processor->lpVtbl->setProcessing(processor, 1);
  check(plugin->shared.dsp.prepares == before + 1, "...and has nothing to forget if it played nothing");

  component->lpVtbl->setActive(component, 0);
  component->lpVtbl->terminate(component);
  check(second.refs == 1, "nothing of the host's is held at the end");
  check(g_undeclaredKey == 0, "a DSP that declares no key input sees one with no channels, not two of nothing");
  component->lpVtbl->release(component);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
