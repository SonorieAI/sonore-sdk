// SPDX-License-Identifier: Apache-2.0
// A DSP that throws where a host has just called it: as it is made, made
// ready, saved, or handed a session.
//
// Hosts call a plugin through C functions. An exception that left one ended
// the host, and the song in it, over one instance there was no memory for or
// one session with a damaged size in it.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/state_bag.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

enum class At { Nowhere, Made, Prepared, Reset, Saved, Loaded, Asked };
static At g_throws = At::Nowhere;
static void maybeThrow(At here) {
  if (g_throws == here) throw std::bad_alloc();
}
static int g_blocks = 0;

/** Plays its gain, so a block it was not asked for is a silent one. */
struct SonoreDsp {
  std::vector<float> room;
  SonoreDsp() : room(16) { maybeThrow(At::Made); }
  void prepare(const sonore::ProcessSpec& spec) {
    room.clear();
    maybeThrow(At::Prepared);
    room.assign((size_t) spec.maximumBlockSize, 1.0f);
  }
  void reset() { maybeThrow(At::Reset); }
  int latencySamples() const {
    maybeThrow(At::Asked);
    return 0;
  }
  void saveState(sonore::StateBag& bag) const {
    bag.setInt("size", 16);
    maybeThrow(At::Saved);
  }
  void loadState(const sonore::StateBag&) { maybeThrow(At::Loaded); }
  void process(sonore::AudioBlock<float>& io, const float* p) {
    ++g_blocks;
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] = p[0] * room.at(i);
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"gain", "Gain", "", 0.0f, 1.0f, 0.75f, 0}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.throwing";
  d.name = "Throwing";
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

/** What `work` answers while the DSP throws at `where`. */
template <typename Work>
static auto throwing(At where, Work&& work) {
  g_throws = where;
  auto answer = work();
  g_throws = At::Nowhere;
  return answer;
}

constexpr uint32_t kFrames = 64;
struct Audio {
  float left[kFrames], right[kFrames];
  float* channels[2] = {left, right};
  void fill(float v) {
    std::fill(left, left + kFrames, v);
    std::fill(right, right + kFrames, v);
  }
  bool all(float v) const {
    return std::all_of(left, left + kFrames, [v](float x) { return x == v; }) &&
           std::all_of(right, right + kFrames, [v](float x) { return x == v; });
  }
};

static void testClap() {
  std::printf("-- CLAP --\n");
  clap_host_t host{};
  host.clap_version = CLAP_VERSION;
  host.name = "test";
  host.get_extension = [](const clap_host_t*, const char*) -> const void* { return nullptr; };
  host.request_restart = host.request_process = host.request_callback = [](const clap_host_t*) {};
  const auto make = [&] { return sonore::clapwrap::factoryCreate(nullptr, &host, kDesc.id); };
  check(throwing(At::Made, make) == nullptr, "one that throws as it is made is not made");
  const clap_plugin_t* p = make();
  if (!p || !p->init(p)) {
    check(false, "and the next one is");
    return;
  }

  Audio audio;
  clap_audio_buffer_t main{};
  main.data32 = audio.channels;
  main.channel_count = 2;
  static const clap_input_events_t none = {
      nullptr, [](const clap_input_events_t*) -> uint32_t { return 0; },
      [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; }};
  static const clap_output_events_t sink = {
      nullptr, [](const clap_output_events_t*, const clap_event_header_t*) { return true; }};
  const auto play = [&] {
    audio.fill(0.5f);
    clap_process_t block{};
    block.frames_count = kFrames;
    block.audio_inputs = block.audio_outputs = &main;
    block.audio_inputs_count = block.audio_outputs_count = 1;
    block.in_events = &none;
    block.out_events = &sink;
    p->process(p, &block);
  };
  const auto activate = [&] { return p->activate(p, 48000.0, 1, kFrames); };
  check(!throwing(At::Prepared, activate), "one whose prepare() throws is not activated");
  g_blocks = 0;
  play();
  check(g_blocks == 0 && audio.all(0.0f), "...and a host that plays it all the same hears silence");
  check(activate(), "...and can activate it again");
  play();
  check(audio.all(0.75f), "...and then hears it");
  throwing(At::Reset, [&] { return p->reset(p), true; });
  play();
  check(audio.all(0.0f), "one whose reset() throws is silent");
  p->deactivate(p);
  activate();
  play();
  check(audio.all(0.75f), "...until it is activated again");
  p->deactivate(p);
  const auto* latency = (const clap_plugin_latency_t*) p->get_extension(p, CLAP_EXT_LATENCY);
  check(throwing(At::Asked, [&] { return latency->get(p) == 0; }), "a latency that throws is none");

  struct Session {
    std::string bytes;
    size_t at = 0;
  } session;
  const clap_ostream_t out = {&session, [](const clap_ostream_t* s, const void* d, uint64_t n) -> int64_t {
                                ((Session*) s->ctx)->bytes.append((const char*) d, (size_t) n);
                                return (int64_t) n;
                              }};
  const clap_istream_t in = {&session, [](const clap_istream_t* s, void* d, uint64_t n) -> int64_t {
                               auto* from = (Session*) s->ctx;
                               const size_t left = from->bytes.size() - from->at;
                               const size_t take = n < left ? (size_t) n : left;
                               std::memcpy(d, from->bytes.data() + from->at, take);
                               from->at += take;
                               return (int64_t) take;
                             }};
  const auto* state = (const clap_plugin_state_t*) p->get_extension(p, CLAP_EXT_STATE);
  auto& gain = sonore::clapwrap::self(p)->params[0];
  gain = 0.25f;
  check(!throwing(At::Saved, [&] { return state->save(p, &out); }) && session.bytes.empty(),
        "one whose saveState() throws says it was not saved, and has written nothing");
  const bool saved = state->save(p, &out);
  gain = 0.5f;
  check(saved && !throwing(At::Loaded, [&] { return state->load(p, &in); }) && gain == 0.5f,
        "one whose loadState() throws says the session was not loaded, and keeps its settings");
  session.at = 0;
  check(state->load(p, &in) && gain == 0.25f, "...and loads the next");
  gain = 0.5f;
  const auto noMemory = [](void*, size_t) -> size_t { throw std::bad_alloc(); };
  check(!sonore::clapwrap::loadStateBody(sonore::clapwrap::self(p), noMemory) && gain == 0.5f,
        "a session there is no memory to read is not loaded either");
  p->destroy(p);
}

