// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the editor, opened and closed until a leak would show.
//
// Every editor open creates a WebView2 environment, a controller, a webview
// and a script-message handler, all of them COM objects with a reference
// count, and the first version of the bridge leaked every one of them on
// every open: the API takes its own reference and the code kept ours too.
// That was found by READING. This is the measurement: the guiprobe's editor
// is opened into a real window, pumped until it has really been created,
// closed, and the process's handle count and private bytes are read after
// each cycle. Growth over the warm-up is allowed -- WebView2 caches, the CRT
// grows its heap -- and growth that keeps going is a leak.
//
//   editor_soak_test <plugin.clap> [cycles]        (SONORE_SOAK_CYCLES also)
//   editor_soak_test --reload <plugin.clap>...
//
// The second form removes the plugin after every open, so its DLL is unloaded
// and loaded again, as a user adding and removing it all session does. Windows
// keeps a DLL's window classes, and each load used to take another of 64
// names: the sixty-fifth editor did not open (win_class.h).
//
// Windows only: the other backends have no display on the machines that run
// this, and a test that cannot open a window has nothing to measure.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#endif

#include <sonore/host.h>
#include <sonore/win_class.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

#if defined(_WIN32)
static void pump(int ms) {
  const ULONGLONG until = GetTickCount64() + (ULONGLONG) ms;
  while (GetTickCount64() < until) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    Sleep(5);
  }
}
static DWORD handles() {
  DWORD n = 0;
  GetProcessHandleCount(GetCurrentProcess(), &n);
  return n;
}
static size_t privateBytes() {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  pmc.cb = sizeof(pmc);
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*) &pmc, sizeof(pmc));
  return (size_t) pmc.PrivateUsage;
}
#endif

#if defined(_WIN32)
static BOOL CALLBACK countChild(HWND, LPARAM n) {
  ++*(int*) n;
  return TRUE;
}

/** What an earlier module at this address left behind, made by hand. */
static void leftoverClasses() {
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpfnWndProc = &DefWindowProcA; // the module that is gone
  std::wstring before, after, beside;
  const ATOM old = sonore::windowdetail::registerOwnClass(wc, L"SonoreSoak", before);
  wc.lpfnWndProc = &DefWindowProcW;
  const ATOM own = sonore::windowdetail::registerOwnClass(wc, L"SonoreSoak", after);
  WNDCLASSEXW now{};
  now.cbSize = sizeof(now);
  GetClassInfoExW(wc.hInstance, after.c_str(), &now);
  check(old && own && before == after && now.lpfnWndProc == &DefWindowProcW,
        "a class left by a module that is gone is replaced, and its name used again");
  HWND open = CreateWindowExW(0, after.c_str(), L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                              wc.hInstance, nullptr);
  const ATOM next = sonore::windowdetail::registerOwnClass(wc, L"SonoreSoak", beside);
  check(open && next && beside != after, "...and one that still has a window is left alone");
  if (open) DestroyWindow(open);
  UnregisterClassW(after.c_str(), wc.hInstance);
  UnregisterClassW(beside.c_str(), wc.hInstance);
}

static void reloaded(const std::string& path) {
  const size_t slash = path.find_last_of("/\\");
  const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
  std::printf("  %s, added and removed\n", leaf.c_str());
  const std::vector<sonore::host::PluginDescription> found = sonore::host::describeFile(path);
  HWND parent = CreateWindowExW(0, L"STATIC", L"sonore editor soak", WS_OVERLAPPEDWINDOW, 0, 0,
                                800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  check(!found.empty() && parent, "the plugin is described, and a host window exists");
  if (found.empty() || !parent) return;
  ShowWindow(parent, SW_SHOWNOACTIVATE);
  const int cycles = 70; // past 64
  int opened = 0, unloaded = 0, firstRefused = 0;
  DWORD gdiAtTen = 0;
  for (int c = 1; c <= cycles; ++c) {
    std::unique_ptr<sonore::host::HostedPlugin> plugin = sonore::host::loadPlugin(found[0]);
    if (!plugin || !plugin->isValid() || !plugin->prepare(48000.0, 256)) break;
    const bool said = plugin->openEditor((void*) parent);
    int children = 0;
    EnumChildWindows(parent, &countChild, (LPARAM) &children);
    if (said && children > 0) ++opened;
    else if (!firstRefused) firstRefused = c;
    pump(10);
    plugin->closeEditor();
    plugin.reset();
    pump(5);
    unloaded += GetModuleHandleA(leaf.c_str()) == nullptr;
    if (c == 10) gdiAtTen = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
  }
  const int gdi = (int) GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) - (int) gdiAtTen;
  char line[200];
  std::snprintf(line, sizeof(line), "the editor opened every time: %d of %d, first refused %d, unloaded %d times",
                opened, cycles, firstRefused, unloaded);
  check(opened == cycles && unloaded == cycles, line);
  std::snprintf(line, sizeof(line), "nothing drawn with is left behind each time: %+d objects after 60 more", gdi);
  check(gdi < 30, line);
  DestroyWindow(parent);
}
#endif

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── the editor, opened and closed until a leak would show ──────────\n");
#if !defined(_WIN32)
  (void) argc;
  (void) argv;
  std::printf("  SKIPPED: window embedding is measured on Windows; this platform has no "
              "display in the harness\n");
  return 0;
