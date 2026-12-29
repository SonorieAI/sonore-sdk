// SPDX-License-Identifier: Apache-2.0
// Sonore SDK — a plugin by somebody else.
//
// host_test points sonore/host.h at the plugins this SDK builds, and those
// forgive: our wrappers count what they were handed before reading it. Most
// plugins do not. They read what they declared, because the specification says
// that it is there.
//
// So this one is written against the raw interfaces, without the SDK, in all
// three formats at once, and holds a host to its side. It does not crash when
// the host falls short: it says so in the audio, where host_stranger_test can
// read it.
//
//   in:   main, one channel      sidechain, two channels
//   out:  main, one channel      extra, two channels
//
// The main output is the main input while everything is as promised, and -1
// when it is not. The VST3 one also wants a context it can make a message with,
// and its two halves to have been introduced. The LV2 one wants the features it
// requires. The extra output is a loud constant, so that a host that mixes the
// two up is heard doing it. It gives way to the sidechain, where there is any.

#include <clap/clap.h>
#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/urid/urid.h>
#include <vst3_c_api.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

#if defined(_WIN32)
#define STRANGER_EXPORT extern "C" __declspec(dllexport)
#else
#define STRANGER_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr float kExtra = 7.0f;

/** Which buses the host said it uses: 1 the sidechain, 2 the extra output. All
 *  of them, to begin with, which is what CLAP says of a host that says nothing;
 *  LV2 has no way to say it to a port that has to be connected. */
std::atomic<int> g_active{3};
void setActiveBus(bool input, bool active) {
  const int bit = input ? 1 : 2;
  g_active = active ? (g_active | bit) : (g_active & ~bit);
}

/** The one DSP. Pointers as each format delivers them, null where it did not. */
void run(const float* in, const float* const key[2], float* out, float* const extra[2],
         uint32_t frames, bool promised) {
  bool good = promised && in && key[0] && key[1] && out && extra[0] && extra[1];
  // Six buffers and not one of them twice.
  const float* const all[] = {in, key[0], key[1], out, extra[0], extra[1]};
  for (int a = 0; a < 6; ++a)
    for (int b = 0; b < a; ++b)
      if (all[a] == all[b]) good = false;
  // Nothing in a sidechain that is not connected.
  bool fed = false;
  for (uint32_t i = 0; good && i < frames; ++i)
    if (key[0][i] != 0.0f || key[1][i] != 0.0f) fed = true;
  if (fed && !(g_active & 1)) good = false;
  for (uint32_t i = 0; i < frames; ++i) {
    const float v = good ? in[i] : -1.0f;
    for (int c = 0; c < 2; ++c)
      if (extra[c]) extra[c][i] = fed ? key[c][i] : kExtra;
    if (out) out[i] = v;
  }
}

// ── CLAP ─────────────────────────────────────────────────────────────────────

const char* const kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
const clap_plugin_descriptor_t kClap = {
    CLAP_VERSION, "test.stranger", "Stranger", "Somebody Else", "", "", "", "1.0", "", kFeatures};

bool clapTrue(const clap_plugin_t*) { return true; }
void clapNothing(const clap_plugin_t*) {}
bool clapActivate(const clap_plugin_t*, double, uint32_t, uint32_t) { return true; }
clap_event_note_t g_notes[8]; // to be said in the next block
uint32_t g_noteCount = 0;

clap_process_status clapProcess(const clap_plugin_t*, const clap_process_t* p) {
  const bool promised = p->audio_inputs_count == 2 && p->audio_outputs_count == 2 &&
                        p->audio_inputs[0].channel_count == 1 &&
                        p->audio_inputs[1].channel_count == 2 &&
                        p->audio_outputs[0].channel_count == 1 &&
                        p->audio_outputs[1].channel_count == 2;
  const auto channel = [](const clap_audio_buffer_t* buses, uint32_t count, uint32_t bus,
                          uint32_t c) {
    return bus < count && c < buses[bus].channel_count ? buses[bus].data32[c] : nullptr;
  };
  const auto in = [&](uint32_t b, uint32_t c) {
    return channel(p->audio_inputs, p->audio_inputs_count, b, c);
  };
  const auto out = [&](uint32_t b, uint32_t c) {
    return channel(p->audio_outputs, p->audio_outputs_count, b, c);
  };
  const float* key[2] = {in(1, 0), in(1, 1)};
  float* extra[2] = {out(1, 0), out(1, 1)};
  run(in(0, 0), key, out(0, 0), extra, p->frames_count, promised);
  // The meter in every block, the knob in the first. It is half way through
  // something, and one of the two is somebody's business.
  static bool turned = false;
  const auto say = [&](clap_id id, double value) {
    clap_event_param_value_t e{};
    e.header.size = sizeof(e);
    e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    e.header.type = CLAP_EVENT_PARAM_VALUE;
    e.param_id = id;
    e.note_id = e.port_index = e.channel = e.key = -1;
    e.value = value;
    p->out_events->try_push(p->out_events, &e.header);
  };
  const auto hold = [&](clap_id id, uint16_t type) {
    clap_event_param_gesture_t e{};
    e.header.size = sizeof(e);
    e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    e.header.type = type;
    e.param_id = id;
    p->out_events->try_push(p->out_events, &e.header);
  };
  hold(100, CLAP_EVENT_PARAM_GESTURE_BEGIN);
  say(100, 0.5);
  hold(100, CLAP_EVENT_PARAM_GESTURE_END);
  if (!turned) say(101, 0.25);
  turned = true;
  for (uint32_t i = 0; i < g_noteCount; ++i) p->out_events->try_push(p->out_events, &g_notes[i].header);
  g_noteCount = 0;
  return CLAP_PROCESS_CONTINUE;
}

uint32_t clapParamCount(const clap_plugin_t*) { return 2; }
bool clapParam(const clap_plugin_t*, uint32_t index, clap_param_info_t* info) {
  if (index > 1) return false;
  *info = clap_param_info_t{};
  info->id = 100 + index;
  info->max_value = 1.0;
  info->flags = index == 0 ? CLAP_PARAM_IS_READONLY | CLAP_PARAM_IS_HIDDEN : CLAP_PARAM_IS_AUTOMATABLE;
  std::strcpy(info->name, index == 0 ? "Meter" : "Knob");
  return true;
}
bool clapValue(const clap_plugin_t*, clap_id id, double* value) {
  *value = id == 100 ? 0.5 : 0.25;
  return true;
}
bool clapToText(const clap_plugin_t*, clap_id, double, char*, uint32_t) { return false; }
bool clapFromText(const clap_plugin_t*, clap_id, const char*, double*) { return false; }
void clapFlush(const clap_plugin_t*, const clap_input_events_t*, const clap_output_events_t*) {}
const clap_plugin_params_t kClapParams = {clapParamCount, clapParam,    clapValue,
                                          clapToText,     clapFromText, clapFlush};

uint32_t clapPortCount(const clap_plugin_t*, bool) { return 2; }
bool clapPort(const clap_plugin_t*, uint32_t index, bool, clap_audio_port_info_t* info) {
  if (index > 1) return false;
  *info = clap_audio_port_info_t{};
  info->id = index;
  std::strcpy(info->name, index == 0 ? "Main" : "Other");
  info->flags = index == 0 ? (uint32_t) CLAP_AUDIO_PORT_IS_MAIN : 0u;
  info->channel_count = index == 0 ? 1 : 2;
  info->port_type = index == 0 ? CLAP_PORT_MONO : CLAP_PORT_STEREO;
  info->in_place_pair = CLAP_INVALID_ID;
  return true;
}
const clap_plugin_audio_ports_t kClapPorts = {clapPortCount, clapPort};