struct Stream {
  Steinberg_IBStreamVtbl* lpVtbl = nullptr;
  std::string bytes;
  size_t at = 0;
};

static void testVst3() {
  std::printf("-- VST3 --\n");
  static Steinberg_IBStreamVtbl calls{};
  calls.queryInterface = [](void*, const Steinberg_TUID, void** o) -> Steinberg_tresult {
    *o = nullptr;
    return Steinberg_kNoInterface;
  };
  calls.addRef = calls.release = [](void*) -> Steinberg_uint32 { return 1; };
  calls.read = [](void* s, void* p, Steinberg_int32 n, Steinberg_int32* got) -> Steinberg_tresult {
    auto* from = (Stream*) s;
    const size_t left = from->bytes.size() - from->at, take = (size_t) n < left ? (size_t) n : left;
    std::memcpy(p, from->bytes.data() + from->at, take);
    from->at += take;
    if (got) *got = (Steinberg_int32) take;
    return Steinberg_kResultOk;
  };
  calls.write = [](void* s, void* p, Steinberg_int32 n, Steinberg_int32* put) -> Steinberg_tresult {
    ((Stream*) s)->bytes.append((const char*) p, (size_t) n);
    if (put) *put = n;
    return Steinberg_kResultOk;
  };
  calls.seek = [](void* s, Steinberg_int64 to, Steinberg_int32, Steinberg_int64* now) -> Steinberg_tresult {
    ((Stream*) s)->at = (size_t) to;
    if (now) *now = to;
    return Steinberg_kResultOk;
  };
  calls.tell = [](void* s, Steinberg_int64* now) -> Steinberg_tresult {
    *now = (Steinberg_int64) ((Stream*) s)->at;
    return Steinberg_kResultOk;
  };

  Steinberg_IPluginFactory* factory = GetPluginFactory();
  Steinberg_PClassInfo info{};
  factory->lpVtbl->getClassInfo(factory, 0, &info);
  Steinberg_Vst_IComponent* component = nullptr;
  const auto make = [&] {
    return factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                           (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &component);
  };
  check(throwing(At::Made, make) != Steinberg_kResultOk && !component,
        "one that throws as it is made is not made");
  if (make() != Steinberg_kResultOk || !component) {
    check(false, "and the next one is");
    return;
  }
  Steinberg_Vst_IAudioProcessor* processor = nullptr;
  component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid, (void**) &processor);
  Steinberg_Vst_ProcessSetup setup{};
  setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  setup.maxSamplesPerBlock = (Steinberg_int32) kFrames;
  setup.sampleRate = 48000.0;
  processor->lpVtbl->setupProcessing(processor, &setup);
  Audio audio;
  const auto play = [&] {
    audio.fill(0.5f);
    Steinberg_Vst_AudioBusBuffers bus{};
    bus.numChannels = 2;
    bus.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = audio.channels;
    Steinberg_Vst_ProcessData data{};
    data.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
    data.numSamples = (Steinberg_int32) kFrames;
    data.numInputs = data.numOutputs = 1;
    data.inputs = data.outputs = &bus;
    processor->lpVtbl->process(processor, &data);
  };
  const auto activate = [&] { return component->lpVtbl->setActive(component, 1); };
  check(throwing(At::Prepared, activate) != Steinberg_kResultOk, "one whose prepare() throws is not activated");
  g_blocks = 0;
  play();
  check(g_blocks == 0 && audio.all(0.0f), "...and a host that plays it all the same hears silence");
  check(activate() == Steinberg_kResultOk, "...and can activate it again");
  play();
  check(audio.all(0.75f), "...and then hears it");
  component->lpVtbl->setActive(component, 0);
  check(throwing(At::Asked, [&] { return processor->lpVtbl->getLatencySamples(processor) == 0; }),
        "a latency that throws is none");

  Stream stream;
  stream.lpVtbl = &calls;
  auto& gain = sonore::vst3::ownerOfComponent(component)->shared.params[0];
  gain = 0.25f;
  const auto save = [&] { return component->lpVtbl->getState(component, (Steinberg_IBStream*) &stream); };
  const auto load = [&] { return component->lpVtbl->setState(component, (Steinberg_IBStream*) &stream); };
  check(throwing(At::Saved, save) != Steinberg_kResultOk, "one whose saveState() throws says it was not saved");
  stream.bytes.clear();
  const bool saved = save() == Steinberg_kResultOk;
  stream.at = 0;
  gain = 0.5f;
  check(saved && throwing(At::Loaded, load) != Steinberg_kResultOk && gain == 0.5f,
        "one whose loadState() throws says the session was not loaded, and keeps its settings");
  stream.at = 0;
  check(load() == Steinberg_kResultOk && gain == 0.25f, "...and loads the next");

  // A session there is no memory for: a host hands it to both, one after the other.
  Steinberg_Vst_IEditController* controller = nullptr;
  component->lpVtbl->queryInterface(component, Steinberg_Vst_IEditController_iid, (void**) &controller);
  const auto read = calls.read;
  calls.read = [](void*, void*, Steinberg_int32, Steinberg_int32*) -> Steinberg_tresult { throw std::bad_alloc(); };
  gain = 0.5f;
  const auto follow = [&] { return controller->lpVtbl->setComponentState(controller, (Steinberg_IBStream*) &stream); };
  check(load() != Steinberg_kResultOk && controller && follow() != Steinberg_kResultOk && gain == 0.5f,
        "one there is no memory for is refused, by the component and by the controller");
  calls.read = read;
  sonore::vst3::ownerOfComponent(component)->haveLastState = false; // the controller has not seen this one
  stream.at = 0;
  check(controller && follow() == Steinberg_kResultOk && gain == 0.25f, "...and the controller loads the next");
  if (controller) controller->lpVtbl->release(controller);
  processor->lpVtbl->release(processor);
  component->lpVtbl->release(component);
}

