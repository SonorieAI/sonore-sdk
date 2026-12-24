// SPDX-License-Identifier: Apache-2.0
// A plugin that has to be activated, in every format it is sold in.
//
// Only CLAP's editor ever asked for the code. The VST3 and the LV2 of the same
// plugin dropped out every twelve seconds like any demo, with nothing on screen
// to say why and nowhere to type a code in. Nor did any but CLAP's answer a page
// that asked for its spectrum, so the same page asks for that too.
//
// The BUILT plugins, opened in a real window by the SDK's own host. On Linux it
// takes a display and WebKitGTK, and says so where there is not both.
#include "licensed_probe.h"

#include <sonore/dsp.h>
#include <sonore/host.h>
#include <sonore/license_runtime.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#if defined(__linux__) && __has_include(<X11/Xlib.h>)
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <unistd.h>

#include <filesystem>
#define SONORE_TEST_LINUX 1
#elif defined(__APPLE__)
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

#include <filesystem>
#include <sonore/host_au.h>
#endif

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

#if !defined(_WIN32) && !defined(SONORE_TEST_LINUX) && !defined(__APPLE__)
int main() {
  std::printf("licensed_editor_test: no page to open here; skipped\n");
  return 0;
}
#else

using sonore::host::HostedPlugin;

/** What the server would have sent, for the key in licensed_probe.h. */
static std::string tokenForThisMachine() {
  const std::string machine = sonore::license::machineId(SONORE_LICENSE_PRODUCT);
  const std::string expires = "4000000000";
  uint8_t digest[32];
  sonore::license::sha256(
      std::string("SNRA1:" SONORE_LICENSE_PRODUCT ":l:") + machine + ":" + expires, digest);
  std::string signature;
  for (uint8_t b : digest) {
    char hex[3];
    std::snprintf(hex, sizeof(hex), "%02x", b);
    signature += hex;
  }
  const std::string json = "{\"lid\":\"l\",\"mid\":\"" + machine + "\",\"exp\":" + expires +
                           ",\"sig\":\"" + signature + "\"}";
  static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string token = "SNRA1-";
  uint32_t held = 0;
  int bits = 0;
  for (char c : json) {
    held = (held << 8) | (uint8_t) c;
    for (bits += 8; bits >= 6; bits -= 6) token += k[(held >> (bits - 6)) & 63];
  }
  if (bits > 0) token += k[(held << (6 - bits)) & 63];
  return token;
}

/** One block, and whether it came out as the plugin made it. */
static bool untouched(HostedPlugin& plugin) {
  float l[256] = {}, r[256] = {};
  float* channels[2] = {l, r};
  sonore::AudioBlock<float> io(channels, 2, 256);
  plugin.process(io);
  for (int i = 0; i < 256; ++i)
    if (l[i] != 0.5f) return false;
  return true;
}

