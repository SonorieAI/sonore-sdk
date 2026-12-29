// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a CLAP factory preset lands on every parameter, at once.
//
// clap_plugin_params: after "loading a preset" the plugin calls the host's
// params->rescan(CLAP_PARAM_RESCAN_VALUES), and get_value() answers for the
// new values from then on. The wrapper pushed each value through the UI
// event queue instead -- 255 events deep, its push unchecked -- so a plugin
// with more parameters than that lost the rest, and get_value() kept
// answering with the old values until something drained the queue.
//
// A probe with 300 parameters and one preset, compiled in so its CLAP entry
// can be driven directly. Its DSP can keep its parameters in an
// AudioProcessorValueTreeState and save that, as one ported from a framework
// that has them there does.
#define SONORE_NUM_PARAMS 300

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <memory>

#include <sonore/dsp.h>
#include <sonore/value_tree_state.h>

/** What the probe's saveState hands back: nothing, the tree's copyState(), or
 *  that nested in a bag of its own. */
enum class Keeps { Nothing, Tree, NestedTree };
static Keeps g_keeps = Keeps::Nothing;

static sonore::AudioProcessorValueTreeState::ParameterLayout probeLayout() {
  sonore::AudioProcessorValueTreeState::ParameterLayout layout;
  for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
    const std::string id = "p" + std::to_string(i);
    layout.add(std::make_unique<sonore::AudioParameterFloat>(id, id, 0.0f, 1.0f, 0.0f));
  }
  return layout;
}

struct SonoreDsp {
  sonore::AudioProcessorValueTreeState tree{nullptr, "PROBE", probeLayout()};
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float* p) { tree.updateFromHost(p, SONORE_NUM_PARAMS); }
  void saveState(sonore::StateBag& bag) const {
    if (g_keeps == Keeps::Tree) bag = tree.copyState();
    if (g_keeps != Keeps::NestedTree) return;
    std::vector<uint8_t> bytes;
    tree.copyState().serialise(bytes);
    bag.setBytes("tree", bytes.data(), bytes.size());
  }
  void loadState(const sonore::StateBag& bag) {
    if (g_keeps == Keeps::Tree) tree.replaceState(bag);
    const std::vector<uint8_t>* bytes = bag.getBytes("tree");
    sonore::StateBag nested;
    if (bytes && nested.deserialise(bytes->data(), bytes->size())) tree.replaceState(nested);
  }
};

#include <sonore/plugin.h>
#include <sonore/presets.h>

static sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS];
static char g_ids[SONORE_NUM_PARAMS][8];
static float g_presetValues[SONORE_NUM_PARAMS];
static sonore::Preset kPresets[1] = {{"All up", g_presetValues, SONORE_NUM_PARAMS}};
static const bool g_tableBuilt = [] {
  for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
    std::snprintf(g_ids[i], sizeof(g_ids[i]), "p%d", i);
    kParamTable[i].id = g_ids[i];
    kParamTable[i].label = g_ids[i];
    kParamTable[i].minValue = 0.0f;
    kParamTable[i].maxValue = 1.0f;
    kParamTable[i].defaultValue = 0.0f;
    g_presetValues[i] = 0.5f + 0.001f * (float) (i % 100);
  }
  // Longer than CLAP has room for, in characters of three bytes.
  static std::string label = "p3 x", group = "g";
  for (int i = 0; i < 400; ++i) group += "\xE3\x82\xB3";
  for (int i = 0; i < 90; ++i) label += "\xE3\x82\xB3";
  kParamTable[3].label = label.c_str();
  for (int i = 0; i < 16; ++i) kParamTable[i].group = group.c_str();
  return true;
}();

static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.clappreset",
    "Sonore CLAP Preset Probe",
    "Sonorie",
    "1.0.0",
    "Three hundred parameters and one preset.",
    "https://sonorie.com",
    false,
    kParamTable,
    SONORE_NUM_PARAMS,
    kPresets,
    1,
    "utility",
};

#include <sonore/clap_wrapper.h>
#include <sonore/gfx/value_tree_state_attachments.h>

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

namespace {
int g_rescans = 0;
void hostRescan(const clap_host_t*, clap_param_rescan_flags flags) {
  if (flags & CLAP_PARAM_RESCAN_VALUES) ++g_rescans;
}
void hostClear(const clap_host_t*, clap_id, clap_param_clear_flags) {}
void hostRequestFlush(const clap_host_t*) {}
const clap_host_params_t kHostParams = {hostRescan, hostClear, hostRequestFlush};
const void* hostGetExtension(const clap_host_t*, const char* id) {
  return std::strcmp(id, CLAP_EXT_PARAMS) == 0 ? &kHostParams : nullptr;
}
void hostRequest(const clap_host_t*) {}
const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "com.sonorie.clap-preset-test", "Sonorie",
                           "",                "1.0",   hostGetExtension,             hostRequest,
                           hostRequest,       hostRequest};
} // namespace