static void testLv2() {
  std::printf("-- LV2 --\n");
  namespace lv2 = sonore::lv2;
  static std::map<std::string, LV2_URID> uris;
  LV2_URID_Map map{nullptr, [](LV2_URID_Map_Handle, const char* uri) -> LV2_URID {
                     return uris.emplace(uri, (LV2_URID) uris.size() + 1).first->second;
                   }};
  const LV2_Feature feature{LV2_URID__map, &map};
  const LV2_Feature* const features[] = {&feature, nullptr};
  const LV2_Descriptor* d = lv2_descriptor(0);
  const auto make = [&] { return d->instantiate(d, 48000.0, "", features); };
  check(throwing(At::Made, make) == nullptr, "one that throws as it is made is not made");
  LV2_Handle h = make();
  if (!h) {
    check(false, "and the next one is");
    return;
  }
  Audio audio;
  float gain = 0.75f, freeWheel = 0.0f, enabled = 1.0f;
  for (int c = 0; c < 2; ++c) {
    d->connect_port(h, (uint32_t) (lv2::portAudioInL() + c), audio.channels[c]);
    d->connect_port(h, (uint32_t) (lv2::portAudioOutL() + c), audio.channels[c]);
  }
  d->connect_port(h, 0, &gain);
  d->connect_port(h, (uint32_t) lv2::portFreeWheel(), &freeWheel);
  d->connect_port(h, (uint32_t) lv2::portEnabled(), &enabled);
  const auto play = [&] {
    audio.fill(0.5f);
    d->run(h, kFrames);
    return true;
  };
  const auto activate = [&] { return d->activate(h), true; };
  throwing(At::Prepared, activate);
  g_blocks = 0;
  play();
  check(g_blocks == 0 && audio.all(0.0f), "one whose prepare() throws is silent");
  freeWheel = 1.0f; // which prepares it for a bounce
  play();
  check(audio.all(0.75f), "...until a bounce prepares it");
  enabled = 0.0f;
  for (int i = 0; i < 20; ++i) play(); // past the 20 ms it fades over
  check(audio.all(0.5f), "...with a dry path to be bypassed to");
  enabled = 1.0f;
  throwing(At::Prepared, activate);
  activate();
  for (int i = 0; i < 20; ++i) play();
  check(audio.all(0.75f), "...or until it is activated again");
  freeWheel = 0.0f;
  throwing(At::Prepared, play);
  check(audio.all(0.0f), "...and so is one that throws as a bounce ends");
  activate();
  d->deactivate(h);

  static std::map<LV2_URID, std::pair<std::string, LV2_URID>> kept;
  const auto* state = (const LV2_State_Interface*) d->extension_data(LV2_STATE__interface);
  const auto save = [&] {
    return state->save(h, [](LV2_State_Handle, uint32_t key, const void* v, size_t n, uint32_t type, uint32_t) {
      kept[key] = {std::string((const char*) v, n), type};
      return LV2_STATE_SUCCESS;
    }, nullptr, 0, features);
  };
  const auto load = [&] {
    return state->restore(h, [](LV2_State_Handle, uint32_t key, size_t* n, uint32_t* type,
                                uint32_t* flags) -> const void* {
      const auto found = kept.find(key);
      if (found == kept.end()) return nullptr;
      *n = found->second.first.size();
      *type = found->second.second;
      *flags = LV2_STATE_IS_POD;
      return found->second.first.data();
    }, nullptr, 0, features);
  };
  check(throwing(At::Saved, save) != LV2_STATE_SUCCESS && kept.empty(),
        "one whose saveState() throws says it was not saved");
  check(save() == LV2_STATE_SUCCESS && throwing(At::Loaded, load) != LV2_STATE_SUCCESS,
        "one whose loadState() throws says the session was not loaded");
  check(load() == LV2_STATE_SUCCESS, "...and loads the next");
  d->cleanup(h);
}

