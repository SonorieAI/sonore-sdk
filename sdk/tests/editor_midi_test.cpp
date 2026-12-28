// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: what an editor plays, wheels and MPE included, reaching the DSP.
//
// An editor could press a key and let go of it, and nothing more: a drawn
// pitch wheel had nowhere to send its bend, and the SDK's own MPE keyboard had
// nobody to play. A native editor and a page are driven here as their windows
// drive them, and the DSP writes down what it hears.
#define SONORE_BUILD_VST3 1
#define SONORE_NUM_PARAMS 1

#include <sonore/dsp.h>

#include <string>

namespace {
std::string g_midi;
float g_tuning = 0.0f;
} // namespace

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    for (const auto& e : ctx.midi) {
      const auto m = e.getMessage();
      char text[32];
      std::snprintf(text, sizeof text, "%02X,%d,%d ", (unsigned) m.getRawStatus(), m.getRawData1(), m.getRawData2());
      g_midi += text;
    }
    if (ctx.expression)
      for (const auto& x : *ctx.expression)
        if (x.expression == sonore::kExprTuning) g_tuning = x.value;
    ctx.main.clear();
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"x", "X", "", 0.0f, 1.0f, 0.0f, 0}};

static sonore::PluginDescriptor makeDesc() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.editormidi";
  d.name = "Sonore Editor MIDI Probe";
  d.vendor = "Sonorie";
  d.description = "Writes down the MIDI it is given.";
  d.url = "https://sonorie.com";
  d.isInstrument = true;
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "synth";
  d.supportsMpe = true;
  return d;
}
static const sonore::PluginDescriptor kDesc = makeDesc();

#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#include <sonore/gfx/mpe_keyboard.h>

#include <cmath>
#include <cstdio>
#include <memory>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

static const void* noExtension(const clap_host_t*, const char*) { return nullptr; }
static void nothing(const clap_host_t*) {}
static const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "editor-midi-test", "Sonorie", "", "1.0",
                                  noExtension, nothing, nothing, nothing};

static std::string drained(UiEventQueue& q) {
  std::string out;
  UiEventQueue::Event e;
  while (q.pop(&e)) {
    if (e.kind == UiEventQueue::Event::Kind::ParamSet) {
      out += "p ";
      continue;
    }
    const MidiMessage m = e.message();
    char text[32];
    std::snprintf(text, sizeof text, "%02X,%d,%d ", (unsigned) m.getRawStatus(), m.getRawData1(), m.getRawData2());
    out += text;
  }
  return out;
}

