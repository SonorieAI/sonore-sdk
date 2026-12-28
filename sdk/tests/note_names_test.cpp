// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a drum kit's key names reaching a host's piano roll.
//
// Both wrappers are compiled into this test, and asked as a CLAP host asks
// (note-name) and as a VST3 host does (the pitch names of a program). A second
// kit has other names, and each host is told so once.
#define SONORE_BUILD_VST3 1
#define SONORE_NUM_PARAMS 1

#include <sonore/dsp.h>
#include <sonore/state_bag.h>

#include <string>

struct SonoreDsp {
  int kit = 0;
  bool dirty = false;
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) { ctx.main.clear(); }
  std::string noteName(int key) const {
    if (key == 36) return kit ? "808 Kick" : "Kick";
    if (key == 38) return "Caf\xE9"; // Latin-1, which no format takes
    if (key == 127) return std::string(254, 'a') + "\xC3\xA9"; // cut at 255 it would be half an e
    return "";
  }
  void saveState(sonore::StateBag& bag) const { bag.setInt("kit", kit); }
  void loadState(const sonore::StateBag& bag) { kit = (int) bag.getInt("kit", 0); }
  bool consumeStateDirty() {
    const bool was = dirty;
    dirty = false;
    return was;
  }
};

#include <sonore/plugin.h>
#include <sonore/presets.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"x", "X", "", 0.0f, 1.0f, 0.0f, 0}};
static const float kPresetValues[SONORE_NUM_PARAMS] = {0.5f};
static const sonore::Preset kPresetTable[] = {{"One", kPresetValues, 1}, {"Two", kPresetValues, 1}};

static sonore::PluginDescriptor makeDesc() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.notenames";
  d.name = "Sonore Note Names Probe";
  d.vendor = "Sonorie";
  d.description = "A kit with three names.";
  d.url = "https://sonorie.com";
  d.isInstrument = true;
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.presets = kPresetTable;
  d.numPresets = 2;
  d.category = "drum";
  return d;
}
static const sonore::PluginDescriptor kDesc = makeDesc();

#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>

#include <cstdio>
#include <cstring>
#include <vector>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

// ── A CLAP host ──────────────────────────────────────────────────────────────

static int g_clapChanged = 0;
static const clap_host_note_name_t kHostNames = {[](const clap_host_t*) { ++g_clapChanged; }};
static const void* hostExtension(const clap_host_t*, const char* id) {
  return std::strcmp(id, CLAP_EXT_NOTE_NAME) == 0 ? &kHostNames : nullptr;
}
static void hostNothing(const clap_host_t*) {}
static const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "note-names-test", "Sonorie", "", "1.0",
                                  hostExtension, hostNothing, hostNothing, hostNothing};

struct Bytes {
  std::vector<uint8_t> all;
  size_t at = 0;
};

static void testClap() {
  std::printf("CLAP\n");
  const auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, kDesc.id);
  check(plugin && plugin->init(plugin), "the plugin is made");
  const auto* names = static_cast<const clap_plugin_note_name_t*>(plugin->get_extension(plugin, CLAP_EXT_NOTE_NAME));
  const auto* state = static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
  check(names != nullptr, "it has note names");
  if (!names) return;
  SonoreDsp& dsp = clapwrap::self(plugin)->dsp;

  dsp.kit = 1;
  Bytes other;
  clap_ostream_t os{&other, [](const clap_ostream_t* s, const void* data, uint64_t n) -> int64_t {
                      auto* b = static_cast<Bytes*>(s->ctx);
                      b->all.insert(b->all.end(), (const uint8_t*) data, (const uint8_t*) data + n);
                      return (int64_t) n;
                    }};
  state->save(plugin, &os);
  dsp.kit = 0;
  clap_istream_t is{&other, [](const clap_istream_t* s, void* data, uint64_t n) -> int64_t {
                      auto* b = static_cast<Bytes*>(s->ctx);
                      const size_t take = (std::min)((size_t) n, b->all.size() - b->at);
                      std::memcpy(data, b->all.data() + b->at, take);
                      b->at += take;
                      return (int64_t) take;
                    }};
  state->load(plugin, &is);
  check(g_clapChanged == 0, "a host that never asked is not told that they changed");
  dsp.kit = 0;

  clap_note_name_t n{};
  check(names->count(plugin) == 3, "three of its keys have one");
  check(names->get(plugin, 0, &n) && n.key == 36 && std::string(n.name) == "Kick" && n.port == -1 && n.channel == -1,
        "the first is the kick, on every port and channel");
  check(names->get(plugin, 1, &n) && n.key == 38 && std::string(n.name) == "Caf\xEF\xBF\xBD", "the next is UTF-8 now");
  check(names->get(plugin, 2, &n) && n.key == 127 && std::string(n.name) == std::string(254, 'a'),
        "and one too long ends at a whole character");
  check(!names->get(plugin, 3, &n) && !names->get(plugin, 0xFFFFFFFFu, &n), "there is no fourth");

  other.at = 0;
  state->load(plugin, &is);
  check(g_clapChanged == 1 && names->get(plugin, 0, &n) && std::string(n.name) == "808 Kick",
        "a session with another kit: the host is told, and has its names");
  other.at = 0;
  state->load(plugin, &is);
  check(g_clapChanged == 1, "and not again for the same");
  dsp.kit = 0;
  dsp.dirty = true; // as after a file of its own
  const auto* params = static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
  params->flush(plugin, nullptr, nullptr);
  check(g_clapChanged == 2, "a kit the plugin loaded itself is told as well");
  plugin->destroy(plugin);
}

