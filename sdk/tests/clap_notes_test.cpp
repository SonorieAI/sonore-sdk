// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: CLAP note-off and choke events reach the notes they address.
//
// A CLAP note event addresses notes by note_id, key and channel, any of which
// may be -1: a wildcard, or "unspecified" for the id. The wrapper turned
// channel -1 into channel 0 -- so on an MPE instrument, whose notes sit on
// channels 1-15, a wildcard-channel note-off released nothing and the note
// hung -- and treated key -1 as "every note" even when a note_id named ONE
// voice: a choke meant for a single note silenced the whole chord.
//
// So does a note expression that names its note by note_id alone: passed on
// with key and channel -1, it reached no voice.
//
// The probe instrument records every MIDI message it is given, and where in
// the host's block it was given it.
//
// Event times. The host's were passed on as they came: a note-off timed at the
// end of the block or past it sat where a DSP that stops at its last frame
// never reached it, and the note hung.
//
// And notes that arrive with no block to play in: a zero-length process()
// call, and the editor's keyboard drained by params.flush(). Both were kept
// only until the next process() call cleared them unplayed.
//
// And a block longer than activate() allowed, which went to the DSP whole:
// past the end of everything the DSP had sized to the promised maximum.
//
// The last part has the probe play its notes through renderVoices(), for what
// passes between a host and an instrument's voices: a choke of one note, the
// host's modulation, and the end of every note.
#define SONORE_NUM_PARAMS 1

#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include <sonore/dsp.h>
#include <sonore/transport.h>

struct Received {
  int status, data1;
  int at; // in the host's block
  int data2;
};
static std::vector<Received> g_received;
static std::vector<size_t> g_blockSizes; // as the DSP was given them
static size_t g_offset = 0;              // where in the host's block this one starts
static float g_counter = 0.0f;
struct ReceivedExpression {
  int key, channel;
  float value;
};
static std::vector<ReceivedExpression> g_expressions;

static sonore::TransportInfo g_transport;

static int g_prepares = 0, g_resets = 0;

/** Channels of a key nobody declared that the DSP could see. */
static size_t g_undeclaredKey = 0;

/** What the DSP does past recording: play its voices, send SysEx out. */
static bool g_playVoices = false, g_sendSysex = false;
static int g_release = 0; // of a voice, in samples; 0 stops at the note-off
static int g_modsHanded = 0; // ProcessContext::paramMods, this block

/** A steady quarter, more with modulation. */
struct ProbeVoice {
  bool active = false;
  int left = -1;
  sonore::NoteModulation<1> mods;
  void noteOn(int, float) {
    active = true;
    left = -1;
    mods.noteStarted();
  }
  void noteOff() {
    if (g_release == 0) active = false;
    else left = g_release;
  }
  void kill() { active = false; }
  bool isActive() const { return active; }
  float render() {
    if (left > 0 && --left == 0) active = false;
    return 0.25f + mods.offset(0);
  }
  void setParamMod(int param, float amount) { mods.setOwn(param, amount); }
  void setParamModWide(int param, float amount) { mods.setWide(param, amount); }
};
using ProbeVoices = sonore::VoiceManager<ProbeVoice, 8>;
static ProbeVoices::Mode g_mode = ProbeVoices::Mode::Poly;

struct SonoreDsp {
  ProbeVoices voices;
  void prepare(const sonore::ProcessSpec&) {
    ++g_prepares;
    voices.reset();
  }
  void reset() {
    ++g_resets;
    voices.reset();
  }
  void setTransport(const sonore::TransportInfo& t) { g_transport = t; }
  void process(sonore::ProcessContext& ctx, const float*) {
    if (g_playVoices) {
      g_modsHanded = ctx.paramMods ? ctx.paramMods->getNumEvents() : 0;
      voices.setMode(g_mode);
      sonore::renderVoices(voices, ctx);
      return;
    }
    if (g_sendSysex) {
      // The host's own passed on, and then one of the plugin's ahead of it.
      const uint8_t own[4] = {0xF0, 0x7D, 1, 0xF7};
      sonore::forwardSysex(ctx.midi, ctx.midiOut);
      ctx.midiOut.addSysex(own, sizeof(own), 3);
      ctx.midiOut.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 20);
    }
    g_undeclaredKey += ctx.sidechain.getNumChannels();
    sonore::AudioBlock<float>& io = ctx.main;
    const sonore::MidiBuffer& midi = ctx.midi;
    if (ctx.expression)
      for (const auto& x : *ctx.expression) g_expressions.push_back({x.key, x.channel, x.value});
    for (const auto& e : midi)
      g_received.push_back({e.getMessage().getRawStatus(), e.getMessage().getRawData1(),
                            (int) g_offset + e.samplePosition, e.getMessage().getRawData2()});
    io.clear();
    // A count that runs on from one call to the next, so the host's buffer
    // shows whether each piece of it was written where it belongs.
    float* out = io.getChannelPointer(0);
    for (size_t i = 0; i < io.getNumSamples(); ++i) out[i] = g_counter++;
    g_blockSizes.push_back(io.getNumSamples());
    g_offset += io.getNumSamples();
  }
};

