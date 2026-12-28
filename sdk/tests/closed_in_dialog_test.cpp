// SPDX-License-Identifier: Apache-2.0
// A file dialog runs the host's message loop, and what the host does in it
// may be to remove the plugin that asked. The answer then has nowhere to go:
// it was handed to a DSP that had been destroyed. No dialog opens here; what
// answers in its place removes the plugin first.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

static int g_living = 0, g_loaded = 0, g_loadedByTheDead = 0;

struct SonoreDsp {
  SonoreDsp() { ++g_living; }
  ~SonoreDsp() { --g_living; }
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
  void loadFile(const char*, const char* path) {
    if (g_living == 0) ++g_loadedByTheDead;
    else if (std::strcmp(path, "/a/kick.wav") == 0) ++g_loaded;
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"gain", "Gain", "", 0.0f, 1.0f, 0.5f, 0}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.closed-in-dialog";
  d.name = "Closed";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#include <sonore/lv2_wrapper.h>
#include <sonore/lv2_ui.h>
#include <sonore/gfx/preset_bar.h>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static const void* noExtension(const clap_host_t*, const char*) { return nullptr; }
static void nothing(const clap_host_t*) {}
static const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "test", "Sonorie", "", "1.0", noExtension, nothing, nothing, nothing};

static const clap_plugin_t* g_clap = nullptr;
static Steinberg_Vst_IComponent* g_vst3 = nullptr;

static std::string justAnswer(const std::string&) { return "/a/kick.wav"; }
static int g_dialogs = 0;
static std::string askAgainThenAnswer(const std::string&) {
  BridgeMessage again;
  again.kind = BridgeMessage::Kind::ChooseFile;
  again.purpose = "sample";
  if (++g_dialogs == 1) clapwrap::chooseFileForPage(clapwrap::self(g_clap), again);
  return "/a/kick.wav";
}
#if defined(SONORE_LV2_UI) // where the headers its window needs are
static lv2ui::page::UiInstance* g_lv2 = nullptr;
static std::string askLv2AgainThenClose(const std::string&) {
  BridgeMessage again;
  again.kind = BridgeMessage::Kind::ChooseFile;
  if (++g_dialogs == 1) lv2ui::page::chooseFileForPage(g_lv2, again);
  lv2ui::page::cleanup(g_lv2);
  return "/a/kick.wav";
}
#endif
static std::string hideThenAnswer(const std::string&) {
  clapwrap::self(g_clap)->guiHiddenAtMs = 1;
  return "/a/kick.wav";
}
static std::string removeThenAnswer(const std::string&) {
  if (g_clap) g_clap->destroy(g_clap);
  if (g_vst3) {
    g_vst3->lpVtbl->terminate(g_vst3);
    g_vst3->lpVtbl->release(g_vst3);
  }
  g_clap = nullptr;
  g_vst3 = nullptr;
  return "/a/kick.wav";
}