bool clapWhileProcessing(const clap_plugin_t*) { return false; }
bool clapSetActive(const clap_plugin_t*, bool input, uint32_t port, bool active, uint32_t) {
  if (port == 1) setActiveBus(input, active);
  return port < 2;
}
const clap_plugin_audio_ports_activation_t kClapActivation = {clapWhileProcessing, clapSetActive};

// An interface with no window of its own to it, that can be lost.
const clap_host_t* g_clapHost = nullptr; // of the last one made
std::atomic<int> g_faces{0};      // interfaces made and not destroyed
std::atomic<int> g_faceWrong{0};  // calls out of turn
std::atomic<int> g_refuseStart{0};
bool g_faceLost = false;
bool faceSupported(const clap_plugin_t*, const char*, bool floating) { return !floating; }
bool facePreferred(const clap_plugin_t*, const char**, bool*) { return false; }
bool faceCreate(const clap_plugin_t*, const char*, bool) {
  if (g_faces > 0) {
    ++g_faceWrong;
    return false;
  }
  g_faceLost = false;
  ++g_faces;
  return true;
}
void faceDestroy(const clap_plugin_t*) {
  if (g_faces-- != 1) ++g_faceWrong;
}
bool faceUse() {
  if (g_faces != 1 || g_faceLost) ++g_faceWrong;
  return true;
}
bool faceScale(const clap_plugin_t*, double) { return faceUse(); }
bool faceSize(const clap_plugin_t*, uint32_t* w, uint32_t* h) {
  *w = 200;
  *h = 100;
  return faceUse();
}
bool faceFixed(const clap_plugin_t*) { return false; }
bool faceHints(const clap_plugin_t*, clap_gui_resize_hints_t*) { return false; }
bool faceAdjust(const clap_plugin_t*, uint32_t*, uint32_t*) { return false; }
bool faceSetSize(const clap_plugin_t*, uint32_t, uint32_t) { return false; }
bool faceParent(const clap_plugin_t*, const clap_window_t*) { return faceUse(); }
bool faceTransient(const clap_plugin_t*, const clap_window_t*) { return false; }
void faceTitle(const clap_plugin_t*, const char*) {}
bool faceShow(const clap_plugin_t*) { return faceUse(); }
const clap_plugin_gui_t kClapFace = {
    faceSupported, facePreferred, faceCreate,  faceDestroy, faceScale,     faceSize,  faceFixed, faceHints,
    faceAdjust,    faceSetSize,   faceParent,  faceTransient, faceTitle,   faceShow,  faceShow};
bool clapStart(const clap_plugin_t*) { return g_refuseStart == 0; }

// Presets in files, in a folder, as most have them. A provider is asked about
// one file at a time, and about none that is not of the kind it named.
std::string g_presetFolder;
std::atomic<int> g_misread{0};    // what it was asked about and should not have been
std::atomic<int> g_presetRead{0}; // files it was asked about
std::atomic<int> g_presetLoaded{0};
using Provider = clap_preset_discovery_provider_t;
using Receiver = clap_preset_discovery_metadata_receiver_t;
bool endsWith(const char* text, const char* with) {
  const size_t n = text ? std::strlen(text) : 0, m = std::strlen(with);
  if (n < m) return false;
  for (size_t i = 0; i < m; ++i) // in whatever case
    if ((text[n - m + i] | 0x20) != (with[i] | 0x20)) return false;
  return true;
}
const clap_preset_discovery_provider_descriptor_t kProviderIs = {CLAP_VERSION, "test.presets",
                                                                 "Presets", ""};
bool providerInit(const Provider* p) {
  const auto* indexer = static_cast<const clap_preset_discovery_indexer_t*>(p->provider_data);
  const clap_preset_discovery_filetype_t type = {"Strange", "", "strange"};
  const clap_preset_discovery_location_t where = {0, "Folder", CLAP_PRESET_DISCOVERY_LOCATION_FILE,
                                                  g_presetFolder.c_str()};
  return g_presetFolder.empty() ||
         (indexer->declare_filetype(indexer, &type) && indexer->declare_location(indexer, &where));
}
void providerDestroy(const Provider* p) { delete p; }
bool providerRead(const Provider*, uint32_t kind, const char* path, const Receiver* r) {
  ++g_presetRead;
  if (kind != CLAP_PRESET_DISCOVERY_LOCATION_FILE || !endsWith(path, ".strange")) {
    ++g_misread;
    return false;
  }
  const auto isFor = [&](const char* abi, const char* id) {
    const clap_universal_plugin_id_t whose = {abi, id};
    r->add_plugin_id(r, &whose);
  };
  if (!endsWith(path, "bank.strange")) return r->begin_preset(r, nullptr, nullptr);
  r->begin_preset(r, "Everybody's", "1");
  isFor("clap", "test.stranger");
  isFor("clap", "test.other");
  r->begin_preset(r, "Another's", "2");
  isFor("clap", "test.other");
  r->begin_preset(r, "Another kind's", "3");
  isFor("vst3", "test.stranger");
  r->begin_preset(r, "Ours", "4");
  isFor("clap", "test.other");
  isFor("clap", "test.stranger");
  return true;
}
const void* providerExtension(const Provider*, const char*) { return nullptr; }
uint32_t providerCount(const clap_preset_discovery_factory_t*) { return 1; }
const clap_preset_discovery_provider_descriptor_t* providerIs(
    const clap_preset_discovery_factory_t*, uint32_t) {
  return &kProviderIs;
}
const Provider* providerCreate(const clap_preset_discovery_factory_t*,
                               const clap_preset_discovery_indexer_t* indexer, const char*) {
  return new Provider{&kProviderIs, const_cast<clap_preset_discovery_indexer_t*>(indexer),
                      providerInit, providerDestroy, providerRead, providerExtension};
}
const clap_preset_discovery_factory_t kProviders = {providerCount, providerIs, providerCreate};
std::string g_bank; // where "Ours" is, once it has been loaded
/** What its own window would do: 0, "Ours" chosen in it; 1, one of the user's;
 *  2, one that will not load. */
void presetSaid(int what) {
  const auto* host = static_cast<const clap_host_preset_load_t*>(
      g_clapHost->get_extension(g_clapHost, CLAP_EXT_PRESET_LOAD));
  if (!host) return;
  const uint32_t file = CLAP_PRESET_DISCOVERY_LOCATION_FILE;
  if (what == 0) host->loaded(g_clapHost, file, g_bank.c_str(), "4");
  if (what == 1) host->loaded(g_clapHost, file, "/home/me/My Lead v1.2.strange", nullptr);
  if (what == 2) host->on_error(g_clapHost, file, "/gone.strange", nullptr, 2, "no such file");
}
bool presetLoad(const clap_plugin_t*, uint32_t kind, const char* path, const char* key) {
  const bool bank = endsWith(path, "bank.strange");
  if (kind != CLAP_PRESET_DISCOVERY_LOCATION_FILE || !endsWith(path, ".strange") || bank != !!key)
    return false;
  g_presetLoaded = key ? key[0] - '0' : 100;
  if (bank) g_bank = path;
  const auto* host = static_cast<const clap_host_params_t*>(g_clapHost->get_extension(g_clapHost, CLAP_EXT_PARAMS));
  if (host) host->rescan(g_clapHost, CLAP_PARAM_RESCAN_VALUES);
  return true;
}
const clap_plugin_preset_load_t kPresetLoad = {presetLoad};