#else
  if (argc < 2) {
    std::printf("usage: editor_soak_test <plugin.clap> [cycles]\n");
    return 2;
  }
  if (std::strcmp(argv[1], "--reload") == 0) {
    leftoverClasses();
    for (int i = 2; i < argc; ++i) reloaded(argv[i]);
    std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
  }
  int cycles = 12;
  if (argc > 2) cycles = std::atoi(argv[2]);
  if (const char* env = std::getenv("SONORE_SOAK_CYCLES")) cycles = std::atoi(env);
  if (cycles < 8) cycles = 8;

  const std::vector<sonore::host::PluginDescription> found =
      sonore::host::describeFile(argv[1]);
  check(!found.empty(), "the plugin file describes at least one plugin");
  if (found.empty()) return 1;
  std::unique_ptr<sonore::host::HostedPlugin> plugin = sonore::host::loadPlugin(found[0]);
  check(plugin && plugin->isValid(), "it loads");
  if (!plugin || !plugin->isValid()) return 1;
  check(plugin->prepare(48000.0, 512), "it prepares");
  check(plugin->hasEditor(), "it has an editor");
  if (!plugin->hasEditor()) return 1;

  HWND parent = CreateWindowExW(0, L"STATIC", L"sonore editor soak", WS_OVERLAPPEDWINDOW, 0, 0,
                                800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  check(parent != nullptr, "a host window exists to embed into");
  if (!parent) return 1;
  ShowWindow(parent, SW_SHOWNOACTIVATE);

  // A cycle counts only once the editor has REALLY come up. WebView2 creates
  // itself through COM callbacks after set_parent returns, so an open followed
  // by a close a few hundred milliseconds later can measure a webview that
  // never existed. The guiprobe's page drives parameter 1 to 0.777 the moment
  // it loads; that arriving through the bridge is the proof the whole chain
  // was built, and only then is it torn down.
  std::vector<float> l(512, 0.0f), r(512, 0.0f);
  float* chans[2] = {l.data(), r.data()};
  auto processOne = [&]() {
    sonore::AudioBlock<float> io(chans, 2, 512);
    plugin->process(io);
  };
  const int warm = cycles / 4 > 3 ? cycles / 4 : 3;
  DWORD handlesAtWarm = 0;
  size_t bytesAtWarm = 0;
  // The end is the LOWEST of the last three cycles, not the last reading. On
  // a machine busy compiling, the OS keeps extra worker threads and their
  // events in the process for a moment, and one reading taken then failed
  // the check with the count flat at 218 in every run alone. A real leak
  // grows every cycle, so it still shows in the lowest of three.
  const int tail = 3;
  DWORD handlesEnd = 0;
  size_t bytesEnd = 0;
  int opened = 0, created = 0;
  for (int c = 0; c < cycles; ++c) {
    plugin->setParameterValue(1, 0.0);
    processOne();
    const bool ok = plugin->openEditor(parent);
    if (ok) ++opened;
    bool up = false;
    // Twenty seconds: this measures leaks, not start-up time, and a WebView2
    // cold start on a machine busy compiling took longer than the six this
    // had. A page that never comes up still fails, only later.
    const ULONGLONG deadline = GetTickCount64() + 20000;
    while (GetTickCount64() < deadline) {
      pump(20);
      processOne(); // the page's edit crosses on the audio thread
      if (std::fabs(plugin->parameterValue(1) - 0.777) < 1e-3) {
        up = true;
        break;
      }
    }
    if (up) ++created;
    plugin->closeEditor();
    pump(120); // ...and let it go away
    const DWORD h = handles();
    const size_t b = privateBytes();
    std::printf("  cycle %2d: %s, %s  handles %5lu  private %7.1f MB\n", c + 1,
                ok ? "opened" : "REFUSED", up ? "page up" : "PAGE NEVER CAME UP",
                (unsigned long) h, (double) b / (1024.0 * 1024.0));
    if (c + 1 == warm) {
      handlesAtWarm = h;
      bytesAtWarm = b;
    }
    if (c >= cycles - tail) {
      handlesEnd = (c == cycles - tail || h < handlesEnd) ? h : handlesEnd;
      bytesEnd = (c == cycles - tail || b < bytesEnd) ? b : bytesEnd;
    }
  }
  // The lowest may come from the first of the last three cycles.
  const int measured = cycles - warm - (tail - 1) > 1 ? cycles - warm - (tail - 1) : 1;
  const double handlesPerCycle = ((double) handlesEnd - (double) handlesAtWarm) / measured;
  const double bytesPerCycle = ((double) bytesEnd - (double) bytesAtWarm) / measured;
  std::printf("  ---- after warm-up: %+.2f handles and %+.1f KB per open/close cycle over %d "
              "cycles ----\n", handlesPerCycle, bytesPerCycle / 1024.0, measured);
  check(opened == cycles, "every open succeeded");
  check(created == cycles, "...and every editor really came up (the page drove a parameter) "
                           "before it was closed");
  // A leaked editor is several handles (the environment, the controller, the
  // webview, its message handler, a window) and hundreds of KB, every cycle.
  check(handlesPerCycle < 2.0, "handle count does not keep growing (under 2 per cycle)");
  check(bytesPerCycle < 256.0 * 1024.0, "private bytes do not keep growing (under 256 KB per cycle)");

  plugin.reset();
  DestroyWindow(parent);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE EDITOR SOAK PASSED\n");
  return g_failures == 0 ? 0 : 1;
#endif
}