#include <sonore/plugin.h>

static sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"x", "X", "", 0.0f, 1.0f, 0.0f, 0}};
static sonore::PluginDescriptor makeDesc() {
  kParamTable[0].modulatable = kParamTable[0].modulatablePerNote = true;
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.clapnotes";
  d.name = "Sonore CLAP Notes Probe";
  d.vendor = "Sonorie";
  d.description = "Records every MIDI message.";
  d.url = "https://sonorie.com";
  d.isInstrument = true;
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.supportsMpe = true; // so note expressions reach the DSP
  d.producesMidi = true; // and its SysEx the host
  return d;
}
static const sonore::PluginDescriptor kDesc = makeDesc();

#include <sonore/clap_wrapper.h>

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

namespace {
const void* hostGetExtension(const clap_host_t*, const char*) { return nullptr; }
void hostRequest(const clap_host_t*) {}
const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "com.sonorie.clap-notes-test", "Sonorie",
                           "",                "1.0",   hostGetExtension,            hostRequest,
                           hostRequest,       hostRequest};

std::vector<clap_event_note_t> g_events;
uint32_t inSize(const clap_input_events_t*) { return (uint32_t) g_events.size(); }
const clap_event_header_t* inGet(const clap_input_events_t*, uint32_t i) {
  return i < g_events.size() ? &g_events[i].header : nullptr;
}
const clap_input_events_t kIn = {nullptr, inSize, inGet};
bool outPush(const clap_output_events_t*, const clap_event_header_t*) { return true; }
const clap_output_events_t kOut = {nullptr, outPush};

clap_event_note_t note(uint16_t type, uint32_t time, int32_t id, int16_t channel, int16_t key) {
  clap_event_note_t e{};
  e.header.size = sizeof(e);
  e.header.time = time;
  e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  e.header.type = type;
  e.note_id = id;
  e.port_index = 0;
  e.channel = channel;
  e.key = key;
  e.velocity = 0.8;
  return e;
}

float g_left[1024], g_right[1024];

void runBlock(const clap_plugin_t* plugin, uint32_t frames = 64) {
  float* out[2] = {g_left, g_right};
  clap_audio_buffer_t outBuf{};
  outBuf.data32 = out;
  outBuf.channel_count = 2;
  clap_process_t p{};
  p.frames_count = frames;
  p.steady_time = -1;
  p.audio_outputs = &outBuf;
  p.audio_outputs_count = 1;
  p.in_events = &kIn;
  p.out_events = &kOut;
  g_received.clear();
  g_expressions.clear();
  g_blockSizes.clear();
  g_offset = 0;
  plugin->process(plugin, &p);
}

int receivedAt(int status, int data1) {
  for (const Received& r : g_received)
    if (r.status == status && r.data1 == data1) return r.at;
  return -1000;
}

bool has(int status, int data1) {
  for (const Received& r : g_received)
    if (r.status == status && r.data1 == data1) return true;
  return false;
}

