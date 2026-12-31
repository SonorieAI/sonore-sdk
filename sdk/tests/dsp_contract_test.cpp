// SPDX-License-Identifier: Apache-2.0
// What a DSP asks of the wrapper round it, and whether it gets it: an instance
// at the address its members need, its settings in prepare(), and a tail as
// long as it says.
//
// malloc() promises sixteen bytes. A DSP with an alignas(64) member was
// wherever that fell -- right by luck three times in four at best -- and the
// first aligned load from it ended the host.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(disable : 4324) // padded for its alignment, which is the point
#endif

static int g_made = 0, g_misplaced = 0;

struct SonoreDsp {
  alignas(64) float lanes[16] = {}; // as somebody with AVX-512 would have it
  SonoreDsp() {
    ++g_made;
    // Through a volatile, or the compiler answers from the type.
    const volatile uintptr_t at = (uintptr_t) (void*) this;
    if (at % 64 != 0) ++g_misplaced;
  }
  int prepares = 0, lookahead = -1;
  /** Works its look-ahead out here alone, so the latency is what prepare() was
   *  handed and nothing else. */
  void prepare(const sonore::ProcessSpec& spec) {
    ++prepares;
    lookahead = spec.params ? (int) spec.params[1] : -1;
  }
  int latencySamples() const { return lookahead; }
  uint32_t tailSamples() const { return 0xFFFFFFFFu; } // it never ends
  void process(sonore::ProcessContext& ctx, const float*) { ctx.main.clear(); }
};

#define SONORE_NUM_PARAMS 2
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
    {"lookahead", "Look-ahead", "samples", 0.0f, 500.0f, 96.0f, 0},
};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.alignment";
  d.name = "Alignment";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#define SONORE_BUILD_LV2
#include <sonore/lv2_wrapper.h>
#if defined(__APPLE__)
#define SONORE_BUILD_AU
#include <sonore/au_wrapper.h>
#endif

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}
static void checkPlaced(const char* what) {
  const bool ok = g_made > 0 && g_misplaced == 0;
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s (%d of %d misplaced)\n", ok ? "ok  " : "FAIL", what, g_misplaced, g_made);
  g_made = g_misplaced = 0;
}

/** A session as it is in memory, for the VST3 state calls. */
struct Session {
  Steinberg_IBStreamVtbl* lpVtbl = nullptr;
  std::vector<uint8_t> bytes;
  size_t at = 0;
};

