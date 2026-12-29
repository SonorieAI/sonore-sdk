// SPDX-License-Identifier: Apache-2.0
// What a player does, as a CLAP host says it and as a VST3 host does, and what
// the DSP hears of it: a key pressed, held harder, and let go.
//
// The two formats have different words for each of these, and a word nobody
// listens for makes no noise. The pressure of one key was such a word.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

struct SonoreDsp {
  std::vector<sonore::MidiMessage> midi;
  std::vector<size_t> when; // each of those, in samples from the start
  std::vector<size_t> dumps; // and the same of every SysEx
  size_t played = 0;
  std::vector<sonore::NoteExpressionBuffer::Entry> expression;
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    for (const auto& e : ctx.midi) {
      midi.push_back(e.getMessage());
      when.push_back(played + (size_t) e.samplePosition);
    }
    for (const auto* e = ctx.midi.sysexBegin(); e != ctx.midi.sysexEnd(); ++e)
      dumps.push_back(played + (size_t) e->samplePosition);
    played += ctx.getNumSamples();
    if (ctx.expression)
      for (const auto& e : *ctx.expression) expression.push_back(e);
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.midi-in";
  d.name = "MIDI In";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.isInstrument = true;
  return d;
}
static sonore::PluginDescriptor kDesc = describe(); // MPE is turned on halfway

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#define SONORE_BUILD_LV2
#include <sonore/lv2_wrapper.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

constexpr uint32_t kFrames = 64;
static float g_memory[2][kFrames];
static float* g_out[2] = {g_memory[0], g_memory[1]};

static bool heard(const SonoreDsp& dsp, int status, int d1, int d2) {
  for (const auto& m : dsp.midi)
    if (m.getRawStatus() == status && m.getRawData1() == d1 && m.getRawData2() == d2) return true;
  return false;
}

/** The pressure the DSP was last told a key is under, or -1. */
static double pressure(const SonoreDsp& dsp, int channel, int key) {
  double last = -1.0;
  for (const auto& e : dsp.expression)
    if (e.expression == sonore::kExprPressure && e.channel == channel && e.key == key) last = e.value;
  return last;
}

/** The same questions of both formats. */
static void ask(const SonoreDsp& dsp, const std::string& format) {
  check(heard(dsp, 0x92, 60, 127), format + ": a key struck as hard as can be is struck");
  check(heard(dsp, 0x92, 61, 127), format + ": ...and harder than that is not let go");
  check(heard(dsp, 0x82, 60, 64), format + ": how a key was let go is heard");
  if (kDesc.supportsMpe) check(pressure(dsp, 2, 60) > 0.49 && pressure(dsp, 2, 60) < 0.51,
                               format + ": how hard a key is held is its note's expression");
  else check(heard(dsp, 0xA2, 60, 64), format + ": how hard a key is held is heard");
  check(heard(dsp, 0xA2, 61, 0) && pressure(dsp, 2, 61) == -1.0,
        format + ": a pressure that is no number is none in MIDI, and no expression");
}