const void* clapExtension(const clap_plugin_t*, const char* id) {
  if (std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT) == 0) return &kPresetLoad;
  if (std::strcmp(id, CLAP_EXT_GUI) == 0) return &kClapFace;
  if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS_ACTIVATION) == 0) return &kClapActivation;
  if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) return &kClapParams;
  return std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0 ? &kClapPorts : nullptr;
}

const clap_plugin_t kClapPlugin = {&kClap,       nullptr,     clapTrue,    clapNothing,
                                   clapActivate, clapNothing, clapStart,   clapNothing,
                                   clapNothing,  clapProcess, clapExtension, clapNothing};

uint32_t clapCount(const clap_plugin_factory_t*) { return 1; }
const clap_plugin_descriptor_t* clapDescriptor(const clap_plugin_factory_t*, uint32_t) {
  return &kClap;
}
const clap_plugin_t* clapCreate(const clap_plugin_factory_t*, const clap_host_t* host,
                                const char*) {
  g_clapHost = host;
  return &kClapPlugin;
}
const clap_plugin_factory_t kClapFactory = {clapCount, clapDescriptor, clapCreate};

std::atomic<int> g_modules{0}; // starts of the module that have had no stop
std::atomic<int> g_restarts{0}; // and starts of one that was running
bool clapInit(const char*) {
  if (g_modules++ > 0) ++g_restarts;
  return true;
}
void clapDeinit() { --g_modules; }
const void* clapGetFactory(const char* id) {
  if (std::strcmp(id, CLAP_PRESET_DISCOVERY_FACTORY_ID) == 0) return &kProviders;
  return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kClapFactory : nullptr;
}

// ── VST3 ─────────────────────────────────────────────────────────────────────
//
// Two objects, as most are: a component, which is the processor as well, and a
// controller, which hears from it only by message. Both count what the host
// takes and gives back, and stranger_owed() says what it still has.

#define STRANGER_CALL SMTG_STDMETHODCALLTYPE
using Result = Steinberg_tresult;
using Int = Steinberg_int32;

const Steinberg_TUID kVst3ControllerId = {'c', 'o', 'n', 't', 'r', 'o', 'l', 'l',
                                          'e', 'r', ' ', ' ', ' ', ' ', ' ', ' '};
const Steinberg_TUID kVst3Id = {'S', 't', 'r', 'a', 'n', 'g', 'e', 'r',
                                'S', 't', 'r', 'a', 'n', 'g', 'e', 'r'};

bool same(const Steinberg_TUID a, const Steinberg_TUID b) {
  return std::memcmp(a, b, sizeof(Steinberg_TUID)) == 0;
}

std::atomic<int> g_owed{0}; // references held on anything of ours

/** Every interface is a table and the object behind it. */
template <typename Vtbl, typename Owner>
struct Face {
  Vtbl* vtbl;
  Owner* owner;
};

struct Component {
  explicit Component(const Steinberg_TUID wanted, void** obj);
  ~Component() {
    if (host) host->lpVtbl->release(host);
  }
  Face<Steinberg_Vst_IComponentVtbl, Component> component;
  Face<Steinberg_Vst_IAudioProcessorVtbl, Component> processor;
  Face<Steinberg_Vst_IConnectionPointVtbl, Component> end;
  std::atomic<int> refs{0};
  Steinberg_Vst_IHostApplication* host = nullptr;
  bool heard = false; // the controller's message, whole
  bool turned = false; // its knob, by itself
};
struct Controller {
  explicit Controller(const Steinberg_TUID wanted, void** obj);
  ~Controller() {
    if (host) host->lpVtbl->release(host);
  }
  Face<Steinberg_Vst_IEditControllerVtbl, Controller> controller;
  Face<Steinberg_Vst_IConnectionPointVtbl, Controller> end;
  std::atomic<int> refs{0};
  Steinberg_Vst_IHostApplication* host = nullptr;
  Steinberg_Vst_IConnectionPoint* other = nullptr;
  Steinberg_Vst_IComponentHandler* handler = nullptr; // the host's, for as long as it says
  double values[3] = {};
  char page = 'a'; // the one its editor has open, which is nobody else's business
};
std::atomic<int> g_page{0}; // and what a session said it was
std::atomic<int> g_hidden{0}; // the hidden one's value as the controller has it, in percent

Component* mine(void* self) { return static_cast<Face<void, Component>*>(self)->owner; }
Controller* its(void* self) { return static_cast<Face<void, Controller>*>(self)->owner; }

Steinberg_uint32 took(std::atomic<int>& refs) {
  ++g_owed;
  return (Steinberg_uint32) ++refs;
}
template <typename Object>
Steinberg_uint32 gaveBack(Object* object) {
  --g_owed;
  const int left = --object->refs;
  if (left == 0) delete object;
  return (Steinberg_uint32) left;
}

/** The host, if it is one that says who it is and makes messages. */
Steinberg_Vst_IHostApplication* hostIn(Steinberg_FUnknown* context) {
  Steinberg_Vst_IHostApplication* host = nullptr;
  if (!context || context->lpVtbl->queryInterface(context, Steinberg_Vst_IHostApplication_iid,
                                                  (void**) &host) != Steinberg_kResultOk)
    return nullptr;
  Steinberg_Vst_String128 name = {};
  return host->lpVtbl->getName(host, name) == Steinberg_kResultOk && name[0] ? host : nullptr;
}