static void silentBlock(const clap_plugin_t* plugin) {
  static float left[256], right[256];
  float* channels[2] = {left, right};
  clap_audio_buffer_t audio{};
  audio.data32 = channels;
  audio.channel_count = 2;
  const clap_input_events_t in{nullptr, [](const clap_input_events_t*) { return 0u; },
                               [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; }};
  const clap_output_events_t out{nullptr, [](const clap_output_events_t*, const clap_event_header_t*) { return true; }};
  clap_process_t block{};
  block.frames_count = 256;
  block.audio_inputs = block.audio_outputs = &audio;
  block.audio_inputs_count = block.audio_outputs_count = 1;
  block.in_events = &in;
  block.out_events = &out;
  plugin->process(plugin, &block);
}

/** A DSP that saves its parameters again, in a tree: the preset it is on is
 *  modified when the user has changed something, and not before. */
static void testSavedTree(const clap_plugin_t* plugin, Keeps keeps, const std::string& how) {
  using namespace sonore::clapwrap;
  g_keeps = keeps;
  Instance* inst = self(plugin);
  const auto load = [&](const std::vector<uint8_t>& session) {
    size_t at = 0;
    const bool ok = loadStateBody(inst, [&](void* to, size_t size) -> size_t {
      const size_t n = (std::min)(size, session.size() - at);
      if (n > 0) std::memcpy(to, session.data() + at, n);
      at += n;
      return n;
    });
    silentBlock(plugin);
    return ok && inst->presets.currentName() == "All up";
  };
  for (int i = 0; i < SONORE_NUM_PARAMS; ++i) inst->params[i] = 0.0f;
  inst->dsp.tree.state.clear();
  silentBlock(plugin);
  std::string why;
  check(inst->presets.load(0, &why) && !inst->presets.isDirty(), (how + ": a factory preset loads").c_str());
  silentBlock(plugin);
  check(!inst->presets.isDirty(), "...and a block later, untouched, it is not modified");

  std::vector<uint8_t> session;
  check(captureStateBlob(inst, session) && load(session) && !inst->presets.isDirty(),
        "...nor is the session saved then");
  // The hash a session has from before the tree's copies were left out of it:
  // FNV-1a over the values, then the bag, which is the blob's tail.
  const size_t bagAt = stateBagAt(session);
  uint64_t before = 1469598103934665603ull;
  const auto mix = [&before](const uint8_t* bytes, size_t n) {
    for (size_t i = 0; i < n; ++i) before = (before ^ bytes[i]) * 1099511628211ull;
  };
  mix(session.data() + sizeof(StateHeader), 4 * (size_t) SONORE_NUM_PARAMS);
  mix(session.data() + bagAt, session.size() - bagAt);
  std::memcpy(session.data() + bagAt - 8, &before, 8);
  check(load(session) && !inst->presets.isDirty(), "...nor one an earlier build saved unmodified");
  ++before;
  std::memcpy(session.data() + bagAt - 8, &before, 8);
  check(load(session) && inst->presets.isDirty(), "...while one it saved modified stays so");

  check(inst->presets.load(0, &why), "...the preset again");
  inst->params[7] = 0.0f;
  check(inst->presets.isDirty(), "...a parameter moved: modified");
  check(inst->presets.load(0, &why), "...the preset again");
  silentBlock(plugin);
  inst->dsp.tree.state.setString("sample", "kick.wav");
  check(inst->presets.isDirty(), "...and so with anything else the tree holds");
  inst->dsp.tree.state.clear();
  g_keeps = Keeps::Nothing;
}

/** An editor that follows the parameters through a tree, with a listener that
 *  resets one when another moves, over a DSP whose loadState() leaves the tree
 *  alone. What is loaded has the one to be reset where it already is. */