// A host loads the session, activates the plugin and asks for its latency. One
// that follows a control was still the default's: prepare() was told the rate
// and the block and nothing of the settings.
static void testSettings() {
  std::printf("-- and is told its settings before a host asks what follows from them --\n");
  {
    static int restarts = 0;
    static uint32_t told = 0;
    static const clap_host_latency_t latency = {
        [](const clap_host_t*) { ++told; }};
    clap_host_t host{};
    host.clap_version = CLAP_VERSION;
    host.name = "test";
    host.get_extension = [](const clap_host_t*, const char* id) -> const void* {
      return std::strcmp(id, CLAP_EXT_LATENCY) == 0 ? &latency : nullptr;
    };
    host.request_restart = [](const clap_host_t*) { ++restarts; };
    host.request_process = host.request_callback = [](const clap_host_t*) {};
    static std::vector<uint8_t> session;
    static size_t at = 0;
    const clap_ostream_t out = {nullptr, [](const clap_ostream_t*, const void* p, uint64_t n) -> int64_t {
                                  session.insert(session.end(), (const uint8_t*) p, (const uint8_t*) p + n);
                                  return (int64_t) n;
                                }};
    const clap_istream_t in = {nullptr, [](const clap_istream_t*, void* p, uint64_t n) -> int64_t {
                                 const size_t left = session.size() - at, take = n < left ? (size_t) n : left;
                                 std::memcpy(p, session.data() + at, take);
                                 at += take;
                                 return (int64_t) take;
                               }};
    using sonore::clapwrap::self;
    const clap_plugin_t* first = sonore::clapwrap::factoryCreate(nullptr, &host, kDesc.id);
    first->init(first);
    const auto* state = (const clap_plugin_state_t*) first->get_extension(first, CLAP_EXT_STATE);
    self(first)->params[1] = 240.0f;
    state->save(first, &out);
    first->destroy(first);

    const clap_plugin_t* p = sonore::clapwrap::factoryCreate(nullptr, &host, kDesc.id);
    p->init(p);
    const auto* ask = (const clap_plugin_latency_t*) p->get_extension(p, CLAP_EXT_LATENCY);
    const bool loaded = state->load(p, &in);
    p->activate(p, 48000.0, 1, 64);
    check(loaded && ask->get(p) == 240 && told == 1, "CLAP: a session's look-ahead is the latency it activates with");
    float memory[2][64] = {};
    float* channels[2] = {memory[0], memory[1]};
    clap_audio_buffer_t main{};
    main.data32 = channels;
    main.channel_count = 2;
    static const clap_input_events_t none = {
        nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
        [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; }};
    static const clap_output_events_t sink = {
        nullptr, [](const clap_output_events_t*, const clap_event_header_t*) { return true; }};
    clap_process_t block{};
    block.frames_count = 64;
    block.audio_inputs = block.audio_outputs = &main;
    block.audio_inputs_count = block.audio_outputs_count = 1;
    block.in_events = &none;
    block.out_events = &sink;
    p->process(p, &block);
    check(restarts == 0, "...and playing asks for no restart");
    // Set since the last block: the copy that block ran with is not it.
    p->deactivate(p);
    self(p)->params[1] = 33.0f;
    p->activate(p, 48000.0, 1, 64);
    check(ask->get(p) == 33, "...one set while it was inactive, the next time it is activated");
    self(p)->params[1] = 44.0f;
    p->reset(p);
    check(self(p)->dsp.lookahead == 44, "...and a reset that prepares again hands over what is set by then");
    p->destroy(p);
  }
  {
    static Steinberg_IBStreamVtbl stream{};
    stream.queryInterface = [](void*, const Steinberg_TUID, void** o) -> Steinberg_tresult {
      *o = nullptr;
      return Steinberg_kNoInterface;
    };
    stream.addRef = stream.release = [](void*) -> Steinberg_uint32 { return 1; };
    stream.read = [](void* s, void* p, Steinberg_int32 n, Steinberg_int32* got) -> Steinberg_tresult {
      auto* session = (Session*) s;
      const size_t left = session->bytes.size() - session->at, take = (size_t) n < left ? (size_t) n : left;
      std::memcpy(p, session->bytes.data() + session->at, take);
      session->at += take;
      if (got) *got = (Steinberg_int32) take;
      return Steinberg_kResultOk;
    };
    stream.write = [](void* s, void* p, Steinberg_int32 n, Steinberg_int32* put) -> Steinberg_tresult {
      auto* session = (Session*) s;
      session->bytes.insert(session->bytes.end(), (const uint8_t*) p, (const uint8_t*) p + n);
      if (put) *put = n;
      return Steinberg_kResultOk;
    };
    stream.seek = [](void* s, Steinberg_int64 to, Steinberg_int32, Steinberg_int64* now) -> Steinberg_tresult {
      ((Session*) s)->at = (size_t) to;
      if (now) *now = to;
      return Steinberg_kResultOk;
    };
    stream.tell = [](void* s, Steinberg_int64* now) -> Steinberg_tresult {
      *now = (Steinberg_int64) ((Session*) s)->at;
      return Steinberg_kResultOk;
    };
    Session session;
    session.lpVtbl = &stream;
    Steinberg_IPluginFactory* factory = GetPluginFactory();
    Steinberg_PClassInfo info{};
    factory->lpVtbl->getClassInfo(factory, 0, &info);
    const auto make = [&]() {
      Steinberg_Vst_IComponent* c = nullptr;
      factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                      (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &c);
      return c;
    };
    Steinberg_Vst_IComponent* saved = make();
    sonore::vst3::ownerOfComponent(saved)->shared.params[1] = 240.0f;
    saved->lpVtbl->getState(saved, (Steinberg_IBStream*) &session);
    saved->lpVtbl->release(saved);

    Steinberg_Vst_IComponent* component = make();
    Steinberg_Vst_IAudioProcessor* processor = nullptr;
    component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid, (void**) &processor);
    component->lpVtbl->setState(component, (Steinberg_IBStream*) &session);
    Steinberg_Vst_ProcessSetup setup{};
    setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
    setup.maxSamplesPerBlock = 64;
    setup.sampleRate = 48000.0;
    processor->lpVtbl->setupProcessing(processor, &setup);
    component->lpVtbl->setActive(component, 1);
    check(processor->lpVtbl->getLatencySamples(processor) == 240,
          "VST3: a session's look-ahead is the latency it activates with");
    component->lpVtbl->setActive(component, 0);
    sonore::vst3::ownerOfComponent(component)->shared.params[1] = 33.0f;
    component->lpVtbl->setActive(component, 1);
    check(processor->lpVtbl->getLatencySamples(processor) == 33,
          "...one set while it was inactive, the next time it is activated");
    component->lpVtbl->setActive(component, 0);
    processor->lpVtbl->release(processor);
    component->lpVtbl->release(component);
  }
  {
    // LV2 reads a control in run() alone. A bounce begins there too, and
    // prepares the DSP again: with this run's values, not the last one's.
    namespace lv2 = sonore::lv2;
    LV2_URID_Map map{nullptr, [](LV2_URID_Map_Handle, const char*) -> LV2_URID { return 1; }};
    const LV2_Feature feature{LV2_URID__map, &map};
    const LV2_Feature* const features[] = {&feature, nullptr};
    const LV2_Descriptor* d = lv2_descriptor(0);
    LV2_Handle h = d->instantiate(d, 48000.0, "", features);
    static float audio[2][64], lookahead = 240.0f, freeWheel = 0.0f, latency = 0.0f;
    for (int c = 0; c < 2; ++c) {
      d->connect_port(h, (uint32_t) (lv2::portAudioInL() + c), audio[c]);
      d->connect_port(h, (uint32_t) (lv2::portAudioOutL() + c), audio[c]);
    }
    d->connect_port(h, 1, &lookahead);
    d->connect_port(h, (uint32_t) lv2::portFreeWheel(), &freeWheel);
    d->connect_port(h, (uint32_t) lv2::portLatency(), &latency);
    d->activate(h);
    const bool defaults = ((lv2::Plugin*) h)->shared.dsp.lookahead == 96;
    freeWheel = 1.0f;
    d->run(h, 64);
    check(defaults && latency == 240.0f, "LV2: a bounce that begins with a new look-ahead is prepared with it");
    d->deactivate(h);
    d->cleanup(h);
  }
}