static void inClap() {
  using namespace sonore::clapwrap;
  static const clap_host_t host = {CLAP_VERSION_INIT, nullptr, "test", "", "", "1",
                                   [](const clap_host_t*, const char*) -> const void* { return nullptr; },
                                   [](const clap_host_t*) {}, [](const clap_host_t*) {},
                                   [](const clap_host_t*) {}};
  Instance inst;
  inst.host = &host;
  inst.plugin.plugin_data = &inst;
  pluginInit(&inst.plugin);
  pluginActivate(&inst.plugin, 48000.0, 1, kFrames);

  const auto note = [](uint16_t type, int16_t key, double velocity) {
    clap_event_note_t e{};
    e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, type, 0};
    e.note_id = key;
    e.channel = 2;
    e.key = key;
    e.velocity = velocity;
    return e;
  };
  const clap_event_note_t on = note(CLAP_EVENT_NOTE_ON, 60, 1.0), hard = note(CLAP_EVENT_NOTE_ON, 61, 1.01),
                          off = note(CLAP_EVENT_NOTE_OFF, 60, 0.5);
  clap_event_note_expression_t press{};
  press.header = {sizeof(press), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_EXPRESSION, 0};
  press.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
  press.note_id = 60;
  press.channel = -1; // by the note's id alone, as a host may
  press.key = -1;
  press.value = 0.5;
  clap_event_note_expression_t none = press;
  none.note_id = 61;
  none.value = std::nan("");
  static const clap_event_header_t* list[5];
  list[0] = &on.header, list[1] = &hard.header, list[2] = &press.header, list[3] = &none.header, list[4] = &off.header;
  const clap_input_events_t events = {
      nullptr, [](const clap_input_events_t*) -> uint32_t { return 5; },
      [](const clap_input_events_t*, uint32_t i) { return list[i]; }};
  clap_audio_buffer_t out{};
  out.channel_count = 2;
  out.data32 = g_out;
  clap_process_t process{};
  process.frames_count = kFrames;
  process.audio_outputs = &out;
  process.audio_outputs_count = 1;
  process.in_events = &events;
  pluginProcess(&inst.plugin, &process);
  ask(inst.dsp, "CLAP");
  if (!kDesc.supportsMpe) return;

  // A key struck again, by a host that names no notes, in a block with more
  // expression than there is room for: its value is at its own note-on, not
  // written over one of the note before.
  static std::vector<clap_event_note_expression_t> steps;
  static clap_event_note_t strikes[2];
  static std::vector<const clap_event_header_t*> crowd;
  press.channel = 2;
  press.expression_id = CLAP_NOTE_EXPRESSION_TUNING;
  for (int i = 0; i < 222; ++i) {
    press.header.time = i / 4;
    press.note_id = i == 0 || i == 221 ? -1 : 61;
    press.key = i == 0 || i == 221 ? 70 : 61;
    press.value = i / 10.0;
    if (i == 221) press.header.time = 60;
    steps.push_back(press);
  }
  for (int i = 0; i < 2; ++i) {
    strikes[i] = note(CLAP_EVENT_NOTE_ON, 70, 1.0);
    strikes[i].note_id = -1;
    strikes[i].header.time = i * 60;
  }
  for (const auto& e : steps) {
    if (e.key == 70) crowd.push_back(&strikes[e.header.time == 60 ? 1 : 0].header);
    crowd.push_back(&e.header);
  }
  const clap_input_events_t crowded = {
      nullptr, [](const clap_input_events_t*) -> uint32_t { return (uint32_t) crowd.size(); },
      [](const clap_input_events_t*, uint32_t i) { return crowd[i]; }};
  process.in_events = &crowded;
  inst.dsp.expression.clear();
  pluginProcess(&inst.plugin, &process);
  float first = -1.0f, second = -1.0f;
  for (const auto& e : inst.dsp.expression)
    if (e.key == 70) (e.samplePosition < 60 ? first : second) = e.value;
  check(first == 0.0f && std::fabs(second - 22.1f) < 1e-4f,
        "CLAP: a key struck again in a crowded block has its own tuning, and the note before keeps the one it had");
}