// ── A host and the voices ───────────────────────────────────────────────────
union AnyEvent {
  clap_event_header_t header;
  clap_event_note_t note;
  clap_event_midi_t midi;
  clap_event_param_mod_t mod;
  clap_event_midi_sysex_t sysex;
};
AnyEvent any(const clap_event_note_t& n) {
  AnyEvent e;
  std::memset(&e, 0, sizeof(e));
  e.note = n;
  return e;
}
AnyEvent damper(uint32_t time, int value) {
  AnyEvent e;
  std::memset(&e, 0, sizeof(e));
  e.midi.header = {sizeof(clap_event_midi_t), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
  e.midi.data[0] = 0xB0;
  e.midi.data[1] = 64;
  e.midi.data[2] = (uint8_t) value;
  return e;
}
/** The plugin-wide modulation of the one parameter. */
AnyEvent modulation(double amount) {
  AnyEvent e;
  std::memset(&e, 0, sizeof(e));
  e.mod.header = {sizeof(clap_event_param_mod_t), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_MOD, 0};
  e.mod.note_id = -1;
  e.mod.port_index = e.mod.channel = e.mod.key = -1;
  e.mod.amount = amount;
  return e;
}
AnyEvent on(uint32_t time, int32_t id, int16_t key) { return any(note(CLAP_EVENT_NOTE_ON, time, id, 0, key)); }
AnyEvent off(uint32_t time, int32_t id, int16_t key) { return any(note(CLAP_EVENT_NOTE_OFF, time, id, 0, key)); }
AnyEvent choke(uint32_t time, int32_t id, int16_t key) { return any(note(CLAP_EVENT_NOTE_CHOKE, time, id, 0, key)); }

/** What the plugin sent back: its NOTE_ENDs, and when it sent each event. */
struct Sent {
  std::vector<int> endedKeys;
  std::vector<uint32_t> times;
  int ends(int key) const {
    int n = 0;
    for (const int k : endedKeys) n += k == key ? 1 : 0;
    return n;
  }
};

/** Run a 64-frame block of these events, or flush them, and say what level it
 *  ended on. */
float give(const clap_plugin_t* plugin, std::vector<AnyEvent> events, Sent* sent = nullptr, bool flush = false) {
  struct List {
    static uint32_t size(const clap_input_events_t* l) {
      return (uint32_t) static_cast<std::vector<AnyEvent>*>(l->ctx)->size();
    }
    static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t i) {
      return &(*static_cast<std::vector<AnyEvent>*>(l->ctx))[i].header;
    }
    static bool push(const clap_output_events_t* l, const clap_event_header_t* h) {
      Sent* s = static_cast<Sent*>(l->ctx);
      if (!s) return true;
      s->times.push_back(h->time);
      if (h->type == CLAP_EVENT_NOTE_END) s->endedKeys.push_back(reinterpret_cast<const clap_event_note_t*>(h)->key);
      return true;
    }
  };
  const clap_input_events_t in = {&events, List::size, List::get};
  const clap_output_events_t out = {sent, List::push};
  if (flush) {
    static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS))->flush(plugin, &in, &out);
    return 0.0f;
  }
  float* channels[2] = {g_left, g_right};
  clap_audio_buffer_t outBuf{};
  outBuf.data32 = channels;
  outBuf.channel_count = 2;
  clap_process_t p{};
  p.frames_count = 64;
  p.steady_time = -1;
  p.audio_outputs = &outBuf;
  p.audio_outputs_count = 1;
  p.in_events = &in;
  p.out_events = &out;
  plugin->process(plugin, &p);
  return g_left[63];
}
/** `blocks` more with nothing in them. */
float wait(const clap_plugin_t* plugin, int blocks, Sent* sent = nullptr) {
  float level = 0.0f;
  for (int i = 0; i < blocks; ++i) level = give(plugin, {}, sent);
  return level;
}