static void testLinkedListener(const clap_plugin_t* plugin) {
  using namespace sonore::clapwrap;
  struct Resets : sonore::AudioProcessorValueTreeState::Listener {
    sonore::AudioProcessorValueTreeState* tree = nullptr;
    void parameterChanged(const std::string&, float) override { tree->setParameterValue(1, 0.0f); }
  } resets;
  g_keeps = Keeps::Nothing;
  Instance* inst = self(plugin);
  sonore::AudioProcessorValueTreeState tree(nullptr, "EDITOR", probeLayout());
  resets.tree = &tree;
  tree.addParameterListener("p0", &resets);
  inst->params[0] = g_presetValues[0];
  inst->params[1] = g_presetValues[1];
  std::vector<uint8_t> session;
  check(captureStateBlob(inst, session), "a session is saved");
  tree.connectToHost(sonore::gfx::hostLinkFrom(makeEditorHost(inst)));
  tree.syncFromHost();
  const auto moveOn = [&] { // p0 elsewhere, and p1 back where it was
    inst->params[0] = 0.25f;
    tree.syncFromHost();
    const bool reset = inst->params[1] == 0.0f;
    inst->params[1] = g_presetValues[1];
    tree.syncFromHost();
    return reset;
  };
  const auto kept = [&] {
    for (int tick = 0; tick < 3; ++tick) tree.syncFromHost();
    for (int i = 0; i < 2; ++i)
      if (inst->params[i] != g_presetValues[i] || tree.parameterAt(i)->rawValue().load() != g_presetValues[i]) return false;
    return true;
  };
  check(moveOn(), "a parameter the host moves resets another, through a listener");
  size_t at = 0;
  clap_istream_t stream{};
  stream.ctx = &at;
  static std::vector<uint8_t> bytes;
  bytes = session;
  stream.read = [](const clap_istream_t* s, void* to, uint64_t size) -> int64_t {
    size_t& from = *static_cast<size_t*>(s->ctx);
    const size_t n = (std::min)((size_t) size, bytes.size() - from);
    if (n > 0) std::memcpy(to, bytes.data() + from, n);
    from += n;
    return (int64_t) n;
  };
  const auto* state = static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
  check(state && state->load(plugin, &stream) && kept(), "a session loaded with the editor open does not");
  moveOn();
  const auto* presets =
      static_cast<const clap_plugin_preset_load_t*>(plugin->get_extension(plugin, CLAP_EXT_PRESET_LOAD));
  check(presets->from_location(plugin, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, "0") && kept(),
        "nor a preset the host loads");
  moveOn();
  std::string why;
  check(presetsOf(inst).load(0, &why) && kept(), "nor one from the preset bar");
}

