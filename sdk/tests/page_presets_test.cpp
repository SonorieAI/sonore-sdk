// SPDX-License-Identifier: Apache-2.0
// The user's own presets on a plugin's web page (sonore.onPresets and its
// calls), and the factory ones where the page is an LV2 interface:
//
//   - the messages a page sends, as the bridge's script writes them, and the
//     ones it must not get away with;
//   - what a plugin does with each, in CLAP and in VST3, and what the page is
//     told: nothing until it asks, the list once, the preset the sound is on
//     whenever that changes, and a reason when something could not be done;
//   - a factory preset picked on an LV2 page writes the plugin's ports;
//   - and the whole of it by a real page in a real editor: WebView2, WebKitGTK
//     where there is one and a display, and WebKit in a window never shown.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#define SONORE_NUM_PARAMS 3
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "", 0.0f, 1.0f, 0.5f, 0}, {"step", "Step", "", 0.0f, 100.0f, 0.0f, 0}, {"meter", "Meter", "", 0.0f, 1.0f, 0.0f, 0}};
static const float kLoud[SONORE_NUM_PARAMS] = {0.75f, 20.0f, 0.5f};
static const sonore::Preset kPresets[] = {{"Loud", kLoud, SONORE_NUM_PARAMS}};
static sonore::PluginDescriptor describe() {
  static sonore::ParamInfo params[SONORE_NUM_PARAMS] = {kParamTable[0], kParamTable[1], kParamTable[2]};
  params[2].readOnly = true;
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.page-presets";
  d.name = "Page Presets";
  d.vendor = "Test";
  d.params = params;
  d.numParams = SONORE_NUM_PARAMS;
  d.presets = kPresets;
  d.numPresets = 1;
  d.editor = sonore::EditorKind::Web;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

// A preset menu's whole life. Each step waits for what the one before it
// asked for, and says how far it came in the second parameter.
static const char kPage[] = R"HTML(<!doctype html><html><head><meta charset="utf-8"></head><body><script>
addEventListener('sonore:ready', function () {
  var step = 0, name = "Mine 'q' \u00e9 <\/script> \\";
  function go(n) { step = n; sonore.set(1, n); }
  sonore.onPresetError(function (why) {
    if (step === 3 && /already exists/.test(why)) { go(4); sonore.renameUserPreset(sonore.currentPreset.id, 'Two'); }
  });
  sonore.onPresets(function (list, on) {
    if (list !== sonore.userPresets || on !== sonore.currentPreset) return;
    if (step === 0 && list.length === 0 && on.kind === '') { go(1); sonore.set(0, 0.9); sonore.saveUserPreset(name); }
    else if (step === 1 && list.length === 1 && list[0].name === name && on.name === name && on.id === list[0].id &&
             on.kind === 'user' && Array.isArray(list[0].tags) && !on.modified) {
      go(2); sonore.set(0, 0.1); }
    else if (step === 2 && on.modified) { go(3); sonore.saveUserPreset(name); }
    else if (step === 4 && list[0].name === 'Two' && on.name === 'Two' && on.modified) { go(5); sonore.loadUserPreset(on.id); }
    else if (step === 5 && !on.modified && Math.abs(sonore.get(0) - 0.9) < 1e-3) { go(6); sonore.loadPreset(0); }
    else if (step === 6 && on.kind === 'factory' && on.index === 0 && on.name === 'Loud') {
      go(7); sonore.deleteUserPreset(list[0].id, true); }
    else if (step === 7 && list.length === 0) {
      go(8); sonore.onPresets(function (l, o) { if (step === 8 && o.kind === 'factory') { go(9); sonore.exportPreset(); sonore.importPreset(); } }); }
    else if (step === 9 && list.length === 1 && on.kind === 'user' && on.name === 'Loud') { go(10); sonore.duplicateUserPreset(on.id); }
    else if (step === 10 && list.length === 2 && list.some(function (p) { return p.name === 'Loud copy'; })) sonore.set(1, 99);
  });
});
</script></body></html>)HTML";
#define SONORE_UI_HTML kPage

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#include <sonore/lv2_wrapper.h>
#include <sonore/lv2_ui.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "temp_path.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#elif defined(SONORE_TEST_X11)
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <unistd.h>
#endif

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