static void count(const char* what, bool removed) {
  char line[160];
  std::snprintf(line, sizeof(line), removed ? "%s: removed while the dialog is up, it is handed nothing" : "%s: the file reaches the plugin", what);
  check(removed ? g_living == 0 && g_loaded == 0 && g_loadedByTheDead == 0 : g_loaded == 1, line);
  g_loaded = g_loadedByTheDead = 0;
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── the plugin removed while its file dialog is up ──\n");
  BridgeMessage ask;
  ask.kind = BridgeMessage::Kind::ChooseFile;
  ask.purpose = "sample";
  ask.mode = "open";

  clap_entry.init("");
  const auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  g_clap = factory->create_plugin(factory, &kHost, factory->get_plugin_descriptor(factory, 0)->id);
  g_clap->init(g_clap);
  FileDialog::standIn() = justAnswer;
  clapwrap::chooseFileForPage(clapwrap::self(g_clap), ask);
  count("CLAP", false);
  FileDialog::standIn() = askAgainThenAnswer;
  clapwrap::chooseFileForPage(clapwrap::self(g_clap), ask);
  check(g_dialogs == 1 && g_loaded == 1, "CLAP: asked again while the dialog is up, there is one dialog and one answer");
  clapwrap::chooseFileForPage(clapwrap::self(g_clap), ask);
  check(g_dialogs == 2 && g_loaded == 2, "...and another once it has closed");
  g_loaded = 0;
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
  FileDialog::standIn() = hideThenAnswer;
  clapwrap::chooseFileForPage(clapwrap::self(g_clap), ask);
  check(clapwrap::self(g_clap)->pageOwed == fileAnswerScript("sample", "/a/kick.wav") && g_loaded == 1,
        "CLAP: hidden while the dialog is up, the page's answer is kept for it");
  clapwrap::self(g_clap)->guiHiddenAtMs = 0;
  g_loaded = 0;
#endif
  FileDialog::standIn() = removeThenAnswer;
  clapwrap::chooseFileForPage(clapwrap::self(g_clap), ask);
  count("CLAP", true);
  // The same from the page's preset menu.
  for (const std::string action : {"import", "export"}) {
    g_clap = factory->create_plugin(factory, &kHost, factory->get_plugin_descriptor(factory, 0)->id);
    g_clap->init(g_clap);
    const std::string json = "{\"type\":\"userPreset\",\"action\":\"" + action + "\"}";
    clapwrap::userPresetFromPage(clapwrap::self(g_clap), parseBridgeMessage(json.c_str()));
    check(g_clap == nullptr && g_living == 0, ("CLAP: removed while the dialog to " + action + " a preset is up, it is left alone").c_str());
  }
  clap_entry.deinit();

  Steinberg_IPluginFactory* classes = GetPluginFactory();
  Steinberg_PClassInfo info{};
  for (Steinberg_int32 i = 0; i < classes->lpVtbl->countClasses(classes); ++i)
    if (classes->lpVtbl->getClassInfo(classes, i, &info) == Steinberg_kResultOk &&
        std::strcmp(info.category, "Audio Module Class") == 0)
      break;
  void* object = nullptr;
  classes->lpVtbl->createInstance(classes, (Steinberg_FIDString) info.cid,
                                  (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, &object);
  g_vst3 = (Steinberg_Vst_IComponent*) object;
  check(g_vst3 != nullptr, "a VST3 is made");
  if (!g_vst3) return 1;
  g_vst3->lpVtbl->initialize(g_vst3, nullptr);
  vst3::Plugin* plugin = vst3::ownerOfComponent(g_vst3);
  FileDialog::standIn() = justAnswer;
  vst3::chooseFileForPage(plugin, ask);
  count("VST3", false);
  FileDialog::standIn() = removeThenAnswer;
  vst3::chooseFileForPage(plugin, ask);
  count("VST3", true);
  classes->lpVtbl->release(classes);
  FileDialog::standIn() = nullptr;

#if defined(SONORE_LV2_UI)
  g_lv2 = new lv2ui::page::UiInstance;
  g_dialogs = 0;
  FileDialog::standIn() = askLv2AgainThenClose;
  lv2ui::page::chooseFileForPage(g_lv2, ask); // deletes it
  check(g_dialogs == 1, "LV2: asked again while the dialog is up there is one, and its interface may be closed under it");
  FileDialog::standIn() = nullptr;
#endif

  // The native editor's preset bar asks too. What it did next read the bar.
  for (int saving = 0; saving < 2; ++saving) {
    PresetManager presets;
    auto bar = std::make_unique<gfx::PresetBar>();
    bar->setManager(&presets);
    bar->chooseFile = [&bar](bool, const std::string&) {
      auto gone = std::move(bar);
      return std::string("/a/none.sonorepreset");
    };
    gfx::PresetBar* const b = bar.get();
    if (saving) b->exportCurrent();
    else b->importFile();
    check(bar == nullptr, saving ? "a preset bar closed while it asks where to export" : "a preset bar closed while it asks what to import");
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