#if defined(__APPLE__)
static void testAudioUnit() {
  std::printf("-- Audio Unit --\n");
  namespace au = sonore::au;
  {
    AudioComponentPlugInInterface* unit = SonoreAUFactory(nullptr);
    check(throwing(At::Made, [&] { return unit->Open(unit, nullptr); }) != noErr,
          "one that throws as it is made does not open");
    check(unit->Close(unit) == noErr, "...and can be closed for all that");
  }
  AudioComponentPlugInInterface* unit = SonoreAUFactory(nullptr);
  unit->Open(unit, nullptr);
  Audio audio;
  const auto play = [&] {
    audio.fill(0.5f);
    struct {
      AudioBufferList list;
      AudioBuffer second;
    } io{};
    io.list.mNumberBuffers = 2;
    for (int c = 0; c < 2; ++c) {
      AudioBuffer* const b = &io.list.mBuffers[0] + c;
      b->mNumberChannels = 1;
      b->mDataByteSize = (UInt32) sizeof(Audio::left);
      b->mData = audio.channels[c];
    }
    AudioTimeStamp when{};
    AudioUnitRenderActionFlags flags = 0;
    return au::render(unit, &flags, &when, 0, kFrames, &io.list);
  };
  const auto initialize = [&] { return au::initialize(unit); };
  check(throwing(At::Prepared, initialize) != noErr && play() != noErr,
        "one whose prepare() throws is not initialised, and does not render");
  check(initialize() == noErr && play() == noErr && audio.all(0.75f), "...until it is initialised again");
  check(throwing(At::Reset, [&] { return au::reset(unit, kAudioUnitScope_Global, 0); }) != noErr && play() != noErr,
        "nor does one whose reset() throws");
  check(initialize() == noErr && play() == noErr && audio.all(0.75f), "...until it is initialised again");

  CFPropertyListRef session = nullptr;
  UInt32 size = sizeof(session);
  const auto save = [&] {
    return au::getProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &session, &size);
  };
  check(throwing(At::Saved, save) != noErr && !session, "one whose saveState() throws says it was not saved");
  check(save() == noErr && session, "...and is the next time");
  const auto load = [&] {
    return au::setProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &session,
                           sizeof(session));
  };
  auto& gain = au::unitOf(unit)->shared.params[0];
  gain = 0.5f;
  check(throwing(At::Loaded, load) != noErr && gain == 0.5f,
        "one whose loadState() throws says the session was not loaded, and keeps its settings");
  check(load() == noErr && gain == 0.75f, "...and loads the next");
  if (session) CFRelease(session);
  unit->Close(unit);
}
#endif

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0); // what it was at when a host would have ended
  std::printf("A DSP that throws where its host has called it\n");
  testClap();
  testVst3();
  testLv2();
#if defined(__APPLE__)
  testAudioUnit();
#endif
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