// ── A VST3 host ──────────────────────────────────────────────────────────────

static int g_listChanged = 0;
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE one(void*) { return 1; }
static Steinberg_Vst_IUnitHandlerVtbl g_unitVtbl = {
    [](void*, const Steinberg_TUID, void** o) -> Steinberg_tresult { *o = nullptr; return Steinberg_kNoInterface; },
    one, one,
    [](void*, Steinberg_Vst_UnitID) -> Steinberg_tresult { return Steinberg_kResultOk; },
    [](void*, Steinberg_Vst_ProgramListID, Steinberg_int32 program) -> Steinberg_tresult {
      if (program == -1) ++g_listChanged;
      return Steinberg_kResultOk;
    }};
static Steinberg_Vst_IUnitHandler g_units = {&g_unitVtbl};
static Steinberg_Vst_IComponentHandlerVtbl g_handlerVtbl = {
    [](void*, const Steinberg_TUID iid, void** o) -> Steinberg_tresult {
      const bool is = std::memcmp(iid, Steinberg_Vst_IUnitHandler_iid, sizeof(Steinberg_TUID)) == 0;
      *o = is ? (void*) &g_units : nullptr;
      return is ? Steinberg_kResultOk : Steinberg_kNoInterface;
    },
    one, one,
    [](void*, Steinberg_Vst_ParamID) -> Steinberg_tresult { return Steinberg_kResultOk; },
    [](void*, Steinberg_Vst_ParamID, Steinberg_Vst_ParamValue) -> Steinberg_tresult { return Steinberg_kResultOk; },
    [](void*, Steinberg_Vst_ParamID) -> Steinberg_tresult { return Steinberg_kResultOk; },
    [](void*, Steinberg_int32) -> Steinberg_tresult { return Steinberg_kResultOk; }};
static Steinberg_Vst_IComponentHandler g_handler = {&g_handlerVtbl};

static std::string narrow(const Steinberg_Vst_String128 wide) {
  std::string out;
  for (int i = 0; i < 128 && wide[i]; ++i) out += wide[i] < 128 ? (char) wide[i] : '?';
  return out;
}

static void testVst3() {
  std::printf("VST3\n");
  Steinberg_IPluginFactory* factory = GetPluginFactory();
  Steinberg_PClassInfo info{};
  factory->lpVtbl->getClassInfo(factory, 0, &info);
  Steinberg_Vst_IComponent* component = nullptr;
  factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                  (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &component);
  check(component != nullptr, "the plugin is made");
  if (!component) return;
  vst3::Plugin* plugin = vst3::ownerOfComponent(component);
  component->lpVtbl->initialize(component, nullptr);
  Steinberg_Vst_IUnitInfo* units = nullptr;
  Steinberg_Vst_IEditController* controller = nullptr;
  component->lpVtbl->queryInterface(component, Steinberg_Vst_IUnitInfo_iid, (void**) &units);
  component->lpVtbl->queryInterface(component, Steinberg_Vst_IEditController_iid, (void**) &controller);
  check(units && controller, "it has units and a controller");
  if (!units || !controller) return;
  controller->lpVtbl->setComponentHandler(controller, &g_handler);
  Steinberg_Vst_ProgramListInfo list{};
  units->lpVtbl->getProgramListInfo(units, 0, &list);
  check(units->lpVtbl->hasProgramPitchNames(units, list.id, 1) == Steinberg_kResultTrue &&
            units->lpVtbl->hasProgramPitchNames(units, list.id, 2) != Steinberg_kResultTrue &&
            units->lpVtbl->hasProgramPitchNames(units, list.id + 1, 0) != Steinberg_kResultTrue,
        "its programs have pitch names, and no others do");
  Steinberg_Vst_String128 wide{};
  check(units->lpVtbl->getProgramPitchName(units, list.id, 0, 36, wide) == Steinberg_kResultOk &&
            narrow(wide) == "Kick",
        "the kick's");
  check(units->lpVtbl->getProgramPitchName(units, list.id, 0, 37, wide) != Steinberg_kResultOk &&
            units->lpVtbl->getProgramPitchName(units, list.id, 0, -1, wide) != Steinberg_kResultOk,
        "a key without one says so");
  std::vector<uint8_t> blob;
  plugin->shared.dsp.kit = 1;
  clapwrap::captureStateBlob(&plugin->shared, blob);
  plugin->shared.dsp.kit = 0;
  vst3::applyStateBytes(plugin, blob);
  check(g_listChanged == 0, "a session's other kit is not told of from inside the host's call");
  controller->lpVtbl->getParamNormalized(controller, 0);
  controller->lpVtbl->getParamNormalized(controller, 0);
  check(g_listChanged == 1, "but at its next poll, once");
  check(units->lpVtbl->getProgramPitchName(units, list.id, 0, 36, wide) == Steinberg_kResultOk &&
            narrow(wide) == "808 Kick",
        "and it has the new names");
  units->lpVtbl->release(units);
  controller->lpVtbl->release(controller);
  component->lpVtbl->terminate(component);
  component->lpVtbl->release(component);
}

int main() {
  testClap();
  testVst3();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