void testVoicesAndHost(const clap_plugin_factory_t* factory) {
  char line[200];
  auto make = [&](int release, ProbeVoices::Mode mode = ProbeVoices::Mode::Poly) {
    g_release = release;
    g_mode = mode;
    const clap_plugin_t* p =
        factory->create_plugin(factory, &kHost, factory->get_plugin_descriptor(factory, 0)->id);
    p->init(p);
    p->activate(p, 48000.0, 1, 64);
    p->start_processing(p);
    return p;
  };
  auto drop = [](const clap_plugin_t* p) {
    p->stop_processing(p);
    p->deactivate(p);
    p->destroy(p);
  };
  g_playVoices = true;

  // A choke of one note was a note-off: an open hi-hat rang on through its
  // release, or for as long as the pedal was down.
  {
    const clap_plugin_t* p = make(48000);
    give(p, {on(0, 1, 46), on(0, 2, 36)});
    give(p, {choke(0, 1, 46)});
    const float held = wait(p, 3);
    give(p, {off(0, 2, 36)}); // into its release...
    const float tail = wait(p, 3);
    give(p, {choke(0, 2, 36)});
    const float cut = wait(p, 3);
    std::snprintf(line, sizeof(line),
                  "a choke of one note cuts it, and only it, held or in its release (%.2f, %.2f, %.2f)", held, tail, cut);
    check(held == 0.25f && tail == 0.25f && cut == 0.0f, line);

    give(p, {damper(0, 127), on(0, 3, 46)});
    give(p, {off(0, 3, 46)});
    const float pedalled = wait(p, 3);
    give(p, {choke(0, 3, 46), on(0, 4, 46)}); // and the pad that did it, at once
    const float struck = wait(p, 3);
    give(p, {off(0, 4, 46)});
    give(p, {choke(0, 4, 46)});
    const float after = wait(p, 3);
    std::snprintf(line, sizeof(line),
                  "...whatever the pedal holds, and not a note started on the key at that frame (%.2f, %.2f, %.2f)",
                  pedalled, struck, after);
    check(pedalled == 0.25f && struck == 0.25f && after == 0.0f, line);
    drop(p);
  }
  {
    const clap_plugin_t* p = make(48000, ProbeVoices::Mode::Mono);
    Sent sent;
    give(p, {on(0, 1, 60)});
    give(p, {on(0, 2, 64)});
    give(p, {choke(0, 2, 64)}, &sent);
    const float back = wait(p, 3, &sent);
    const int first = sent.ends(64);
    give(p, {choke(0, 1, 60)}, &sent);
    const float cut = wait(p, 3, &sent);
    std::snprintf(line, sizeof(line), "...and in mono the line goes back to the key still down (%.2f), then stops (%.2f)",
                  back, cut);
    check(back == 0.25f && first == 1 && sent.ends(60) == 1 && cut == 0.0f, line);
    drop(p);
  }

  // A modulator taken off while no block runs. Its 0 was thrown away with
  // what waited for a block, and every later note kept the old offset.
  {
    const clap_plugin_t* p = make(0);
    // One never modulated is not queued: the zeros of a big table would leave
    // the block no room for what the host sends in it.
    give(p, {on(0, 9, 60)});
    check(g_modsHanded == 0, "a parameter no host has modulated is not queued for the voices");
    give(p, {off(0, 9, 60)});
    give(p, {modulation(0.5), on(0, 1, 60)});
    const float with = wait(p, 1);
    p->stop_processing(p);
    p->deactivate(p);
    give(p, {modulation(0.0)}, nullptr, true);
    p->activate(p, 48000.0, 1, 64);
    p->start_processing(p);
    const float activated = give(p, {on(0, 2, 60)});
    give(p, {modulation(0.5)});
    give(p, {modulation(0.0)}, nullptr, true);
    p->reset(p);
    const float reset = give(p, {on(0, 3, 60)});
    std::snprintf(line, sizeof(line),
                  "modulation set back to 0 before an activate or a reset is gone after it (%.2f, then %.2f and %.2f)",
                  with, activated, reset);
    check(with == 0.75f && activated == 0.25f && reset == 0.25f, line);
    drop(p);
  }

  // Every note that starts ends, and the host is told: also when the voice
  // falls silent and is given the next note at the same frame.
  {
    const clap_plugin_t* p = make(0);
    Sent sent;
    give(p, {on(0, 1, 60)}, &sent);
    for (int i = 2; i <= 6; ++i) give(p, {off(0, i - 1, (int16_t) (58 + i)), on(0, i, (int16_t) (59 + i))}, &sent);
    give(p, {any(note(CLAP_EVENT_NOTE_CHOKE, 0, -1, -1, -1)), on(0, 7, 72)}, &sent);
    int once = 0;
    for (int key = 60; key < 66; ++key) once += sent.ends(key) == 1 ? 1 : 0;
    std::snprintf(line, sizeof(line), "NOTE_END is sent for each of six notes played back to back (%d)", once);
    check(once == 6 && sent.endedKeys.size() == 6, line);
    drop(p);
  }

  // A host that names no notes knows them by their key, so the end of an old
  // one must not be sent once its key is struck again. The second half is the
  // sequence clap/events.h gives.
  {
    const clap_plugin_t* p = make(100);
    Sent sent;
    give(p, {on(0, -1, 64)}, &sent);
    give(p, {off(0, -1, 64), on(10, -1, 64)}, &sent);
    const float level = wait(p, 4, &sent);
    const int early = sent.ends(64);
    give(p, {off(0, -1, 64)}, &sent);
    wait(p, 4, &sent);
    std::snprintf(line, sizeof(line), "an unnamed note struck again over its release is not ended while it plays (%d), and once after (%d)",
                  early, sent.ends(64));
    check(level == 0.25f && early == 0 && sent.ends(64) == 1, line);
    drop(p);

    p = make(5);
    Sent block;
    give(p, {on(0, -1, 16), on(0, -1, 64), off(10, -1, 16), off(10, -1, 64), on(40, -1, 64)}, &block);
    std::snprintf(line, sizeof(line), "...nor when all of it is in one block: NOTE_END for key 16 (%d) and not 64 (%d)",
                  block.ends(16), block.ends(64));
    check(block.ends(16) == 1 && block.ends(64) == 0, line);
    drop(p);

    // The same for an id used again once its note was let go: at the frame of
    // the note-off, within a block, and after a reset.
    for (const ProbeVoices::Mode mode : {ProbeVoices::Mode::Poly, ProbeVoices::Mode::Mono}) {
      for (const int release : {0, 100}) {
        p = make(release, mode);
        Sent named;
        give(p, {on(0, 7, 60)}, &named);
        give(p, {off(0, 7, 60), on(0, 7, 60)}, &named);
        give(p, {off(10, 7, 60), on(30, 7, 60)}, &named);
        wait(p, 3, &named);
        p->reset(p);
        give(p, {on(0, 7, 60)}, &named);
        const float again = wait(p, 3, &named);
        const int during = named.ends(60);
        give(p, {any(note(CLAP_EVENT_NOTE_OFF, 0, 7, -1, -1))}, &named);
        wait(p, 3, &named);
        std::snprintf(line, sizeof(line),
                      "...nor one whose id the host uses again, mode %d, release %d (%d), and once after (%d)", (int) mode,
                      release, during, named.ends(60));
        check(again == 0.25f && during == 0 && named.ends(60) == 1, line);
        drop(p);
      }
    }
  }
  g_playVoices = false;

  // A pad under a long run of short notes, for a DSP that reports no ends:
  // the slot its id was kept in went to a later note, and the note-off that
  // names it by the id alone was dropped.
  {
    const clap_plugin_t* p = make(0);
    give(p, {on(0, 1000, 36)});
    for (int i = 0; i < 100; ++i) {
      give(p, {on(0, i, 72)});
      give(p, {any(note(CLAP_EVENT_NOTE_OFF, 0, i, -1, -1))});
    }
    g_received.clear();
    give(p, {any(note(CLAP_EVENT_NOTE_OFF, 0, 1000, -1, -1))});
    check(has(0x80, 36), "a pad held under a hundred short notes is still ended by its id alone");
    drop(p);
  }

  // SysEx passed on and SysEx added after it, earlier in the block.
  {
    const clap_plugin_t* p = make(0);
    static const uint8_t dump[4] = {0xF0, 0x7D, 2, 0xF7};
    AnyEvent e;
    std::memset(&e, 0, sizeof(e));
    e.sysex.header = {sizeof(clap_event_midi_sysex_t), 40, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI_SYSEX, 0};
    e.sysex.buffer = dump;
    e.sysex.size = sizeof(dump);
    Sent sent;
    g_sendSysex = true;
    give(p, {e}, &sent);
    g_sendSysex = false;
    check(sent.times == std::vector<uint32_t>{3, 20, 40}, "a DSP's SysEx reaches the host in time order, whatever order it was added in");
    drop(p);
  }
}
} // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── CLAP note-off and choke addressing ──\n");
  g_received.reserve(256);
  clap_entry.init("");
  const auto* factory =
      static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const clap_plugin_t* plugin =
      factory->create_plugin(factory, &kHost, factory->get_plugin_descriptor(factory, 0)->id);
  check(plugin && plugin->init(plugin) && plugin->activate(plugin, 48000.0, 1, 64) &&
            plugin->start_processing(plugin),
        "the probe instrument activates");
  if (!plugin) return 1;
  // No dry ring for an instrument: its bypass fades to silence and never
  // reads one, and one sized like an effect's was kept for nothing.
  check(sonore::clapwrap::self(plugin)->bypass.ring[0].capacity() == 0,
        "an instrument is given no bypass ring");

  // Two notes on two channels, as an MPE controller plays them.
  g_events = {note(CLAP_EVENT_NOTE_ON, 0, 7, 3, 60), note(CLAP_EVENT_NOTE_ON, 0, 8, 5, 64)};
  runBlock(plugin);

  // A note-off for key 60 on ANY channel.
  g_events = {note(CLAP_EVENT_NOTE_OFF, 0, -1, -1, 60)};
  runBlock(plugin);
  check(has(0x83, 60), "a wildcard-channel note-off releases the note on the channel it plays on");

  // A choke for ONE voice, named by its note_id, key and channel left open.
  g_events = {note(CLAP_EVENT_NOTE_CHOKE, 0, 8, -1, -1)};
  runBlock(plugin);
  check(has(0x85, 64), "a choke naming a note_id ends that note");
  bool silencedAll = false;
  for (const Received& r : g_received)
    if ((r.status & 0xF0) == 0xB0 && (r.data1 == 120 || r.data1 == 123)) silencedAll = true;
  check(!silencedAll, "...and only that note, not the whole chord");

  // Every note on every channel.
  g_events = {note(CLAP_EVENT_NOTE_OFF, 0, -1, -1, -1)};
  runBlock(plugin);
  check(has(0xB3, 123) && has(0xB5, 123), "a note-off with every field open reaches every channel");

  // A tuning expression for note 9 (key 67 on channel 2), named by its id
  // alone; and one for an id nobody played.
  {
    g_events = {note(CLAP_EVENT_NOTE_ON, 0, 9, 2, 67)};
    runBlock(plugin);
    g_events.clear();
    std::vector<clap_event_note_expression_t> expressions(2);
    for (size_t k = 0; k < expressions.size(); ++k) {
      clap_event_note_expression_t& x = expressions[k];
      x.header.size = sizeof(x);
      x.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
      x.header.type = CLAP_EVENT_NOTE_EXPRESSION;
      x.expression_id = CLAP_NOTE_EXPRESSION_TUNING;
      x.note_id = k == 0 ? 9 : 4242;
      x.port_index = -1;
      x.channel = -1;
      x.key = -1;
      x.value = 0.5;
    }
    struct ExpressionList {
      static uint32_t size(const clap_input_events_t* l) {
        return (uint32_t) static_cast<std::vector<clap_event_note_expression_t>*>(l->ctx)->size();
      }
      static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t i) {
        return &(*static_cast<std::vector<clap_event_note_expression_t>*>(l->ctx))[i].header;
      }
    };
    const clap_input_events_t list = {&expressions, ExpressionList::size, ExpressionList::get};
    float* out[2] = {g_left, g_right};
    clap_audio_buffer_t outBuf{};
    outBuf.data32 = out;
    outBuf.channel_count = 2;
    clap_process_t p{};
    p.frames_count = 64;
    p.steady_time = -1;
    p.audio_outputs = &outBuf;
    p.audio_outputs_count = 1;
    p.in_events = &list;
    p.out_events = &kOut;
    g_expressions.clear();
    plugin->process(plugin, &p);
    char line[160];
    std::snprintf(line, sizeof(line),
                  "a note expression named by note_id alone reaches that note (%zu, key %d, channel %d)",
                  g_expressions.size(), g_expressions.empty() ? -9 : g_expressions[0].key,
                  g_expressions.empty() ? -9 : g_expressions[0].channel);
    check(g_expressions.size() == 1 && g_expressions[0].key == 67 && g_expressions[0].channel == 2,
          line);

    // Per-note pressure, which a host speaking CLAP's own dialect -- the one
    // this plugin prefers -- sends as a pressure expression: by note_id, and
    // by key and channel. MIDI has a message for it, poly aftertouch, and the
    // VST3 build hands its poly pressure over in both forms; here only a DSP
    // that declared MPE heard anything, and only as the expression, so a DSP
    // reading aftertouch from its MIDI heard none in this format alone.
    for (size_t k = 0; k < expressions.size(); ++k) {
      clap_event_note_expression_t& x = expressions[k];
      x.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
      x.header.time = k == 0 ? 5 : 9;
      x.note_id = k == 0 ? 9 : -1;
      x.channel = k == 0 ? -1 : 2;
      x.key = k == 0 ? -1 : 67;
      x.value = k == 0 ? 0.5 : 1.0;
    }
    g_received.clear();
    g_expressions.clear();
    g_offset = 0;
    plugin->process(plugin, &p);
    int at = -1000, value = -1, at2 = -1000, value2 = -1;
    for (const Received& r : g_received)
      if (r.status == 0xA2 && r.data1 == 67) {
        if (at == -1000) at = r.at, value = r.data2;
        else at2 = r.at, value2 = r.data2;
      }
    std::snprintf(line, sizeof(line),
                  "a pressure expression reaches the DSP as poly aftertouch too (%d@%d, %d@%d), and as "
                  "the expression (%zu)",
                  value, at, value2, at2, g_expressions.size());
    check(at == 5 && value == 64 && at2 == 9 && value2 == 127 && g_expressions.size() == 2, line);

    // Let go, and the key struck again: what the host still sends for the
    // old note is not the new one's, and MIDI's aftertouch has only the key.
    g_events = {note(CLAP_EVENT_NOTE_OFF, 0, 9, 2, 67)};
    runBlock(plugin);
    const auto pressures = [&] {
      g_received.clear();
      g_expressions.clear();
      g_offset = 0;
      plugin->process(plugin, &p);
      int n = 0;
      for (const Received& r : g_received) n += r.status == 0xA2 && r.data1 == 67;
      return n;
    };
    expressions.resize(1); // the one by note_id 9
    const int inRelease = pressures();
    g_events = {note(CLAP_EVENT_NOTE_ON, 0, 10, 2, 67)};
    runBlock(plugin);
    const int struckAgain = pressures();
    const bool named = g_expressions.size() == 1;
    // Nor once the old note has ended too and its id is nobody's.
    for (auto& slot : sonore::clapwrap::self(plugin)->noteIds)
      if (slot.id == 9) slot.id = -1;
    expressions[0].key = 67;
    expressions[0].channel = 2;
    const int ended = pressures();
    expressions[0].note_id = 10;
    const int its = pressures();
    std::snprintf(line, sizeof(line),
                  "a released note's pressure is no aftertouch for the note that has its key now (%d before it, %d, %d after it, its own %d)",
                  inRelease, struckAgain, ended, its);
    check(inRelease == 1 && struckAgain == 0 && ended == 0 && named && its == 1, line);
    g_events = {note(CLAP_EVENT_NOTE_OFF, 0, 10, 2, 67)};
    runBlock(plugin);
    g_events = {note(CLAP_EVENT_NOTE_OFF, 0, 9, 2, 67)};
    runBlock(plugin);
  }

  // Note-offs timed at the end of a 64-frame block, and past anything an int
  // holds.
  g_events = {note(CLAP_EVENT_NOTE_ON, 0, -1, 0, 60), note(CLAP_EVENT_NOTE_OFF, 64, -1, 0, 60),
              note(CLAP_EVENT_NOTE_OFF, 0x80000000u, -1, 0, 61)};
  runBlock(plugin);
  {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "note-offs timed at the block's end and at 2^31 land on its last frame (%d, %d)",
                  receivedAt(0x80, 60), receivedAt(0x80, 61));
    check(receivedAt(0x80, 60) == 63 && receivedAt(0x80, 61) == 63, line);
  }

  // A note-off in a zero-length call.
  g_events = {note(CLAP_EVENT_NOTE_ON, 0, -1, 0, 62)};
  runBlock(plugin);
  g_events = {note(CLAP_EVENT_NOTE_OFF, 0, -1, 0, 62)};
  runBlock(plugin, 0);
  g_events.clear();
  runBlock(plugin);
  check(has(0x80, 62), "a note-off sent in a zero-length process() call reaches the next block");

  // The editor's keyboard, drained by flush rather than by process().
  {
    const auto* params =
        static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    auto* inst = static_cast<sonore::clapwrap::Instance*>(plugin->plugin_data);
    sonore::UiEventQueue::Event on{};
    on.kind = sonore::UiEventQueue::Event::Kind::NoteOn;
    on.index = 63;
    on.value = 100.0f;
    inst->uiEvents.push(on);
    params->flush(plugin, &kIn, &kOut);
    runBlock(plugin);
    const bool played = has(0x90, 63);
    sonore::UiEventQueue::Event off{};
    off.kind = sonore::UiEventQueue::Event::Kind::NoteOff;
    off.index = 63;
    inst->uiEvents.push(off);
    params->flush(plugin, &kIn, &kOut);
    runBlock(plugin);
    check(played && has(0x80, 63), "the editor's keyboard drained by params.flush() plays in the next block");

    // A key held while a knob is dragged on a host that is not draining --
    // a track whose processing the host suspended: the knob's edits fill the
    // ring, and the release must still get in, or the note sounds for ever
    // once the host drains.
    on.index = 64;
    inst->uiEvents.push(on);
    sonore::UiEventQueue::Event edit{};
    edit.kind = sonore::UiEventQueue::Event::Kind::ParamSet;
    for (int i = 0; i < 400; ++i) {
      edit.value = (float) (i % 2);
      inst->uiEvents.push(edit);
    }
    off.index = 64;
    const bool released = inst->uiEvents.push(off);
    params->flush(plugin, &kIn, &kOut);
    runBlock(plugin);
    check(released && has(0x90, 64) && has(0x80, 64),
          "a note-off still gets in after knob edits filled the editor's queue");
    // The same for a gesture's end, which a host otherwise keeps open.
    sonore::UiEventQueue queue;
    sonore::UiEventQueue::Event begin{}, end{};
    begin.kind = sonore::UiEventQueue::Event::Kind::GestureBegin;
    end.kind = sonore::UiEventQueue::Event::Kind::GestureEnd;
    queue.push(begin);
    for (int i = 0; i < 400; ++i) queue.push(edit);
    check(queue.push(end), "and so does a gesture's end");

    // The drag itself, longer than the ring: it stopped taking edits at 191,
    // and the drain then set the parameter back to the last one it had.
    sonore::UiEventQueue drag;
    for (int i = 1; i <= 1000; ++i) {
      edit.value = (float) i;
      drag.push(edit);
    }
    sonore::UiEventQueue::Event taken{};
    float last = 0.0f;
    while (drag.pop(&taken)) last = taken.value;
    check(last == 1000.0f, "a drag longer than the queue ends where the user left the knob");
  }

  // Four output channels for a stereo instrument: the two it does not write
  // are silence, not what the host's buffer held.
  {
    float c2[64], c3[64];
    for (int i = 0; i < 64; ++i) c2[i] = c3[i] = -1.0f;
    float* out[4] = {g_left, g_right, c2, c3};
    clap_audio_buffer_t outBuf{};
    outBuf.data32 = out;
    outBuf.channel_count = 4;
    clap_process_t p{};
    p.frames_count = 64;
    p.steady_time = -1;
    p.audio_outputs = &outBuf;
    p.audio_outputs_count = 1;
    g_events.clear();
    p.in_events = &kIn;
    p.out_events = &kOut;
    plugin->process(plugin, &p);
    bool silent = true;
    for (int i = 0; i < 64; ++i) silent = silent && c2[i] == 0.0f && c3[i] == 0.0f;
    char line[120];
    std::snprintf(line, sizeof(line), "the two channels past a stereo DSP are silence (%.0f, %.0f)", c2[0], c3[0]);
    check(silent, line);
  }

  // A host's reset() is on the audio thread, so it calls the DSP's reset()
  // rather than prepare(), which is where a DSP allocates.
  {
    const int prepares = g_prepares, resets = g_resets;
    plugin->reset(plugin);
    char line[160];
    std::snprintf(line, sizeof(line), "reset() calls the DSP's reset(), not prepare() (%d reset, %d prepare)",
                  g_resets - resets, g_prepares - prepares);
    check(g_resets - resets == 1 && g_prepares == prepares, line);
  }

  // A CLAP host's loop reaches the DSP: it was read as "looping" with no ends.
  {
    clap_event_transport_t tr{};
    tr.header.size = sizeof(tr);
    tr.header.type = CLAP_EVENT_TRANSPORT;
    tr.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    tr.flags = CLAP_TRANSPORT_IS_PLAYING | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_IS_LOOP_ACTIVE |
               CLAP_TRANSPORT_HAS_TEMPO;
    tr.tempo = 120.0;
    tr.song_pos_beats = 10 * CLAP_BEATTIME_FACTOR;
    tr.loop_start_beats = 8 * CLAP_BEATTIME_FACTOR;
    tr.loop_end_beats = 16 * CLAP_BEATTIME_FACTOR;
    float* out[2] = {g_left, g_right};
    clap_audio_buffer_t outBuf{};
    outBuf.data32 = out;
    outBuf.channel_count = 2;
    clap_process_t p{};
    p.frames_count = 64;
    p.steady_time = -1;
    p.audio_outputs = &outBuf;
    p.audio_outputs_count = 1;
    p.transport = &tr;
    g_events.clear();
    p.in_events = &kIn;
    p.out_events = &kOut;
    plugin->process(plugin, &p);
    char line[160];
    std::snprintf(line, sizeof(line), "a CLAP host's loop reaches the DSP (%.1f to %.1f)", g_transport.loopStartBeats,
                  g_transport.loopEndBeats);
    check(g_transport.isLooping && g_transport.hasLoop && g_transport.loopStartBeats == 8.0 &&
              g_transport.loopEndBeats == 16.0,
          line);
  }

  // 200 frames after activating for at most 64.
  g_events = {note(CLAP_EVENT_NOTE_ON, 10, -1, 0, 70), note(CLAP_EVENT_NOTE_OFF, 130, -1, 0, 70),
              note(CLAP_EVENT_NOTE_ON, 199, -1, 0, 71)};
  runBlock(plugin, 200);
  {
    size_t longest = 0, total = 0;
    for (size_t n : g_blockSizes) {
      longest = n > longest ? n : longest;
      total += n;
    }
    bool inPlace = true;
    for (int i = 1; i < 200; ++i) inPlace = inPlace && g_left[i] == g_left[i - 1] + 1.0f;
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a 200-frame block reaches a DSP activated for 64 as %zu blocks, the longest %zu",
                  g_blockSizes.size(), longest);
    check(longest <= 64 && total == 200, line);
    check(inPlace, "...each written where it belongs in the host's buffer");
    std::snprintf(line, sizeof(line), "...and every event at its own time in it (%d, %d, %d)",
                  receivedAt(0x90, 70), receivedAt(0x80, 70), receivedAt(0x90, 71));
    check(receivedAt(0x90, 70) == 10 && receivedAt(0x80, 70) == 130 && receivedAt(0x90, 71) == 199,
          line);
  }

  // The decoder's keys and pedals go with a reset, by the DSP's own reset()
  // or by its prepare(): a wheel moved afterwards bends no note from before.
  // The wheel itself is kept, for the note played next.
  for (const bool activate : {false, true}) {
    auto bend = [](int value) {
      AnyEvent e = damper(0, 0);
      e.midi.data[0] = 0xE0;
      e.midi.data[1] = (uint8_t) (value & 0x7F);
      e.midi.data[2] = (uint8_t) (value >> 7);
      return e;
    };
    give(plugin, {damper(0, 127), on(0, -1, 50), off(1, -1, 50), on(2, -1, 52)});
    g_expressions.clear();
    give(plugin, {bend(12288)});
    const size_t before = g_expressions.size();
    if (activate) {
      plugin->stop_processing(plugin);
      plugin->deactivate(plugin);
      plugin->activate(plugin, 48000.0, 1, 64);
      plugin->start_processing(plugin);
    } else {
      plugin->reset(plugin);
    }
    g_expressions.clear();
    give(plugin, {bend(10240)});
    const size_t after = g_expressions.size();
    give(plugin, {on(0, -1, 53), off(1, -1, 53)});
    const bool bent = g_expressions.size() == 1 && g_expressions[0].key == 53 && g_expressions[0].value == 0.5f;
    g_expressions.clear();
    give(plugin, {bend(8192)});
    char line[200];
    std::snprintf(line, sizeof(line),
                  "%s: the wheel bends no note from before it, and no pedal is down (%zu notes before, %zu and %zu after)",
                  activate ? "activated again" : "reset", before, after, g_expressions.size());
    check(before >= 2 && after == 0 && bent && g_expressions.empty(), line);
  }

  check(g_undeclaredKey == 0, "a DSP that declares no key input sees one with no channels, not two of nothing");
  plugin->stop_processing(plugin);
  plugin->deactivate(plugin);
  plugin->destroy(plugin);
  testVoicesAndHost(factory);
  clap_entry.deinit();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE CLAP NOTES PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