/** What is left out is the tree's copy, and nothing that only looks like it. */
static void testWhatIsLeftOut() {
  using sonore::StateBag;
  const std::vector<float> values(SONORE_NUM_PARAMS, 0.25f);
  const auto same = [&](const StateBag& a, const StateBag& b) {
    return sonore::clapwrap::soundHashOf(values, a) == sonore::clapwrap::soundHashOf(values, b);
  };
  const auto bagOf = [](const char* key, double value, bool tree) {
    StateBag bag;
    if (tree) bag.setString("@type", "PROBE");
    bag.setDouble(key, value);
    return bag;
  };
  check(same(bagOf("param.p12", 0.1, true), bagOf("param.p12", 0.9, true)), "a tree's copy of a parameter is left out");
  check(!same(bagOf("param.p12", 0.1, false), bagOf("param.p12", 0.9, false)),
        "a plugin's own key of that name, with no tree, counts");
  check(!same(bagOf("param.p12x", 0.1, true), bagOf("param.p12x", 0.9, true)),
        "and so does one that is no parameter of ours");
  StateBag plain;
  plain.setString("expression", "tanh(x)");
  check(sonore::clapwrap::soundHashOf(values, plain) == sonore::clapwrap::wholeSoundHashOf(values, plain),
        "a bag with no tree in it hashes as it always did");
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── a CLAP factory preset with 300 parameters ──\n");
  (void) g_tableBuilt;
  check(clap_entry.init(""), "the entry initialises");
  const auto* factory =
      static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const clap_plugin_descriptor_t* desc = factory->get_plugin_descriptor(factory, 0);
  const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, desc->id);
  check(plugin && plugin->init(plugin), "the probe instantiates");
  if (!plugin) return 1;
  plugin->activate(plugin, 48000.0, 1, 256);

  const auto* params = static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
  const auto* presets =
      static_cast<const clap_plugin_preset_load_t*>(plugin->get_extension(plugin, CLAP_EXT_PRESET_LOAD));
  // 300 of its own, and the bypass the wrapper adds.
  check(params && presets && params->count(plugin) >= 300, "it has 300 parameters and preset-load");
  if (!params || !presets) return 1;
  g_rescans = 0;
  check(presets->from_location(plugin, CLAP_PRESET_DISCOVERY_LOCATION_PLUGIN, nullptr, "0"),
        "the factory preset loads");

  // Read back straight away: no flush, no process() in between.
  int right = 0;
  for (uint32_t i = 0; i < params->count(plugin); ++i) {
    clap_param_info_t info{};
    double value = -1.0;
    if (!params->get_info(plugin, i, &info) || info.name[0] != 'p') continue; // the bypass
    const int k = std::atoi(info.name + 1);
    if (k >= 0 && k < SONORE_NUM_PARAMS && params->get_value(plugin, info.id, &value) &&
        std::fabs(value - (double) g_presetValues[k]) < 1e-6)
      ++right;
  }
  char line[200];
  std::snprintf(line, sizeof(line), "get_value answers with the preset straight away, for every "
                "parameter (%d of 300)", right);
  check(right == 300, line);
  {
    const auto whole = [](const char* text, size_t size) {
      const size_t n = std::strlen(text);
      return n + 4 >= size && n < size && sonore::StateBag::isUtf8Text((const uint8_t*) text, n);
    };
    clap_param_info_t info{};
    clap_remote_controls_page_t page{};
    check(params->get_info(plugin, 3, &info) && whole(info.name, sizeof(info.name)) &&
              whole(info.module, sizeof(info.module)),
          "a parameter's name and group too long for CLAP end on a whole character");
    const auto* pages =
        static_cast<const clap_plugin_remote_controls_t*>(plugin->get_extension(plugin, CLAP_EXT_REMOTE_CONTROLS));
    check(pages && pages->get(plugin, 0, &page) && whole(page.section_name, sizeof(page.section_name)) &&
              whole(page.page_name, sizeof(page.page_name)),
          "...and so does the name of a page of controls");
  }
  std::snprintf(line, sizeof(line), "and the host is asked to rescan the values (%d time(s))",
                g_rescans);
  check(g_rescans >= 1, line);

  // An update may leave a preset with no name at all. The one a session was
  // saved on is looked for by name, and a null one ended the program.
  {
    sonore::clapwrap::Instance* inst = sonore::clapwrap::self(plugin);
    std::vector<uint8_t> session;
    const bool saved = sonore::clapwrap::captureStateBlob(inst, session);
    kPresets[0].name = nullptr;
    size_t at = 0;
    const bool loaded = sonore::clapwrap::loadStateBody(inst, [&](void* to, size_t size) -> size_t {
      const size_t n = (std::min)(size, session.size() - at);
      if (n > 0) std::memcpy(to, session.data() + at, n);
      at += n;
      return n;
    });
    kPresets[0].name = "All up";
    check(saved && loaded && inst->presets.currentName() == "All up" && inst->presets.currentIndex() == -1,
          "a session on a preset that has no name now opens, and is in no row of the list");
  }

  // A descriptor that declares more parameters than the arrays hold -- which
  // a release build loads. applyPreset writes one value per DECLARED
  // parameter, and every wrapper array is SONORE_NUM_PARAMS long: loading one
  // of its presets wrote past the end, in the discovery provider and in
  // VST3's program change. The helper every one of them now goes through
  // refuses it, and writes nothing.
  {
    sonore::PluginDescriptor declared = kDesc;
    declared.numParams = 6; // the first six rows of the table
    static const float kSix[6] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
    static const sonore::Preset kSixPreset[1] = {{"Six", kSix, 6}};
    declared.presets = kSixPreset;
    declared.numPresets = 1;
    float room[2 + 4] = {-1.0f, -1.0f, -7.0f, -7.0f, -7.0f, -7.0f}; // two to fill, four past the end
    const bool refused = !sonore::clapwrap::factoryPresetValues(declared, 0, room, 2);
    check(refused && room[0] == -1.0f && room[1] == -1.0f && room[2] == -7.0f && room[5] == -7.0f,
          "a preset for more parameters than the array holds is refused, and nothing is written");
    float whole[6] = {};
    check(sonore::clapwrap::factoryPresetValues(declared, 0, whole, 6) && whole[5] == 0.6f,
          "...and the same preset into an array that holds it is applied");
  }

  testSavedTree(plugin, Keeps::Tree, "a DSP that saves its parameter tree");
  testSavedTree(plugin, Keeps::NestedTree, "one that nests it in a bag of its own");
  testWhatIsLeftOut();
  testLinkedListener(plugin);

  plugin->deactivate(plugin);
  plugin->destroy(plugin);
  clap_entry.deinit();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE CLAP PRESET PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