struct EventList {
  Steinberg_Vst_IEventListVtbl* lpVtbl;
  std::vector<Steinberg_Vst_Event> events;
};
static Steinberg_tresult SMTG_STDMETHODCALLTYPE noInterface(void*, const Steinberg_TUID, void**) {
  return Steinberg_kNoInterface;
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE oneRef(void*) { return 1; }
static Steinberg_int32 SMTG_STDMETHODCALLTYPE countEvents(void* self) {
  return (Steinberg_int32) ((EventList*) self)->events.size();
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE getEvent(void* self, Steinberg_int32 i,
                                                         Steinberg_Vst_Event* e) {
  *e = ((EventList*) self)->events[(size_t) i];
  return Steinberg_kResultOk;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE refuseEvent(void*, Steinberg_Vst_Event*) {
  return Steinberg_kResultFalse;
}
static Steinberg_Vst_IEventListVtbl g_eventList = {noInterface, oneRef,   oneRef,
                                                   countEvents, getEvent, refuseEvent};

static void inVst3() {
  using namespace sonore;
  vst3::Plugin* plugin = vst3::createPlugin();
  auto* component = (Steinberg_Vst_IComponent*) &plugin->component;
  auto* processor = (Steinberg_Vst_IAudioProcessor*) &plugin->processor;
  component->lpVtbl->initialize(component, nullptr);
  Steinberg_Vst_ProcessSetup setup{};
  setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  setup.maxSamplesPerBlock = kFrames;
  setup.sampleRate = 48000.0;
  processor->lpVtbl->setupProcessing(processor, &setup);
  component->lpVtbl->setActive(component, 1);

  EventList list{&g_eventList, {}};
  const auto on = [&](Steinberg_int16 key, float velocity) {
    Steinberg_Vst_Event e{};
    e.type = Steinberg_Vst_Event_EventTypes_kNoteOnEvent;
    e.Steinberg_Vst_Event_noteOn.channel = 2;
    e.Steinberg_Vst_Event_noteOn.pitch = key;
    e.Steinberg_Vst_Event_noteOn.velocity = velocity;
    e.Steinberg_Vst_Event_noteOn.noteId = key;
    list.events.push_back(e);
  };
  on(60, 1.0f);
  on(61, 1.01f);
  Steinberg_Vst_Event press{};
  press.type = Steinberg_Vst_Event_EventTypes_kPolyPressureEvent;
  press.Steinberg_Vst_Event_polyPressure.channel = 2;
  press.Steinberg_Vst_Event_polyPressure.pitch = 60;
  press.Steinberg_Vst_Event_polyPressure.pressure = 0.5f;
  press.Steinberg_Vst_Event_polyPressure.noteId = 60;
  list.events.push_back(press);
  press.Steinberg_Vst_Event_polyPressure.pitch = 61;
  press.Steinberg_Vst_Event_polyPressure.pressure = std::nanf("");
  press.Steinberg_Vst_Event_polyPressure.noteId = 61;
  list.events.push_back(press);
  Steinberg_Vst_Event off{};
  off.type = Steinberg_Vst_Event_EventTypes_kNoteOffEvent;
  off.Steinberg_Vst_Event_noteOff.channel = 2;
  off.Steinberg_Vst_Event_noteOff.pitch = 60;
  off.Steinberg_Vst_Event_noteOff.velocity = 0.5f;
  off.Steinberg_Vst_Event_noteOff.noteId = 60;
  list.events.push_back(off);

  Steinberg_Vst_AudioBusBuffers out{};
  out.numChannels = 2;
  out.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = g_out;
  Steinberg_Vst_ProcessData data{};
  data.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  data.numSamples = kFrames;
  data.numOutputs = 1;
  data.outputs = &out;
  data.inputEvents = (Steinberg_Vst_IEventList*) &list;
  processor->lpVtbl->process(processor, &data);
  ask(plugin->shared.dsp, "VST3");

  component->lpVtbl->setActive(component, 0);
  component->lpVtbl->terminate(component);
  component->lpVtbl->release(component);
}

/** A run() has no longest: a host that renders may ask for a second at a time. */
static void inLv2() {
  static std::vector<std::string> uris;
  LV2_URID_Map map{nullptr, [](LV2_URID_Map_Handle, const char* uri) -> LV2_URID {
                     for (size_t i = 0; i < uris.size(); ++i)
                       if (uris[i] == uri) return (LV2_URID) (i + 1);
                     uris.push_back(uri);
                     return (LV2_URID) uris.size();
                   }};
  const LV2_Feature feature{LV2_URID__map, &map};
  const LV2_Feature* const features[] = {&feature, nullptr};
  const LV2_Descriptor* d = lv2_descriptor(0);
  auto* self = (sonore::lv2::Plugin*) d->instantiate(d, 48000.0, "", features);
  if (!self) return check(false, "LV2: the plugin is created");

  constexpr uint32_t kLong = 20000;
  std::vector<float> left(kLong), right(kLong);
  self->audioOut[0] = left.data();
  self->audioOut[1] = right.data();

  alignas(8) uint8_t memory[512] = {};
  auto* sequence = (LV2_Atom_Sequence*) memory;
  sequence->atom.type = self->uridAtomSequence;
  sequence->atom.size = (uint32_t) sizeof(LV2_Atom_Sequence_Body);
  const auto say = [&](int64_t frame, std::initializer_list<uint8_t> bytes) {
    auto* event = (LV2_Atom_Event*) ((uint8_t*) &sequence->body + sequence->atom.size);
    event->time.frames = frame;
    event->body.type = self->uridMidiEvent;
    event->body.size = (uint32_t) bytes.size();
    std::copy(bytes.begin(), bytes.end(), (uint8_t*) (event + 1));
    sequence->atom.size += (uint32_t) sizeof(LV2_Atom_Event) + 8;
  };
  const std::vector<size_t> times = {100, 8191, 8192, 9000, 16384, kLong - 1};
  for (size_t t : times) say((int64_t) t, {0x90, 60, 100});
  say(12345, {0xF0, 0x7D, 0x01, 0xF7});
  say(kLong + 50, {0x80, 60, 0}); // a host's mistake, and still the note's end
  self->midiIn = sequence;

  d->activate(self);
  d->run(self, kLong);
  const SonoreDsp& dsp = self->shared.dsp;
  std::vector<size_t> want = times;
  want.push_back(kLong - 1);
  check(dsp.when == want, "LV2: every note of a long run() is where it was written");
  check(dsp.dumps == std::vector<size_t>{12345}, "LV2: ...and what is longer than a note");
  sequence->atom.size = (uint32_t) sizeof(LV2_Atom_Sequence_Body);
  d->run(self, kLong);
  check(dsp.when == want && dsp.dumps.size() == 1, "LV2: and none is played twice");
  d->deactivate(self);
  d->cleanup(self);
}

int main() {
  std::printf("-- a DSP that takes MIDI --\n");
  inClap();
  inVst3();
  inLv2();
  std::printf("-- and one that takes expression --\n");
  kDesc.supportsMpe = true;
  inClap();
  inVst3();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