Steinberg_uint32 STRANGER_CALL cAddRef(void* self) { return took(mine(self)->refs); }
Steinberg_uint32 STRANGER_CALL cRelease(void* self) { return gaveBack(mine(self)); }
Result STRANGER_CALL cQuery(void* self, const Steinberg_TUID iid, void** obj) {
  Component* c = mine(self);
  *obj = nullptr;
  if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginBase_iid) ||
      same(iid, Steinberg_Vst_IComponent_iid))
    *obj = &c->component;
  else if (same(iid, Steinberg_Vst_IAudioProcessor_iid))
    *obj = &c->processor;
  else if (same(iid, Steinberg_Vst_IConnectionPoint_iid))
    *obj = &c->end;
  if (!*obj) return Steinberg_kNoInterface;
  took(c->refs);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL cInitialize(void* self, Steinberg_FUnknown* context) {
  mine(self)->host = hostIn(context);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL cTerminate(void*) { return Steinberg_kResultOk; }
Result STRANGER_CALL controllerId(void*, Steinberg_TUID id) {
  std::memcpy(id, kVst3ControllerId, sizeof(Steinberg_TUID));
  return Steinberg_kResultOk;
}
Result STRANGER_CALL setIoMode(void*, Steinberg_Vst_IoMode) { return Steinberg_kResultOk; }

// ── The two ends ─────────────────────────────────────────────────────────────

const Steinberg_Vst_TChar kText[] = {'h', 'e', 'l', 'l', 'o', 0};

Result STRANGER_CALL cConnect(void*, Steinberg_Vst_IConnectionPoint*) { return Steinberg_kResultOk; }
Result STRANGER_CALL cNotify(void* self, Steinberg_Vst_IMessage* message) {
  if (std::strcmp(message->lpVtbl->getMessageID(message), "greeting") != 0)
    return Steinberg_kResultFalse;
  Steinberg_Vst_IAttributeList* a = message->lpVtbl->getAttributes(message);
  Steinberg_int64 number = 0;
  double real = 0.0;
  const void* bytes = nullptr;
  Steinberg_uint32 size = 0;
  Steinberg_Vst_TChar text[6] = {}, cut[3] = {'x', 'x', 'x'};
  mine(self)->heard =
      a->lpVtbl->getInt(a, "number", &number) == Steinberg_kResultOk && number == 1234567890123 &&
      a->lpVtbl->getFloat(a, "real", &real) == Steinberg_kResultOk && real == 0.1 &&
      a->lpVtbl->getString(a, "text", text, sizeof(text)) == Steinberg_kResultOk &&
      std::memcmp(text, kText, sizeof(text)) == 0 &&
      a->lpVtbl->getString(a, "text", cut, sizeof(cut)) == Steinberg_kResultOk && cut[1] == 'e' &&
      cut[2] == 0 && a->lpVtbl->getBinary(a, "bytes", &bytes, &size) == Steinberg_kResultOk &&
      size == 3 && std::memcmp(bytes, "abc", 3) == 0 &&
      a->lpVtbl->getInt(a, "nothing", &number) != Steinberg_kResultOk &&
      a->lpVtbl->getInt(a, "real", &number) != Steinberg_kResultOk;
  return Steinberg_kResultOk;
}

Steinberg_uint32 STRANGER_CALL eAddRef(void* self) { return took(its(self)->refs); }
Steinberg_uint32 STRANGER_CALL eRelease(void* self) { return gaveBack(its(self)); }
Result STRANGER_CALL eQuery(void* self, const Steinberg_TUID iid, void** obj) {
  Controller* c = its(self);
  *obj = nullptr;
  if (same(iid, Steinberg_FUnknown_iid) || same(iid, Steinberg_IPluginBase_iid) ||
      same(iid, Steinberg_Vst_IEditController_iid))
    *obj = &c->controller;
  else if (same(iid, Steinberg_Vst_IConnectionPoint_iid))
    *obj = &c->end;
  if (!*obj) return Steinberg_kNoInterface;
  took(c->refs);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eInitialize(void* self, Steinberg_FUnknown* context) {
  its(self)->host = hostIn(context);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eConnect(void* self, Steinberg_Vst_IConnectionPoint* other) {
  Controller* c = its(self);
  c->other = other;
  Steinberg_Vst_IMessage* message = nullptr;
  Steinberg_TUID iid;
  std::memcpy(iid, Steinberg_Vst_IMessage_iid, sizeof(iid));
  if (!c->host ||
      c->host->lpVtbl->createInstance(c->host, iid, iid, (void**) &message) != Steinberg_kResultOk)
    return Steinberg_kResultFalse;
  message->lpVtbl->setMessageID(message, "greeting");
  Steinberg_Vst_IAttributeList* a = message->lpVtbl->getAttributes(message);
  a->lpVtbl->setInt(a, "real", 1); // and then something else by that name
  a->lpVtbl->setInt(a, "number", 1234567890123);
  a->lpVtbl->setFloat(a, "real", 0.1);
  a->lpVtbl->setString(a, "text", kText);
  a->lpVtbl->setBinary(a, "bytes", "abc", 3);
  other->lpVtbl->notify(other, message);
  message->lpVtbl->release(message);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eDisconnect(void* self, Steinberg_Vst_IConnectionPoint*) {
  its(self)->other = nullptr;
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eNotify(void*, Steinberg_Vst_IMessage*) { return Steinberg_kResultOk; }
Result STRANGER_CALL eState(void*, Steinberg_IBStream*) { return Steinberg_kResultOk; }
Result STRANGER_CALL eGetState(void* self, Steinberg_IBStream* stream) {
  return stream->lpVtbl->write(stream, &its(self)->page, 1, nullptr);
}
Result STRANGER_CALL eSetState(void* self, Steinberg_IBStream* stream) {
  Int done = 0;
  char page = 0;
  if (stream->lpVtbl->read(stream, &page, 1, &done) != Steinberg_kResultOk || done != 1)
    return Steinberg_kResultFalse;
  its(self)->page = page;
  g_page = page;
  // Any value may have moved. And it holds its own meter, as if it were a knob.
  if (auto* h = its(self)->handler) {
    h->lpVtbl->restartComponent(h, Steinberg_Vst_RestartFlags_kParamValuesChanged);
    h->lpVtbl->beginEdit(h, 70);
    h->lpVtbl->performEdit(h, 70, 0.5);
    h->lpVtbl->endEdit(h, 70);
  }
  return Steinberg_kResultOk;
}
/** Three of them: a meter, one that is hidden and is what the editor would draw
 *  its own meter with, and before those one whose name is not in English: "Größe 音 (and a keyboard)", and
 *  whose text ends in half a character. */
Int STRANGER_CALL eCount(void*) { return 3; }
Result STRANGER_CALL eInfo(void*, Int index, Steinberg_Vst_ParameterInfo* info) {
  if (index < 0 || index > 2) return Steinberg_kInvalidArgument;
  *info = Steinberg_Vst_ParameterInfo{};
  // Not in order, and nobody said that they would be.
  info->id = index == 0 ? 50u : index == 1 ? 70u : 10u;
  if (index > 0) {
    info->title[0] = 'M';
    info->flags = index == 1 ? Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly
                             : Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden;
    return Steinberg_kResultOk;
  }
  const uint16_t name[] = {'G', 'r', 0xF6, 0xDF, 'e', ' ', 0x97F3, ' ', 0xD83C, 0xDFB9, 0};
  std::memcpy(info->title, name, sizeof(name));
  info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate;
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eToText(void*, Steinberg_Vst_ParamID, double, Steinberg_Vst_String128 text) {
  const uint16_t value[] = {'5', ' ', 0xB5, 's', 0xD83C, 0};
  std::memcpy(text, value, sizeof(value));
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eFromText(void*, Steinberg_Vst_ParamID, Steinberg_Vst_TChar*, double*) {
  return Steinberg_kResultFalse;
}
double STRANGER_CALL eConvert(void*, Steinberg_Vst_ParamID, double v) { return v; }
int place(Steinberg_Vst_ParamID id) { return id == 50 ? 0 : id == 70 ? 1 : 2; }
double STRANGER_CALL eGet(void* self, Steinberg_Vst_ParamID id) { return its(self)->values[place(id)]; }
Result STRANGER_CALL eSet(void* self, Steinberg_Vst_ParamID id, double v) {
  its(self)->values[place(id)] = v;
  if (id == 10) g_hidden = (int) (v * 100.0 + 0.5);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL eHandler(void* self, Steinberg_Vst_IComponentHandler* handler) {
  its(self)->handler = handler;
  return Steinberg_kResultOk;
}
Steinberg_IPlugView* STRANGER_CALL eView(void*, Steinberg_FIDString) { return nullptr; }

// ── The component's own business ─────────────────────────────────────────────

Int STRANGER_CALL busCount(void*, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection) {
  return type == Steinberg_Vst_MediaTypes_kAudio ? 2 : 0;
}
Result STRANGER_CALL busInfo(void*, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir,
                             Int index, Steinberg_Vst_BusInfo* info) {
  if (type != Steinberg_Vst_MediaTypes_kAudio || index < 0 || index > 1)
    return Steinberg_kInvalidArgument;
  *info = Steinberg_Vst_BusInfo{};
  info->mediaType = type;
  info->direction = dir;
  info->channelCount = index == 0 ? 1 : 2;
  const uint16_t names[2][5] = {{'M', 'a', 'i', 'n', 0}, {'O', 't', 'h', 'e', 'r'}};
  std::memcpy(info->name, names[index], sizeof(names[index]));
  info->busType = index == 0 ? Steinberg_Vst_BusTypes_kMain : Steinberg_Vst_BusTypes_kAux;
  return Steinberg_kResultOk;
}
Result STRANGER_CALL routing(void*, Steinberg_Vst_RoutingInfo*, Steinberg_Vst_RoutingInfo*) {
  return Steinberg_kNotImplemented;
}
Result STRANGER_CALL activateBus(void*, Steinberg_Vst_MediaType type,
                                 Steinberg_Vst_BusDirection dir, Int index, Steinberg_TBool on) {
  if (type == Steinberg_Vst_MediaTypes_kAudio && index == 1)
    setActiveBus(dir == Steinberg_Vst_BusDirections_kInput, on != 0);
  return Steinberg_kResultOk;
}
Result STRANGER_CALL setActive(void*, Steinberg_TBool) { return Steinberg_kResultOk; }
/** A length, then what it is the length of, and the length only once that is
 *  written: the way half the world's file formats are saved. */
Result STRANGER_CALL getState(void*, Steinberg_IBStream* stream) {
  Int length = 0, done = 0;
  Steinberg_int64 end = 0;
  const auto write = [&](const void* data, Int size) {
    return stream->lpVtbl->write(stream, const_cast<void*>(data), size, &done) ==
               Steinberg_kResultOk && done == size;
  };
  if (!write(&length, 4) || !write("the state", 9)) return Steinberg_kResultFalse;
  length = 9;
  const bool filled =
      stream->lpVtbl->seek(stream, 0, Steinberg_IBStream_IStreamSeekMode_kIBSeekSet, nullptr) ==
          Steinberg_kResultOk &&
      write(&length, 4) &&
      stream->lpVtbl->seek(stream, 0, Steinberg_IBStream_IStreamSeekMode_kIBSeekEnd, &end) ==
          Steinberg_kResultOk;
  return filled && end == 13 ? Steinberg_kResultOk : Steinberg_kResultFalse;
}
Result STRANGER_CALL setState(void*, Steinberg_IBStream* stream) {
  Int length = 0, done = 0;
  char text[9] = {};
  stream->lpVtbl->read(stream, &length, 4, &done);
  if (done != 4 || length != 9) return Steinberg_kResultFalse;
  stream->lpVtbl->read(stream, text, 9, &done);
  return done == 9 && std::memcmp(text, "the state", 9) == 0 ? Steinberg_kResultOk
                                                             : Steinberg_kResultFalse;
}

/** It has its widths and says so, as the specification allows. */
Result STRANGER_CALL setArrangements(void*, Steinberg_Vst_SpeakerArrangement*, Int,
                                     Steinberg_Vst_SpeakerArrangement*, Int) {
  return Steinberg_kResultFalse;
}
Result STRANGER_CALL getArrangement(void*, Steinberg_Vst_BusDirection, Int index,
                                    Steinberg_Vst_SpeakerArrangement* a) {
  *a = index == 0 ? Steinberg_Vst_SpeakerArr_kMono : Steinberg_Vst_SpeakerArr_kStereo;
  return Steinberg_kResultOk;
}
Result STRANGER_CALL sampleSize(void*, Int size) {
  return size == Steinberg_Vst_SymbolicSampleSizes_kSample32 ? Steinberg_kResultOk
                                                             : Steinberg_kResultFalse;
}
Steinberg_uint32 STRANGER_CALL none(void*) { return 0; }
Result STRANGER_CALL setup(void*, Steinberg_Vst_ProcessSetup*) { return Steinberg_kResultOk; }
Result STRANGER_CALL setProcessing(void*, Steinberg_TBool) { return Steinberg_kResultOk; }
Result STRANGER_CALL process(void* self, Steinberg_Vst_ProcessData* data) {
  if (data->numSamples <= 0) return Steinberg_kResultOk;
  const bool promised = mine(self)->host && mine(self)->heard && data->numInputs == 2 && data->numOutputs == 2 &&
                        data->inputs[0].numChannels == 1 && data->inputs[1].numChannels == 2 &&
                        data->outputs[0].numChannels == 1 && data->outputs[1].numChannels == 2;
  const auto channel = [](Steinberg_Vst_AudioBusBuffers* buses, Int buses_, Int bus, Int c) {
    return bus < buses_ && c < buses[bus].numChannels
               ? buses[bus].Steinberg_Vst_AudioBusBuffers_channelBuffers32[c]
               : nullptr;
  };
  const auto in = [&](Int b, Int c) { return channel(data->inputs, data->numInputs, b, c); };
  const auto out = [&](Int b, Int c) { return channel(data->outputs, data->numOutputs, b, c); };
  const float* key[2] = {in(1, 0), in(1, 1)};
  float* extra[2] = {out(1, 0), out(1, 1)};
  run(in(0, 0), key, out(0, 0), extra, (uint32_t) data->numSamples, promised);
  // Points come as they come, and the last in time is where it ended up.
  Steinberg_Vst_IParameterChanges* changes = data->outputParameterChanges;
  const auto say = [&](Steinberg_Vst_ParamID id, Int offset, double value) {
    Int index = 0;
    auto* queue = changes ? changes->lpVtbl->addParameterData(changes, &id, &index) : nullptr;
    if (queue) queue->lpVtbl->addPoint(queue, offset, value, &index);
    return queue != nullptr;
  };
  say(70, 5, 0.5);
  say(70, 1, 0.1);
  say(10, 0, say(999, 0, 1.0) ? 0.0 : 0.75); // nobody has a 999
  if (!mine(self)->turned) say(50, 0, 0.25);
  mine(self)->turned = true;
  return Steinberg_kResultOk;
}

Result STRANGER_CALL factoryQuery(void*, const Steinberg_TUID, void** obj) {
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Result STRANGER_CALL factoryInfo(void*, Steinberg_PFactoryInfo* info) {
  *info = Steinberg_PFactoryInfo{};
  std::strcpy(info->vendor, "Somebody Else");
  return Steinberg_kResultOk;
}
Int STRANGER_CALL classCount(void*) { return 1; }
Result STRANGER_CALL classInfo(void*, Int index, Steinberg_PClassInfo* info) {
  if (index != 0) return Steinberg_kInvalidArgument;
  *info = Steinberg_PClassInfo{};
  std::memcpy(info->cid, kVst3Id, sizeof(Steinberg_TUID));
  info->cardinality = 0x7FFFFFFF;
  std::strcpy(info->category, "Audio Module Class");
  std::strcpy(info->name, "Stranger");
  return Steinberg_kResultOk;
}
Result STRANGER_CALL createInstance(void*, Steinberg_FIDString cid, Steinberg_FIDString iid,
                                    void** obj) {
  *obj = nullptr;
  if (same((const char*) cid, kVst3Id)) new Component((const char*) iid, obj);
  else if (same((const char*) cid, kVst3ControllerId)) new Controller((const char*) iid, obj);
  return *obj ? Steinberg_kResultOk : Steinberg_kNoInterface;
}
Steinberg_uint32 STRANGER_CALL fAddRef(void*) { return (Steinberg_uint32) ++g_owed; }
Steinberg_uint32 STRANGER_CALL fRelease(void*) { return (Steinberg_uint32) --g_owed; }

Steinberg_Vst_IComponentVtbl componentVtbl = {
    cQuery,   cAddRef, cRelease, cInitialize, cTerminate, controllerId, setIoMode,
    busCount, busInfo, routing,  activateBus, setActive,  setState,     getState};
Steinberg_Vst_IAudioProcessorVtbl processorVtbl = {
    cQuery, cAddRef, cRelease,      setArrangements, getArrangement, sampleSize,
    none,   setup,   setProcessing, process,         none};
Steinberg_Vst_IConnectionPointVtbl componentEndVtbl = {cQuery,   cAddRef,  cRelease,
                                                       cConnect, cConnect, cNotify};
Steinberg_Vst_IEditControllerVtbl controllerVtbl = {
    eQuery, eAddRef, eRelease, eInitialize, cTerminate, eState, eSetState, eGetState, eCount,
    eInfo,  eToText, eFromText, eConvert,   eConvert,   eGet,     eSet,   eHandler, eView};
Steinberg_Vst_IConnectionPointVtbl controllerEndVtbl = {eQuery,   eAddRef,     eRelease,
                                                        eConnect, eDisconnect, eNotify};
Steinberg_IPluginFactoryVtbl factoryVtbl = {factoryQuery, fAddRef,   fRelease,      factoryInfo,
                                            classCount,   classInfo, createInstance};
Steinberg_IPluginFactory vst3Factory = {&factoryVtbl};

Component::Component(const Steinberg_TUID wanted, void** obj)
    : component{&componentVtbl, this}, processor{&processorVtbl, this}, end{&componentEndVtbl, this} {
  if (cQuery(&component, wanted, obj) != Steinberg_kResultOk) delete this;
}
Controller::Controller(const Steinberg_TUID wanted, void** obj)
    : controller{&controllerVtbl, this}, end{&controllerEndVtbl, this} {
  if (eQuery(&controller, wanted, obj) != Steinberg_kResultOk) delete this;
}

// ── LV2 ──────────────────────────────────────────────────────────────────────
//
// Thirteen ports: in, key L, key R, out, extra L, extra R, a control voltage
// nobody drives, atoms in, atoms out, a level, a meter, a choice of three, and
// how late it says it is, which is a hundred samples for each of its level.
// host_stranger_test writes the Turtle that says so.
//
// What comes in as atoms goes out again, and the meter counts it. That is for
// its interface, further down, which has no other way to be answered.
//
// It requires a worker, and asks it for something in every run(). The options
// and worker structs are written out here too: a test that borrowed the host's
// would agree with whatever mistake is in them.

struct Lv2Option {
  int context;
  uint32_t subject;
  LV2_URID key;
  uint32_t size;
  LV2_URID type;
  const void* value;
};
struct Lv2Schedule {
  void* handle;
  int (*schedule)(void* handle, uint32_t size, const void* data);
};
using Lv2Respond = int (*)(void* handle, uint32_t size, const void* data);
struct Lv2WorkerFace {
  int (*work)(LV2_Handle, Lv2Respond, void*, uint32_t, const void*);
  int (*response)(LV2_Handle, uint32_t, const void*);
  int (*endRun)(LV2_Handle);
};

/** What its interface sends it: more than fits in an atom port that is not as
 *  large as this plugin says it needs. */
struct Lv2Note {
  LV2_Atom atom;
  uint8_t bytes[12000];
};

struct Lv2 {
  void* port[13] = {};
  LV2_URID note = 0, sequence = 0, object = 0;
  int heard = 0;
  bool active = false;
  bool promised = false;
  const Lv2Schedule* schedule = nullptr;
  std::atomic<std::thread::id> runs{std::thread::id()}; // the thread run() was last on
  struct Request {
    Lv2* from;
    int number;
  };
  int asked = 0, answered = 0;
};

std::atomic<int> g_unpaired{0};  // an activate() or a deactivate() too many
std::atomic<int> g_positions{0}; // how often it was told where the song is
std::atomic<int> g_asked{0};    // requests the host took
std::atomic<int> g_answered{0}; // and answers it brought back, in order, to who asked
std::atomic<int> g_misplaced{0}; // work() on the audio thread, or for another instance

/** Something that takes a while to make, as a plugin's tables do. */
struct Planning {
  explicit Planning(int milliseconds) {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
  }
};

LV2_Handle lv2Instantiate(const LV2_Descriptor*, double, const char* bundle,
                          const LV2_Feature* const* features) {
  const Planning one(1);
  auto* self = new Lv2;
  const auto find = [&](const char* uri) -> const LV2_Feature* {
    for (; *features; ++features)
      if (std::strcmp((*features)->URI, uri) == 0) return *features;
    return nullptr;
  };
  const LV2_Feature* const* const all = features;
  const auto feature = [&](const char* uri) {
    features = all;
    return find(uri);
  };
  const LV2_Feature* map = feature(LV2_URID__map);
  const LV2_Feature* unmap = feature(LV2_URID__unmap);
  const LV2_Feature* options = feature("http://lv2plug.in/ns/ext/options#options");
  const LV2_Feature* bounded = feature("http://lv2plug.in/ns/ext/buf-size#boundedBlockLength");
  const LV2_Feature* worker = feature("http://lv2plug.in/ns/ext/worker#schedule");
  if (!map || !unmap || !options || !bounded || !worker) return self;

  const auto* m = static_cast<const LV2_URID_Map*>(map->data);
  const auto* u = static_cast<const LV2_URID_Unmap*>(unmap->data);
  const char* const key = "http://lv2plug.in/ns/ext/buf-size#maxBlockLength";
  const LV2_URID longest = m->map(m->handle, key);
  const char* const back = u->unmap(u->handle, longest);
  bool good = back && std::strcmp(back, key) == 0 && !u->unmap(u->handle, 123456);

  int block = 0;
  for (auto* o = static_cast<const Lv2Option*>(options->data); o->key || o->value; ++o)
    if (o->key == longest && o->type == m->map(m->handle, LV2_ATOM__Int) && o->size == 4)
      std::memcpy(&block, o->value, 4);
  const std::string path = bundle;
  good = good && block == 64 && !path.empty() && path.back() == '/';

  self->note = m->map(m->handle, "urn:test:note");
  self->sequence = m->map(m->handle, LV2_ATOM__Sequence);
  self->object = m->map(m->handle, LV2_ATOM__Object);
  self->schedule = static_cast<const Lv2Schedule*>(worker->data);
  self->promised = good;
  return self;
}

int lv2Work(LV2_Handle handle, Lv2Respond respond, void* to, uint32_t size, const void* data) {
  const Planning one(1);
  auto* self = static_cast<Lv2*>(handle);
  Lv2::Request request;
  if (size != sizeof(request)) return 1;
  std::memcpy(&request, data, size);
  if (request.from != self || std::this_thread::get_id() == self->runs) ++g_misplaced;
  return respond(to, size, data);
}
int lv2Response(LV2_Handle handle, uint32_t size, const void* data) {
  auto* self = static_cast<Lv2*>(handle);
  Lv2::Request request;
  if (size != sizeof(request)) return 1;
  std::memcpy(&request, data, size);
  if (request.from == self && request.number == self->answered++) ++g_answered;
  return 0;
}
const void* lv2Extension(const char* uri) {
  static const Lv2WorkerFace face = {lv2Work, lv2Response, nullptr};
  return std::strcmp(uri, "http://lv2plug.in/ns/ext/worker#interface") == 0 ? &face : nullptr;
}
void lv2Connect(LV2_Handle self, uint32_t port, void* data) {
  if (port < 13) static_cast<Lv2*>(self)->port[port] = data;
}
/** False if the host has not laid the two ports out as it should. */
bool lv2Echo(Lv2* self) {
  const auto* in = static_cast<const LV2_Atom_Sequence*>(self->port[7]);
  auto* out = static_cast<LV2_Atom_Sequence*>(self->port[8]);
  if (!in || !out || in->atom.type != self->sequence) return false;
  const uint32_t room = out->atom.size;
  uint32_t used = sizeof(LV2_Atom_Sequence_Body);
  const auto* from = reinterpret_cast<const uint8_t*>(&in->body);
  auto* to = reinterpret_cast<uint8_t*>(&out->body);
  for (uint32_t at = used; at + sizeof(LV2_Atom_Event) <= in->atom.size;) {
    const auto* e = reinterpret_cast<const LV2_Atom_Event*>(from + at);
    const uint32_t size = (uint32_t) sizeof(LV2_Atom_Event) + ((e->body.size + 7u) & ~7u);
    if (e->body.type == self->object) ++g_positions;
    if (e->body.type == self->note && used + size <= room) {
      std::memcpy(to + used, e, size);
      used += size;
      ++self->heard;
    }
    at += size;
  }
  out->atom.type = self->sequence;
  out->atom.size = used;
  out->body.unit = out->body.pad = 0;
  // A half before any note, which is what the meter of the other formats reads.
  if (auto* meter = static_cast<float*>(self->port[10])) *meter = 0.5f + (float) self->heard;
  return room >= 20000 - sizeof(LV2_Atom);
}
void lv2Run(LV2_Handle self, uint32_t frames) {
  float* p[7];
  for (int i = 0; i < 7; ++i) p[i] = static_cast<float*>(static_cast<Lv2*>(self)->port[i]);
  auto* me = static_cast<Lv2*>(self);
  const auto* level = static_cast<const float*>(me->port[9]);
  if (auto* late = static_cast<float*>(me->port[12])) *late = level ? *level * 100.0f : 0.0f;
  bool promised = me->promised && p[6] != nullptr;
  if (me->promised && !lv2Echo(me)) promised = false;
  if (me->schedule) {
    me->runs = std::this_thread::get_id();
    const Lv2::Request request = {me, me->asked};
    if (me->schedule->schedule(me->schedule->handle, sizeof(request), &request) == 0) {
      ++me->asked;
      ++g_asked;
    }
  }
  for (uint32_t i = 0; promised && i < frames; ++i)
    if (p[6][i] != 0.0f) promised = false;
  const float* key[2] = {p[1], p[2]};
  float* extra[2] = {p[4], p[5]};
  run(p[0], key, p[3], extra, frames, promised);
}
void lv2Activate(LV2_Handle self) {
  auto* me = static_cast<Lv2*>(self);
  if (me->active) ++g_unpaired;
  me->active = true;
}
void lv2Deactivate(LV2_Handle self) {
  auto* me = static_cast<Lv2*>(self);
  if (!me->active) ++g_unpaired;
  me->active = false;
}
void lv2Cleanup(LV2_Handle self) {
  if (static_cast<Lv2*>(self)->active) ++g_unpaired;
  const Planning one(1);
  delete static_cast<Lv2*>(self);
}

const LV2_Descriptor kLv2 = {"urn:test:stranger", lv2Instantiate, lv2Connect, lv2Activate,
                             lv2Run,              lv2Deactivate,  lv2Cleanup, lv2Extension};

// ── And its interface ────────────────────────────────────────────────────────
//
// It draws nothing, and gives back the window it was given as its own, so it
// opens where there is no display. It has a list of what it was promised, and
// on its first idle() does what somebody with a mouse would.

#define STRANGER_UI "http://lv2plug.in/ns/extensions/ui#"

using UiWrite = void (*)(void* controller, uint32_t port, uint32_t size, uint32_t protocol,
                         const void* data);
struct UiDescriptor {
  const char* uri;
  void* (*instantiate)(const UiDescriptor*, const char* plugin, const char* bundle, UiWrite, void*,
                       void** widget, const LV2_Feature* const*);
  void (*cleanup)(void*);
  void (*portEvent)(void*, uint32_t port, uint32_t size, uint32_t format, const void*);
  const void* (*extension)(const char*);
};
struct UiTouch {
  void* handle;
  void (*touch)(void* handle, uint32_t port, bool grabbed);
};
struct UiPortMap {
  void* handle;
  uint32_t (*index)(void* handle, const char* symbol);
};
struct UiDataAccess {
  const void* (*data)(const char* uri);
};
struct UiIdle {
  int (*idle)(void*);
};

struct Ui {
  UiWrite write;
  void* controller;
  const UiTouch* touch;
  uint32_t atoms, level;
  LV2_URID transfer, note;
  bool played = false;
};

std::atomic<int> g_uiOpen{0};
std::atomic<int> g_uiKept{0};   // openings at which every promise was kept
std::atomic<int> g_uiScale{0};  // in percent, as last told
std::atomic<int> g_uiEchoes{0}; // its own notes, back from the plugin and whole
std::atomic<int> g_uiMeter{-1}; // the last it was told

void* uiInstantiate(const UiDescriptor*, const char* plugin, const char*, UiWrite write,
                    void* controller, void** widget, const LV2_Feature* const* features) {
  const auto feature = [&](const char* uri) -> const LV2_Feature* {
    for (auto* f = features; *f; ++f)
      if (std::strcmp((*f)->URI, uri) == 0) return *f;
    return nullptr;
  };
  const auto data = [&](const char* uri) {
    const LV2_Feature* f = feature(uri);
    return f ? f->data : nullptr;
  };
  const auto* map = static_cast<const LV2_URID_Map*>(data(LV2_URID__map));
  const auto* touch = static_cast<const UiTouch*>(data(STRANGER_UI "touch"));
  const auto* ports = static_cast<const UiPortMap*>(data(STRANGER_UI "portMap"));
  const auto* option = static_cast<const Lv2Option*>(data("http://lv2plug.in/ns/ext/options#options"));
  const auto* access = static_cast<const UiDataAccess*>(data("http://lv2plug.in/ns/ext/data-access"));
  const auto* instance = static_cast<const Lv2*>(data("http://lv2plug.in/ns/ext/instance-access"));
  if (!map || !touch || !ports || !option || !access || !instance) return nullptr;

  const auto id = [&](const char* uri) { return map->map(map->handle, uri); };
  float rate = 0.0f, update = 0.0f, scale = 0.0f;
  for (; option->key || option->value; ++option) {
    if (option->type != id(LV2_ATOM__Float) || option->size != 4) continue;
    if (option->key == id("http://lv2plug.in/ns/ext/parameters#sampleRate"))
      std::memcpy(&rate, option->value, 4);
    if (option->key == id(STRANGER_UI "updateRate")) std::memcpy(&update, option->value, 4);
    if (option->key == id(STRANGER_UI "scaleFactor")) std::memcpy(&scale, option->value, 4);
  }
  g_uiScale = (int) (scale * 100.0f + 0.5f);
  // One map for both halves, or an atom from one is nonsense to the other.
  if (std::strcmp(plugin, kLv2.URI) == 0 && feature(STRANGER_UI "idleInterface") &&
      data(STRANGER_UI "parent") && rate == 48000.0f && update > 0.0f &&
      instance->note == id("urn:test:note") && access->data == lv2Extension &&
      ports->index(ports->handle, "atoms") == 7 && ports->index(ports->handle, "level") == 9 &&
      ports->index(ports->handle, "no such port") == ~0u)
    ++g_uiKept;
  ++g_uiOpen;
  *widget = data(STRANGER_UI "parent");
  return new Ui{write, controller, touch, 7, 9, id(LV2_ATOM__eventTransfer), instance->note};
}
void uiCleanup(void* ui) {
  --g_uiOpen;
  delete static_cast<Ui*>(ui);
}
uint8_t noteByte(uint32_t i) { return (uint8_t) (i * 7u + (i >> 8)); }
void uiPortEvent(void* handle, uint32_t port, uint32_t size, uint32_t format, const void* data) {
  const auto* ui = static_cast<const Ui*>(handle);
  if (port == 10 && format == 0 && size == 4) {
    float v = 0.0f;
    std::memcpy(&v, data, 4);
    g_uiMeter = (int) v;
  }
  if (port != 8 || format != ui->transfer || size != sizeof(Lv2Note)) return;
  const auto* note = static_cast<const Lv2Note*>(data);
  bool whole = note->atom.type == ui->note && note->atom.size == sizeof(note->bytes);
  for (uint32_t i = 0; whole && i < sizeof(note->bytes); ++i) whole = note->bytes[i] == noteByte(i);
  if (whole) ++g_uiEchoes;
}
int uiIdle(void* handle) {
  auto* ui = static_cast<Ui*>(handle);
  if (ui->played) return 0;
  ui->played = true;
  const float level = 0.5f;
  ui->touch->touch(ui->touch->handle, ui->level, true);
  ui->write(ui->controller, ui->level, 4, 0, &level);
  ui->touch->touch(ui->touch->handle, ui->level, false);
  static Lv2Note note;
  note.atom.size = sizeof(note.bytes);
  note.atom.type = ui->note;
  for (uint32_t i = 0; i < sizeof(note.bytes); ++i) note.bytes[i] = noteByte(i);
  ui->write(ui->controller, ui->atoms, sizeof(note), ui->transfer, &note);
  // And one that says it is longer than it is.
  LV2_Atom liar{100000, ui->note};
  ui->write(ui->controller, ui->atoms, sizeof(liar), ui->transfer, &liar);
  return 0;
}
const void* uiExtension(const char* uri) {
  static const UiIdle face = {uiIdle};
  return std::strcmp(uri, STRANGER_UI "idleInterface") == 0 ? &face : nullptr;
}
const UiDescriptor kUi = {"urn:test:stranger#ui", uiInstantiate, uiCleanup, uiPortEvent,
                          uiExtension};

} // namespace

extern "C" {
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
extern const clap_plugin_entry_t clap_entry = {CLAP_VERSION, clapInit, clapDeinit, clapGetFactory};
}

STRANGER_EXPORT Steinberg_IPluginFactory* GetPluginFactory() {
  ++g_owed;
  return &vst3Factory;
}
STRANGER_EXPORT int stranger_owed() { return g_owed; }
STRANGER_EXPORT int stranger_page() { return g_page; }
STRANGER_EXPORT int stranger_hidden() { return g_hidden; }
STRANGER_EXPORT int stranger_restarts() { return g_restarts; }
STRANGER_EXPORT int stranger_modules() { return g_modules; }
STRANGER_EXPORT int stranger_active() { return g_active; }
STRANGER_EXPORT void stranger_presets(const char* folder) { g_presetFolder = folder; }
STRANGER_EXPORT int stranger_misread() { return g_misread; }
STRANGER_EXPORT int stranger_preset_read() { return g_presetRead; }
STRANGER_EXPORT int stranger_preset_loaded() { return g_presetLoaded; }
STRANGER_EXPORT void stranger_preset_said(int what) { presetSaid(what); }
STRANGER_EXPORT int stranger_faces() { return g_faces; }
STRANGER_EXPORT int stranger_face_wrong() { return g_faceWrong; }
STRANGER_EXPORT void stranger_note(int type, int channel, int key, int id) {
  clap_event_note_t& e = g_notes[g_noteCount++];
  e = clap_event_note_t{};
  e.header.size = sizeof(e);
  e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  e.header.type = (uint16_t) type;
  e.note_id = id;
  e.port_index = 0;
  e.channel = (int16_t) channel;
  e.key = (int16_t) key;
  e.velocity = 0.5;
}
STRANGER_EXPORT int stranger_refuse_start() { return g_refuseStart ^= 1; }
/** Its window is gone, and it says so. */
STRANGER_EXPORT int stranger_lose_face() {
  const auto* gui =
      static_cast<const clap_host_gui_t*>(g_clapHost->get_extension(g_clapHost, CLAP_EXT_GUI));
  g_faceLost = true;
  gui->closed(g_clapHost, true);
  return 1;
}
STRANGER_EXPORT int stranger_asked() { return g_asked; }
STRANGER_EXPORT int stranger_answered() { return g_answered; }
STRANGER_EXPORT int stranger_misplaced() { return g_misplaced; }
STRANGER_EXPORT int stranger_unpaired() { return g_unpaired; }
STRANGER_EXPORT int stranger_positions() { return g_positions; }
STRANGER_EXPORT int stranger_ui_open() { return g_uiOpen; }
STRANGER_EXPORT int stranger_ui_kept() { return g_uiKept; }
STRANGER_EXPORT int stranger_ui_scale() { return g_uiScale; }
STRANGER_EXPORT int stranger_ui_echoes() { return g_uiEchoes; }
STRANGER_EXPORT int stranger_ui_meter() { return g_uiMeter; }
STRANGER_EXPORT const UiDescriptor* lv2ui_descriptor(uint32_t index) {
  return index == 0 ? &kUi : nullptr;
}
STRANGER_EXPORT const LV2_Descriptor* lv2_descriptor(uint32_t index) {
  return index == 0 ? &kLv2 : nullptr;
}
// Whatever the platform calls them. One start and one stop, however many
// plugins are open in between.
static bool start() {
  if (g_modules++ > 0) ++g_restarts;
  return true;
}
static bool stop() {
  --g_modules;
  return true;
}
STRANGER_EXPORT bool ModuleEntry(void*) { return start(); }
STRANGER_EXPORT bool ModuleExit() { return stop(); }
STRANGER_EXPORT bool InitDll() { return start(); }
STRANGER_EXPORT bool ExitDll() { return stop(); }
// Theirs keeps what it is given and looks in it for its own files.
static bool g_hasBundle = false;
STRANGER_EXPORT int stranger_has_bundle() { return g_hasBundle ? 1 : 0; }
STRANGER_EXPORT bool bundleEntry(void* bundle) {
  g_hasBundle = bundle != nullptr;
  return start();
}
STRANGER_EXPORT bool bundleExit() { return stop(); }