int main() {
  std::printf("-- a DSP is aligned as it asked to be --\n");
  // Several at once, as a session has them: one is often right by luck.
  constexpr int kMany = 32;
  g_made = g_misplaced = 0;
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION;
    host.name = "test";
    host.get_extension = [](const clap_host_t*, const char*) -> const void* { return nullptr; };
    const clap_plugin_t* plugins[kMany];
    for (auto& p : plugins) p = sonore::clapwrap::factoryCreate(nullptr, &host, kDesc.id);
    for (auto* p : plugins) p->destroy(p);
    checkPlaced("CLAP");
  }
  {
    Steinberg_IPluginFactory* factory = GetPluginFactory();
    Steinberg_PClassInfo info{};
    factory->lpVtbl->getClassInfo(factory, 0, &info);
    Steinberg_Vst_IComponent* components[kMany] = {};
    for (auto& c : components)
      factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                      (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &c);
    for (auto* c : components)
      if (c) c->lpVtbl->release(c);
    checkPlaced("VST3");
  }
  {
    LV2_URID_Map map{nullptr, [](LV2_URID_Map_Handle, const char*) -> LV2_URID { return 1; }};
    const LV2_Feature feature{LV2_URID__map, &map};
    const LV2_Feature* const features[] = {&feature, nullptr};
    const LV2_Descriptor* d = lv2_descriptor(0);
    LV2_Handle handles[kMany];
    for (auto& h : handles) h = d->instantiate(d, 48000.0, "", features);
    for (auto h : handles)
      if (h) d->cleanup(h);
    checkPlaced("LV2");
  }
#if defined(__APPLE__)
  {
    AudioComponentPlugInInterface* units[kMany];
    for (auto& u : units) {
      u = SonoreAUFactory(nullptr);
      u->Open(u, nullptr);
    }
    for (auto* u : units) u->Close(u);
    checkPlaced("Audio Unit");
  }
#endif
  testSettings();
  std::printf("-- and has the tail it says --\n");
  {
    struct Drone { uint32_t tailSamples() const { return 0xFFFFFFFFu; } };
    struct Frozen { int tailSamples() const { return 0x7FFFFFFF; } };
    struct Long { int64_t tailSamples() const { return (int64_t) 1 << 40; } };
    struct Second { int tailSamples() const { return 48000; } };
    struct Wrong { int tailSamples() const { return -5; } };
    using sonore::clapwrap::dspTail;
    check(dspTail(Drone()) == 0x7FFFFFFFu && dspTail(Frozen()) == 0x7FFFFFFFu && dspTail(Long()) == 0x7FFFFFFFu,
          "one that never ends does not, in whatever type it is said");
    check(dspTail(Second()) == 48000u && dspTail(Wrong()) == 0u, "a second is a second, and less than none is none");

    Steinberg_IPluginFactory* factory = GetPluginFactory();
    Steinberg_PClassInfo info{};
    factory->lpVtbl->getClassInfo(factory, 0, &info);
    Steinberg_Vst_IComponent* component = nullptr;
    Steinberg_Vst_IAudioProcessor* processor = nullptr;
    factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                    (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &component);
    if (component)
      component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid, (void**) &processor);
    check(processor && processor->lpVtbl->getTailSamples(processor) == 0xFFFFFFFFu,
          "and a VST3 host hears its own word for it");
    if (processor) processor->lpVtbl->release(processor);
    if (component) component->lpVtbl->release(component);
  }
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