static void queue() {
  std::printf("the queue\n");
  auto q = std::make_unique<UiEventQueue>();
  UiEventQueue::Event e;
  bool every = true;
  for (int status = 0x80; status < 0xF0; ++status)
    for (int d1 : {0, 1, 63, 64, 127})
      for (int d2 : {0, 1, 64, 127}) {
        const bool two = (status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0;
        const MidiMessage in(status, d1, two ? 0 : d2);
        every = every && UiEventQueue::Event::midi(in, &e);
        const MidiMessage out = e.message();
        every = every && out.getRawStatus() == in.getRawStatus() && out.getRawData1() == in.getRawData1() &&
                out.getRawData2() == in.getRawData2();
      }
  check(every, "every kind of channel message comes out as it went in");
  check(!UiEventQueue::Event::midi(MidiMessage(0xF8, 0, 0), &e), "a clock is not one");

  // A host that is not draining: a wheel turned for minutes, then what must
  // not be lost.
  const auto push = [&](int s, int a, int b) { return UiEventQueue::Event::midi(MidiMessage(s, a, b), &e) && q->push(e); };
  push(0x90, 60, 100);
  for (int i = 0; i < 5000; ++i) push(0xB0, 1, i % 128);
  push(0xE0, 0, 65); // none of these waiting, and no room for another
  const bool kept = push(0xB0, 64, 0) && push(0x80, 60, 0);
  const std::string out = drained(*q);
  const std::string end = "B0,64,0 80,60,0 ";
  check(kept && out.find("90,60,100 ") == 0 && out.size() > end.size() && out.rfind(end) == out.size() - end.size(),
        "a full queue still takes the pedal and the note-off, last and in order");
  char last[16];
  std::snprintf(last, sizeof last, "B0,1,%d ", 4999 % 128);
  check(out.rfind("B0,1,") == out.rfind(last), "and the wheel is left where it was let go");
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  queue();

  const auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, kDesc.id);
  if (!plugin || !plugin->init(plugin) || !plugin->activate(plugin, 48000.0, 1, 256) || !plugin->start_processing(plugin))
    return 1;
  auto* inst = clapwrap::self(plugin);
  float left[256], right[256];
  float* out[2] = {left, right};
  clap_audio_buffer_t bus{};
  bus.data32 = out;
  bus.channel_count = 2;
  const clap_input_events_t none = {nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
                                    [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; }};
  const clap_output_events_t sink = {nullptr, [](const clap_output_events_t*, const clap_event_header_t*) { return true; }};
  const auto block = [&] {
    g_midi.clear();
    clap_process_t p{};
    p.frames_count = 256;
    p.audio_outputs = &bus;
    p.audio_outputs_count = 1;
    p.in_events = &none;
    p.out_events = &sink;
    plugin->process(plugin, &p);
    return g_midi;
  };
  block();

  std::printf("a native editor\n");
  const gfx::EditorHost host = clapwrap::makeEditorHost(inst);
  check((bool) host.sendMidi, "an instrument's editor can send MIDI");
  host.sendMidi(MidiMessage::controlChange(0, 1, 90));
  host.noteOn(60, 1.0f);
  host.sendMidi(MidiMessage(0xF8, 0, 0));
  host.sendMidi(MidiMessage::pitchBend(0, 16383));
  std::string heard = block();
  check(heard == "B0,1,90 90,60,127 E0,127,127 ", "a wheel, a note and a bend arrive in order: " + heard);
  check(std::fabs(g_tuning - 2.0f) < 0.01f, "and the bend is an ordinary keyboard's, two semitones");
  host.noteOff(60);
  host.sendMidi(MidiMessage::pitchBend(0, 8192));
  block();

  gfx::MPEKeyboardComponent keys;
  keys.setRange(60, 72);
  keys.setBounds({0.0f, 0.0f, 280.0f, 100.0f});
  keys.onMpeMessage = host.sendMidi;
  gfx::MouseEvent at;
  at.position = {17.5f, 90.0f}; // C
  keys.mouseDown(at);
  at.position.x = 87.5f; // slid to E
  keys.mouseDrag(at);
  block();
  char text[80];
  std::snprintf(text, sizeof text, "the MPE keyboard slides a note four semitones, and the DSP hears %.2f", g_tuning);
  check(std::fabs(g_tuning - 4.0f) < 0.01f, text);
  keys.mouseUp(at);
  heard = block();
  check(heard.compare(0, 1, "8") == 0, "and lets it go: " + heard);

  std::printf("a page\n");
  bridgedetail::PageHolds holds;
  const bridgedetail::PageHolds::Sink page = [&](const BridgeMessage& m) { clapwrap::guiOnMessage(inst, m); };
  const auto say = [&](const char* json) { holds.deliver(page, parseBridgeMessage(json)); };
  say("{\"type\":\"midi\",\"status\":227,\"data1\":0,\"data2\":80}");
  say("{\"type\":\"midi\",\"status\":147,\"data1\":62,\"data2\":100}");
  say("{\"type\":\"midi\",\"status\":211,\"data1\":77,\"data2\":0}");
  heard = block();
  check(heard == "E3,0,80 93,62,100 D3,77,0 ", "its bend, note and pressure on a channel of its own: " + heard);
  say("{\"type\":\"midi\",\"status\":248,\"data1\":0,\"data2\":0}");
  say("{\"type\":\"midi\",\"status\":144,\"data1\":200,\"data2\":1}");
  say("{\"type\":\"midi\",\"status\":144,\"data1\":1e300,\"data2\":1}");
  say("{\"type\":\"midi\",\"status\":144}");
  heard = block();
  check(heard.empty(), "what is no channel message is ignored: " + heard);
  holds.letGo(page);
  heard = block();
  check(heard == "83,62,64 ", "a page that goes has its note ended, on that channel: " + heard);
  holds.letGo(page);
  check(block().empty(), "once");
  holds.setShown(false, page);
  say("{\"type\":\"midi\",\"status\":147,\"data1\":62,\"data2\":100}");
  check(block().empty(), "a hidden page starts none");
  check(bridgeScript(kDesc).find("midi:function(") != std::string::npos, "and the bridge has it");
  plugin->stop_processing(plugin);
  plugin->deactivate(plugin);
  plugin->destroy(plugin);

  std::printf("the same page in VST3\n");
  auto vst = std::make_unique<vst3::Plugin>();
  vst3::viewOnMessage(vst.get(), parseBridgeMessage("{\"type\":\"midi\",\"status\":176,\"data1\":1,\"data2\":33}"));
  vst->shared.midi.clear();
  vst3::drainUiEvents(vst.get());
  check(vst->shared.midi.getNumEvents() == 1 && vst->shared.midi.begin()->message.getRawStatus() == 0xB0 &&
            vst->shared.midi.begin()->message.getRawData2() == 33,
        "its modulation wheel reaches the DSP's MIDI");

  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