static const void* noExtension(const clap_host_t*, const char*) { return nullptr; }
static void nothing(const clap_host_t*) {}
static const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "test", "Sonorie", "", "1.0", noExtension, nothing, nothing, nothing};

static bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

/** What the page is told of its presets over `ticks` of the editor's clock. */
static std::string told(clapwrap::Instance& inst, int ticks = 1) {
  std::string all;
  for (int i = 0; i < ticks; ++i) {
    const std::string js = clapwrap::uiTickScript(inst);
    const size_t at = js.find("window.sonore.__presets(");
    if (at != std::string::npos) all += js.substr(at, js.find(");", at) + 2 - at);
  }
  return all;
}

// What a host brings to an editor: a window, and time.
#if defined(SONORE_HAS_WEBVIEW_BACKEND) && (defined(_WIN32) || defined(__APPLE__) || defined(SONORE_TEST_X11))
#define SONORE_TEST_PAGES 1
#if defined(_WIN32)
static const char* openWindow(clap_window_t* window) {
  window->api = CLAP_WINDOW_API_WIN32;
  window->win32 = CreateWindowExW(0, L"STATIC", L"page presets test", WS_OVERLAPPEDWINDOW, 0, 0, 760, 520, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  return nullptr;
}
static void closeWindow(const clap_window_t& window) { DestroyWindow((HWND) window.win32); }
static bool hasEditor(const clap_window_t& window) { return GetWindow((HWND) window.win32, GW_CHILD) != nullptr; }
static void turn(clapwrap::Instance&) {
  MSG msg;
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  Sleep(5);
}
#elif defined(__APPLE__)
template <typename R, typename... A>
static R tell(id to, const char* what, A... args) {
  return reinterpret_cast<R (*)(id, SEL, A...)>(objc_msgSend)(to, sel_registerName(what), args...);
}
struct Frame { double x, y, w, h; };
static const char* openWindow(clap_window_t* window) {
  tell<id>((id) objc_getClass("NSApplication"), "sharedApplication");
  id made = tell<id, Frame, unsigned long, unsigned long, BOOL>(
      tell<id>((id) objc_getClass("NSWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:",
      Frame{100, 100, 760, 520}, 1ul, 2ul, NO);
  tell<void, BOOL>(made, "setReleasedWhenClosed:", NO);
  window->api = CLAP_WINDOW_API_COCOA;
  window->cocoa = (void*) tell<id>(made, "contentView");
  return nullptr;
}
static void closeWindow(const clap_window_t& window) { tell<void>(tell<id>((id) window.cocoa, "window"), "release"); }
static bool hasEditor(const clap_window_t& window) {
  return tell<unsigned long>(tell<id>((id) window.cocoa, "subviews"), "count") > 0;
}
static void turn(clapwrap::Instance&) { CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false); }
#else
static ::Display* g_display = nullptr;
static const char* openWindow(clap_window_t* window) {
  if (!dlopen("libwebkit2gtk-4.1.so.0", RTLD_LAZY) && !dlopen("libwebkit2gtk-4.0.so.37", RTLD_LAZY)) return "no WebKitGTK here";
  if (!g_display) g_display = XOpenDisplay(nullptr);
  if (!g_display) return "no display";
  window->api = CLAP_WINDOW_API_X11;
  window->x11 = XCreateSimpleWindow(g_display, DefaultRootWindow(g_display), 0, 0, 760, 520, 0, 0, 0);
  XMapWindow(g_display, window->x11);
  XSync(g_display, 0);
  return nullptr;
}
static void closeWindow(const clap_window_t& window) {
  XDestroyWindow(g_display, window.x11);
  XSync(g_display, 0);
}
static bool hasEditor(const clap_window_t& window) {
  ::Window root = 0, up = 0, *children = nullptr;
  unsigned count = 0;
  XSync(g_display, 0);
  XQueryTree(g_display, window.x11, &root, &up, &children, &count);
  if (children) XFree(children);
  return count > 0;
}
/** This host has no timers to give, so it runs GTK, as such a one has to. */
static void turn(clapwrap::Instance& inst) {
  inst.webview.pump();
  usleep(5000);
}
#endif
#endif

/** What the user would pick in the dialog, and which one was shown. */
static std::string g_pick, g_asked;
static std::string pick(const std::string& mode) {
  g_asked += mode + ";";
  return g_pick;
}

template <typename Send>
static void through(const char* format, clapwrap::Instance& inst, Send&& send) {
  const std::string f = std::string(format) + ": ";
  const auto say = [&](const char* json) { send(parseBridgeMessage(json)); };
  PresetManager& presets = clapwrap::presetsOf(&inst);
  const auto reason = [&](const char* json) {
    std::string why;
    return clapwrap::userPresetAction(&inst, parseBridgeMessage(json), &why) ? std::string() : why;
  };
  check(told(inst, 200).empty() && !presets.store().hasScanned(), f + "a page that does not ask is told nothing, and no folder is read");
  say("{\"type\":\"userPreset\",\"action\":\"watch\"}");
  check(told(inst) == "window.sonore.__presets([],{kind:'',index:-1,id:'',name:'',modified:false});", f + "one that asks has the list, which is empty");
  check(told(inst, 200).empty(), f + "...once");

  inst.params[0] = 0.9f;
  say("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\"It's \\u00e9\",\"flag\":0}");
  std::string js = told(inst);
  check(has(js, "[{id:'It\\'s \xC3\xA9.sonorepreset',name:'It\\'s \xC3\xA9',") && has(js, "{kind:'user',index:-1,id:'It\\'s") && has(js, "modified:false}"),
        f + "saved under a name, it is in the list and the one the sound is on");
  inst.params[0] = 0.2f;
  js = told(inst, 8);
  check(has(js, "__presets(null,{kind:'user'") && has(js, "modified:true}"), f + "a knob turned, that is what is told, without the list");
  check(has(reason("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\"It's \\u00e9\"}"), "already exists") &&
            !reason("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\" \"}").empty() && presets.numUser() == 1,
        f + "a name that is taken is refused with a reason, and so is none");
  say("{\"type\":\"userPreset\",\"action\":\"load\",\"id\":\"It's \\u00e9.sonorepreset\"}");
  check(std::fabs(inst.params[0] - 0.9f) < 1e-6f && has(told(inst), "modified:false}"), f + "loaded, the sound is back");
  inst.params[0] = 0.3f;
  say("{\"type\":\"userPreset\",\"action\":\"save\"}");
  inst.params[0] = 0.4f;
  say("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\"It's \\u00e9\",\"flag\":1}");
  PresetFileContents c;
  check(presets.numUser() == 1 && presets.store().read(0, &c) && has(told(inst), "modified:false}"), f + "saved over, by itself and by name, there is still one");
  say("{\"type\":\"userPreset\",\"action\":\"rename\",\"id\":\"It's \\u00e9.sonorepreset\",\"name\":\"Two\"}");
  js = told(inst);
  check(has(js, "[{id:'Two.sonorepreset',name:'Two',") && has(js, "id:'Two.sonorepreset',name:'Two',modified:false}"), f + "renamed, so is the current one");

  // A file of somebody else's, by a name that leaves the folder.
  const std::string outside = joinPath(parentPath(presets.store().folder()), "Out.sonorepreset");
  writePresetFile(outside, c.metadata, c.state);
  check(has(reason("{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"../Out.sonorepreset\",\"flag\":1}"), "not in the folder") &&
            has(reason("{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"It's \\u00e9.sonorepreset\",\"flag\":1}"), "not in the folder") && fileExists(outside),
        f + "only a preset of the list can be named: not one outside the folder, nor one renamed since");
  pathio::remove(outside.c_str());

  // Out to a file and back in, by a dialog's answer.
  FileDialog::standIn() = pick;
  g_asked.clear();
  const std::string sent = joinPath(parentPath(presets.store().folder()), "Sent \xC3\xA9.sonorepreset");
  g_pick = sent;
  inst.params[0] = 0.6f;
  say("{\"type\":\"userPreset\",\"action\":\"export\"}");
  check(fileExists(sent) && g_asked == "save;" && presets.numUser() == 1, f + "exported, the sound is in the file the user named, and the folder as it was");
  inst.params[0] = 0.1f;
  say("{\"type\":\"userPreset\",\"action\":\"import\"}");
  js = told(inst);
  check(g_asked == "save;open;" && std::fabs(inst.params[0] - 0.6f) < 1e-6f && presets.numUser() == 2 && has(js, "name:'Two'") &&
            has(js, "name:'Two (2)',modified:false}"),
        f + "imported, it is in the list beside the one of its name, loaded and current");
  g_pick.clear();
  check(reason("{\"type\":\"userPreset\",\"action\":\"import\"}").empty() && reason("{\"type\":\"userPreset\",\"action\":\"export\"}").empty() &&
            presets.numUser() == 2,
        f + "a dialog the user closes is no error, and nothing is done");
  g_pick = parentPath(sent); // a folder
  check(!reason("{\"type\":\"userPreset\",\"action\":\"import\"}").empty() && !reason("{\"type\":\"userPreset\",\"action\":\"export\"}").empty(),
        f + "a file that cannot be read or written is, with a reason");
  say("{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"Two (2).sonorepreset\",\"flag\":1}");
  say("{\"type\":\"userPreset\",\"action\":\"duplicate\",\"id\":\"Two.sonorepreset\"}");
  check(has(told(inst), "name:'Two copy'") && presets.numUser() == 2 &&
            has(reason("{\"type\":\"userPreset\",\"action\":\"duplicate\",\"id\":\"../Sent.sonorepreset\"}"), "not in the folder"),
        f + "duplicated, there is a copy; and only one of the list can be");
  say("{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"Two copy.sonorepreset\",\"flag\":1}");
  FileDialog::standIn() = nullptr;
  pathio::remove(sent.c_str());

  say("{\"type\":\"preset\",\"index\":0}");
  check(has(told(inst), ",{kind:'factory',index:0,id:'',name:'Loud',modified:false}"), f + "a factory preset is told as one");
  say("{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"Two.sonorepreset\",\"flag\":1}");
  check(has(told(inst), "__presets([],{kind:'factory'") && presets.numUser() == 0, f + "deleted, it is gone from the list, and the sound stays");
  clapwrap::pageReady(&inst);
  check(told(inst, 200).empty(), f + "a new page has to ask again");
}

#if defined(__linux__) && !defined(__ANDROID__) && defined(SONORE_HAS_WEBVIEW_BACKEND)
#define SONORE_TEST_BAD_NAMES 1
// What the GTK backend gives WebKit, caught on its way: what an explicit
// instantiation names is not subject to access.
bool& readyOf(gtk::WebViewHost& host);
gtk::GtkWidgetPtr& viewOf(gtk::WebViewHost& host);
template <bool gtk::WebViewHost::*Ready, gtk::GtkWidgetPtr gtk::WebViewHost::*View>
struct Opened {
  friend bool& readyOf(gtk::WebViewHost& host) { return host.*Ready; }
  friend gtk::GtkWidgetPtr& viewOf(gtk::WebViewHost& host) { return host.*View; }
};
template struct Opened<&gtk::WebViewHost::ready_, &gtk::WebViewHost::webview_>;
static std::string g_script;
static void runs(gtk::GtkWidgetPtr, const char* script, void*, void*, void*) { g_script = script; }

/** A preset from a disk that names its files in another encoding. WebKit runs
 *  nothing of a script that is not UTF-8, and the values went with the list. */
static void badNames(clapwrap::Instance& inst) {
  const auto say = [&](const char* json) { clapwrap::guiOnMessage(&inst, parseBridgeMessage(json)); };
  UserPresetStore& store = clapwrap::presetsOf(&inst).store();
  say("{\"type\":\"userPreset\",\"action\":\"watch\"}");
  inst.params[0] = 0.9f;
  say("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\"Pad\"}");
  const std::string folder = store.folder();
  const std::string bad = joinPath(folder, "Caf\xe9.sonorepreset"), other = joinPath(folder, "Caf\xEF\xBF\xBD.sonorepreset");
  if (std::rename(joinPath(folder, "Pad.sonorepreset").c_str(), bad.c_str()) != 0) {
    std::printf("  ---- no such name on this disk: not exercised ----\n");
    return say("{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"Pad.sonorepreset\",\"flag\":1}");
  }
  clapwrap::pageReady(&inst);
  say("{\"type\":\"userPreset\",\"action\":\"watch\"}");
  const std::string js = clapwrap::uiTickScript(inst);
  gtk::WebViewHost view;
  int widget = 0;
  auto& call = gtk::api().webkit_web_view_run_javascript;
  const auto real = call;
  call = runs;
  readyOf(view) = true;
  viewOf(view) = (gtk::GtkWidgetPtr) &widget;
  view.eval(js);
  readyOf(view) = false;
  viewOf(view) = nullptr;
  call = real;
  check(js != g_script && pathio::wellFormedUtf8(js) == g_script && has(g_script, "__update(") &&
            has(g_script, "{id:'Caf\xEF\xBF\xBD.sonorepreset',"),
        "a preset whose file's name is not UTF-8 is in a script that is, with the values beside it");
  inst.params[0] = 0.2f;
  say("{\"type\":\"userPreset\",\"action\":\"load\",\"id\":\"Caf\\ufffd.sonorepreset\"}");
  check(std::fabs(inst.params[0] - 0.9f) < 1e-6f, "...and loads by the name the page has for it");
  PresetFileContents c;
  store.read(0, &c);
  writePresetFile(other, c.metadata, c.state);
  std::string why;
  const char* remove = "{\"type\":\"userPreset\",\"action\":\"delete\",\"id\":\"Caf\\ufffd.sonorepreset\",\"flag\":1}";
  check(!clapwrap::userPresetAction(&inst, parseBridgeMessage(remove), &why) && has(why, "not in the folder") && fileExists(bad) &&
            fileExists(other),
        "...but of two that read alike to it, neither is deleted for the other");
  pathio::remove(other.c_str());
  check(clapwrap::userPresetAction(&inst, parseBridgeMessage(remove), &why) && !fileExists(bad), "...and one alone is");
}
#endif

#if defined(SONORE_LV2_UI)
static std::vector<std::pair<uint32_t, float>> g_written;
static void written(void*, uint32_t port, uint32_t size, uint32_t protocol, const void* data) {
  if (size == sizeof(float) && protocol == 0) g_written.push_back({port, *static_cast<const float*>(data)});
}
#endif

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string root = joinPath(sonoretest::tempDir(), "page presets");
  ensureDirectory(root);
#if defined(_WIN32)
  _wputenv_s(L"SONORE_PRESET_ROOT", pathio::widen(root.c_str()).c_str());
#else
  setenv("SONORE_PRESET_ROOT", root.c_str(), 1);
#endif

  std::printf("the messages\n");
  const auto kind = [](const char* json) { return parseBridgeMessage(json).kind; };
  const BridgeMessage m = parseBridgeMessage("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\"A\",\"flag\":1}");
  check(m.kind == BridgeMessage::Kind::UserPreset && m.mode == "saveAs" && m.text == "A" && m.value == 1.0, "a save says its name and whether to replace");
  check(parseBridgeMessage("{\"type\":\"userPreset\",\"action\":\"import\"}").mode == "import" &&
            parseBridgeMessage("{\"type\":\"userPreset\",\"action\":\"export\"}").mode == "export" &&
            parseBridgeMessage("{\"type\":\"userPreset\",\"action\":\"folder\"}").mode == "folder" &&
            kind("{\"type\":\"userPreset\",\"action\":\"duplicate\"}") == BridgeMessage::Kind::None,
        "import, export and the folder need nothing more said; a copy, of which");
  check(kind("{\"type\":\"userPreset\",\"action\":\"format\"}") == BridgeMessage::Kind::None &&
            kind("{\"type\":\"userPreset\"}") == BridgeMessage::Kind::None &&
            kind("{\"type\":\"userPreset\",\"action\":\"delete\"}") == BridgeMessage::Kind::None &&
            kind("{\"type\":\"userPreset\",\"action\":\"saveAs\"}") == BridgeMessage::Kind::None &&
            kind(("{\"type\":\"userPreset\",\"action\":\"saveAs\",\"name\":\"" + std::string(5000, 'n') + "\"}").c_str()) == BridgeMessage::Kind::None,
        "one that is unknown, incomplete or endless is none");

  clap_entry.init("");
  const auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const auto make = [&] {
    const clap_plugin_t* p = factory->create_plugin(factory, &kHost, kDesc.id);
    p->init(p);
    return p;
  };
  {
    const clap_plugin_t* p = make();
    clapwrap::Instance* inst = clapwrap::self(p);
    through("CLAP", *inst, [inst](const BridgeMessage& msg) { clapwrap::guiOnMessage(inst, msg); });
#if defined(SONORE_TEST_BAD_NAMES)
    badNames(*inst);
#endif
    p->destroy(p);
  }
  {
    Steinberg_IPluginFactory* classes = GetPluginFactory();
    Steinberg_PClassInfo info{};
    for (Steinberg_int32 i = 0; i < classes->lpVtbl->countClasses(classes); ++i)
      if (classes->lpVtbl->getClassInfo(classes, i, &info) == Steinberg_kResultOk &&
          std::strcmp(info.category, "Audio Module Class") == 0)
        break;
    void* object = nullptr;
    classes->lpVtbl->createInstance(classes, (Steinberg_FIDString) info.cid, (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, &object);
    auto* component = static_cast<Steinberg_Vst_IComponent*>(object);
    check(component != nullptr, "a VST3 is made");
    if (component) {
      component->lpVtbl->initialize(component, nullptr);
      vst3::Plugin* plugin = vst3::ownerOfComponent(component);
      through("VST3", plugin->shared, [plugin](const BridgeMessage& msg) { vst3::viewOnMessage(plugin, msg); });
      component->lpVtbl->terminate(component);
      component->lpVtbl->release(component);
    }
    classes->lpVtbl->release(classes);
  }

#if defined(SONORE_LV2_UI)
  {
    auto* ui = new lv2ui::page::UiInstance;
    ui->write = written;
    lv2ui::page::onBridgeMessage(ui, parseBridgeMessage("{\"type\":\"preset\",\"index\":0}"));
    check(g_written.size() == 2 && g_written[0] == std::make_pair(0u, 0.75f) && g_written[1] == std::make_pair(1u, 20.0f),
          "LV2: a factory preset picked on the page writes its values to the ports, and not to the one that reports");
    lv2ui::page::onBridgeMessage(ui, parseBridgeMessage("{\"type\":\"preset\",\"index\":1}"));
    lv2ui::page::onBridgeMessage(ui, parseBridgeMessage("{\"type\":\"preset\",\"index\":-1}"));
    check(g_written.size() == 2, "...and one there is not writes nothing");
    lv2ui::page::cleanup(ui);
  }
#endif

#if defined(SONORE_TEST_PAGES)
  {
    std::printf("a real page\n");
    clap_window_t first{}, window{};
    const char* why = openWindow(&first);
    if (!why) why = openWindow(&window);
    if (why) {
      std::printf("  ---- %s: not exercised ----\n", why);
    } else {
      const clap_plugin_t* p = make();
      clapwrap::Instance* inst = clapwrap::self(p);
      FileDialog::standIn() = pick; // no dialog opens here
      g_pick = joinPath(root, "from the page.sonorepreset");
      const auto* gui = static_cast<const clap_plugin_gui_t*>(p->get_extension(p, CLAP_EXT_GUI));
      // Docked by its host somewhere else before the page is up: the second
      // set_parent() answered yes and left the editor in the first window.
      bool open = gui && gui->create(p, first.api, false) && gui->set_parent(p, &first) && gui->show(p);
      const bool wasThere = open && hasEditor(first);
      open = open && gui->set_parent(p, &window) && gui->show(p);
      check(wasThere && open && hasEditor(window) && !hasEditor(first), "an editor given to another window moves there");
      const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
      while (open && std::chrono::steady_clock::now() < until && inst->params[1] < 98.0f) turn(*inst);
      const float reached = inst->params[1];
#if defined(_WIN32)
      if (reached == 0.0f) std::printf("  ---- no WebView2 runtime here: not exercised ----\n");
      else
#endif
        check(reached > 98.0f, "it saves, is refused a name, renames, loads, goes to a factory preset, deletes, exports, imports and duplicates (step " + std::to_string((int) reached) + ")");
      if (gui) gui->destroy(p);
      p->destroy(p);
      closeWindow(window);
      closeWindow(first);
    }
  }
#endif
  clap_entry.deinit();
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