// ── What a host brings: a window, and time ───────────────────────────────────
#if defined(_WIN32)
static void* openWindow() {
  HWND parent = CreateWindowExW(0, L"STATIC", L"sonore licensed editor", WS_OVERLAPPEDWINDOW, 0, 0,
                                800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  ShowWindow(parent, SW_SHOWNOACTIVATE);
  return parent;
}
static void closeWindow(void* parent) { DestroyWindow((HWND) parent); }
static void turn() {
  MSG msg;
  while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  Sleep(5);
}
#elif defined(__APPLE__)
template <typename Ret, typename... Args>
static Ret msg(id target, const char* selector, Args... args) {
  return reinterpret_cast<Ret (*)(id, SEL, Args...)>(objc_msgSend)(target, sel_registerName(selector),
                                                                   args...);
}
static id cls(const char* name) { return (id) objc_getClass(name); }
struct Rect4 { double x, y, w, h; };
static id g_window = nullptr; // real, and never shown
static void* openWindow() {
  msg<id>(cls("NSApplication"), "sharedApplication");
  g_window = msg<id, Rect4, unsigned long, unsigned long, BOOL>(
      msg<id>(cls("NSWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:",
      Rect4{100, 100, 900, 700}, 1ul, 2ul, NO);
  msg<void, BOOL>(g_window, "setReleasedWhenClosed:", NO);
  return (void*) msg<id>(g_window, "contentView");
}
static void closeWindow(void*) { msg<void>(g_window, "release"); }
static void turn() { CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false); }
#else
static ::Display* g_display = nullptr;
static void* openWindow() {
  const Window parent = XCreateSimpleWindow(g_display, DefaultRootWindow(g_display), 0, 0, 800, 600,
                                            0, 0, 0);
  XMapWindow(g_display, parent);
  XSync(g_display, 0);
  return (void*) parent;
}
static void closeWindow(void* parent) {
  XDestroyWindow(g_display, (Window) parent);
  XSync(g_display, 0);
}
static void turn() { usleep(5000); }
#endif

#if defined(__APPLE__)
/** An Audio Unit is found in the system's registry, so this one is put there,
 *  for this process only. */
static sonore::host::PluginDescription registered(const std::string& bundle) {
  sonore::host::PluginDescription d;
  const size_t slash = bundle.find_last_of('/');
  const std::string name = bundle.substr(slash + 1, bundle.size() - slash - 1 - std::strlen(".component"));
  void* lib = dlopen((bundle + "/Contents/MacOS/" + name).c_str(), RTLD_NOW | RTLD_LOCAL);
  auto factory = lib ? (AudioComponentFactoryFunction) dlsym(lib, "SonoreAUFactory") : nullptr;
  if (!factory) return d;
  AudioComponentDescription unit{};
  unit.componentType = kAudioUnitType_Effect;
  unit.componentSubType = name.find("Native") == std::string::npos ? 'LicP' : 'LicN';
  unit.componentManufacturer = 'SnTs';
  AudioComponentRegister(&unit, CFSTR("Sonorie: Licensed Probe"), 0x10000, factory);
  d.format = "AU";
  d.id = sonore::host::detail::auIdFor(unit.componentType, unit.componentSubType,
                                       unit.componentManufacturer);
  return d;
}
#endif

/** Opens the editor and waits for its page to say something. */
static double pageSays(HostedPlugin& plugin, int milliseconds = 40000) {
  using Clock = std::chrono::steady_clock;
  void* parent = openWindow();
  plugin.setParameterValue(1, 0.0);
  untouched(plugin);
  double said = 0.0;
  if (plugin.openEditor(parent)) {
    const auto until = Clock::now() + std::chrono::milliseconds(milliseconds);
    while (said == 0.0 && Clock::now() < until) {
      turn();
      plugin.idleEditor();
      untouched(plugin); // the page's edit crosses on the audio thread
      said = plugin.parameterValue(1);
    }
    // The spectrum comes with the audio, which a page only waits for.
    const auto soon = Clock::now() + std::chrono::seconds(5);
    while (said != 0.0 && plugin.parameterValue(2) != 1.0 && Clock::now() < soon) {
      turn();
      plugin.idleEditor();
      untouched(plugin);
    }
    plugin.closeEditor();
  }
  closeWindow(parent);
  return said;
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── a plugin that has to be activated ──\n");
  // Nobody's real licences: the folder they are kept in is ours for the while.
#if defined(_WIN32)
  wchar_t temp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, temp);
  const std::wstring home =
      std::wstring(temp) + L"sonore-licensed-" + std::to_wstring(GetCurrentProcessId());
  CreateDirectoryW(home.c_str(), nullptr);
  SetEnvironmentVariableW(L"APPDATA", home.c_str());
  _wputenv_s(L"APPDATA", home.c_str());
#else
#if defined(SONORE_TEST_LINUX)
  g_display = XOpenDisplay(nullptr);
  if (!g_display) return std::printf("  ---- SKIPPED: no display ----\n"), 0;
  if (!dlopen("libwebkit2gtk-4.1.so.0", RTLD_LAZY) && !dlopen("libwebkit2gtk-4.0.so.37", RTLD_LAZY))
    return std::printf("  ---- SKIPPED: WebKitGTK is not installed ----\n"), 0;
#endif
  char home[] = "/tmp/sonore-licensed-XXXXXX";
  if (!mkdtemp(home)) return std::printf("no folder to keep a licence in\n"), 1;
  setenv("HOME", home, 1);
#if defined(__APPLE__)
  std::filesystem::create_directory(std::string(home) + "/Library"); // as every home on a Mac has
#endif
#endif
  const std::string path = sonore::license::licPath(SONORE_LICENSE_PRODUCT);

  bool native = false;
  for (int i = 1; i < argc; ++i) {
    // The ones after this have an editor of their own, which is no page.
    if (std::string(argv[i]) == "--native") {
      native = true;
      continue;
    }
    auto found = sonore::host::describeFile(argv[i]);
#if defined(__APPLE__)
    if (std::string(argv[i]).find(".component") != std::string::npos) found = {registered(argv[i])};
#endif
    std::unique_ptr<HostedPlugin> plugin;
    if (!found.empty()) plugin = sonore::host::loadPlugin(found[0]);
    const std::string format =
        (found.empty() ? argv[i] : found[0].format) + (native ? " with a native editor" : "");
    check(plugin && plugin->prepare(48000.0, 256), format + ": it loads");
    if (!plugin) continue;
    check(!untouched(*plugin), format + ": without a licence it is a demo");
    const double asked = pageSays(*plugin);
    check(std::fabs(asked - 0.25) < 1e-3, format + ": its editor asks for a code and answers one");

    // An LV2 interface is a module apart from the plugin and has no spectrum.
    if (!native && found[0].format != "LV2")
      check(plugin->parameterValue(2) == 1.0, format + ": and a page that asks for a spectrum gets one");

    // Activated in some other host, while this one was running.
    sonore::license::LicFile lic;
    lic.token = tokenForThisMachine();
    check(sonore::license::writeLic(SONORE_LICENSE_PRODUCT, lic), format + ": activated elsewhere");
    if (native) {
      check(pageSays(*plugin, 3000) == 0.0, format + ": which is what opens from now on");
    } else {
      const double again = pageSays(*plugin);
      check(std::fabs(again - 0.5) < 1e-3, format + ": its editor does not ask again");
    }
    check(untouched(*plugin), format + ": and the demo is over");
    plugin.reset();
    sonore::pathio::remove(path.c_str());
  }
#if defined(_WIN32)
  RemoveDirectoryW((home + L"\\Sonore").c_str());
  RemoveDirectoryW(home.c_str());
#else
  std::error_code ignored;
  std::filesystem::remove_all(home, ignored); // the one mkdtemp made: a browser keeps things there
#endif
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
#endif
