// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a web editor whose page process, or whose browser, dies.
//
// Both are ordinary: a page that ran out of memory, a graphics driver that
// was updated, a user tidying up in the task manager. On Windows and macOS
// the editor was a dead rectangle from then on, with nothing on it to say
// so, and on Windows one dead browser took every open Sonore editor along.
//
// The processes ended here are this test's own and nobody else's: on Windows
// it keeps its browser in a folder of its own, where the shared one could be
// serving the plugins of a host that happens to be running.

#if defined(_WIN32) || defined(__APPLE__)

#include <cstdio>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <sonore/webview_win32.h>

#include <tlhelp32.h>
using Host = sonore::win32::WebViewHost;
#else
#include <sonore/webview_cocoa.h>

#include <CoreFoundation/CoreFoundation.h>
#include <signal.h>
using Host = sonore::cocoa::WebViewHost;
#endif

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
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

/** ProcessCommandLineInformation: "--type=renderer" is only said there. */
static std::wstring commandLine(DWORD pid) {
  using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
  static const Query query =
      (Query) (void*) GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
  struct Text {
    USHORT length, capacity;
    const wchar_t* chars;
  };
  std::wstring out;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return out;
  std::vector<ULONGLONG> buffer(8192);
  ULONG used = 0;
  if (query && query(h, 60, buffer.data(), (ULONG) (buffer.size() * sizeof(ULONGLONG)), &used) >= 0) {
    const Text* text = (const Text*) buffer.data();
    if (text->chars) out.assign(text->chars, text->length / sizeof(wchar_t));
  }
  CloseHandle(h);
  return out;
}

/** Ends this process's own renderers, or its browser. How many it ended. */
static int endProcesses(bool browser) {
  std::vector<PROCESSENTRY32W> all;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32W e{};
  e.dwSize = sizeof(e);
  for (BOOL more = Process32FirstW(snap, &e); more; more = Process32NextW(snap, &e)) all.push_back(e);
  CloseHandle(snap);
  std::vector<DWORD> frontier{GetCurrentProcessId()}, ours;
  while (!frontier.empty()) {
    const DWORD parent = frontier.back();
    frontier.pop_back();
    for (const PROCESSENTRY32W& row : all)
      if (row.th32ParentProcessID == parent && _wcsicmp(row.szExeFile, L"msedgewebview2.exe") == 0) {
        frontier.push_back(row.th32ProcessID);
        ours.push_back(row.th32ProcessID);
      }
  }
  int ended = 0;
  for (DWORD pid : ours) {
    const std::wstring line = commandLine(pid);
    if (line.empty()) continue;
    // The browser is the one process of the tree that names no type.
    const bool isRenderer = line.find(L"--type=renderer") != std::wstring::npos;
    const bool isBrowser = line.find(L"--type=") == std::wstring::npos;
    if (browser ? !isBrowser : !isRenderer) continue;
    if (HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) {
      ended += TerminateProcess(h, 1) ? 1 : 0;
      CloseHandle(h);
    }
  }
  return ended;
}
static int endPage(Host&) { return endProcesses(false); }

/** This program once more, as another host on the machine, with `arguments`
 *  for its browser: its exit code, or 99. The editors here live on while it
 *  runs, which is what holds the browser they share. */
static int asAnotherHost(const wchar_t* arguments) {
  wchar_t self[MAX_PATH] = L"";
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring command = L"\"" + std::wstring(self) + L"\" --another-host";
  STARTUPINFOW start{};
  start.cb = sizeof(start);
  PROCESS_INFORMATION process{};
  SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", arguments);
  const BOOL started = CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &start, &process);
  SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", nullptr);
  if (!started) return 99;
  for (int waited = 0; waited < 40000 && WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0; waited += 50) pump(50);
  DWORD code = 99;
  if (WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0) TerminateProcess(process.hProcess, 99);
  else GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return (int) code;
}

struct Parent {
  HWND window = CreateWindowExW(0, L"STATIC", L"webview crash test", WS_OVERLAPPEDWINDOW, 0, 0, 760, 520,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  ~Parent() { DestroyWindow(window); }
};

#else

static void pump(int ms) { CFRunLoopRunInMode(kCFRunLoopDefaultMode, ms / 1000.0, false); }

static int endPage(Host& host) {
  const SEL which = sel_registerName("_webProcessIdentifier");
  if (!host.handle() || !cocoa::msg<BOOL>((id) host.handle(), sel_registerName("respondsToSelector:"), which))
    return 0;
  const pid_t pid = cocoa::msg<pid_t>((id) host.handle(), which);
  return pid > 1 && kill(pid, SIGKILL) == 0 ? 1 : 0;
}

struct Parent {
  id window = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("NSView"), sel_registerName("alloc")), sel_registerName("init"));
  ~Parent() { cocoa::msg<void>(window, sel_registerName("release")); }
};

#endif

/** An editor whose page counts its own arrivals: it sets the parameter once
 *  each time it comes up. */
struct Editor {
  Parent parent;
  Host host;
  int arrivals = 0;
  int begun = 0, ended = 0, notesOn = 0, notesOff = 0;

  bool open(const UiAssets* assets = nullptr) {
    static ParamInfo params[1];
    static PluginDescriptor desc;
    params[0].id = "probe";
    params[0].label = "Probe";
    params[0].maxValue = 1.0f;
    desc.name = "Crash Probe";
    desc.params = params;
    desc.numParams = 1;
    arrivals = 0;
    host.setAssets(assets);
    host.onMessage = [this](const BridgeMessage& m) {
      if (m.kind == BridgeMessage::Kind::Set) ++arrivals;
      if (m.kind == BridgeMessage::Kind::GestureBegin) ++begun;
      if (m.kind == BridgeMessage::Kind::GestureEnd) ++ended;
      if (m.kind == BridgeMessage::Kind::NoteOn) ++notesOn;
      if (m.kind == BridgeMessage::Kind::NoteOff) ++notesOff;
      if (m.kind == BridgeMessage::Kind::CaptureKeys) host.captureKeys = m.value >= 0.5;
    };
    return host.create(parent.window, 700, 420,
                       "<!doctype html><body><script>window.addEventListener('sonore:ready',function(){"
                       "sonore.begin(sonore.params[0]);sonore.noteOn(60,100);sonore.set(0,0.5);});</script>",
                       bridgeScript(desc, nullptr), "sonore-crash-test");
  }
  /** Whether the page came up again within `ms`, beyond `seen` arrivals. */
  bool back(int seen, int ms = 30000) {
    for (int waited = 0; waited < ms && arrivals <= seen; waited += 50) pump(50);
    pump(300);
    return arrivals > seen;
  }
};

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc > 1 && std::string(argv[1]) == "--another-host") {
    // Two at once: the second fails beside the first, and must follow it to
    // the folder it moved to instead of passing it by. 0 is both up.
    Editor first, second;
    const bool opened = first.open() && second.open();
    const bool up = first.back(0, 15000) && second.back(0, 15000);
    first.host.destroy();
    // And one opened after that goes straight to the folder that works.
    const bool again = first.open() && first.back(0, 15000);
    return opened && up && again && second.host.status().empty() ? 0 : 1;
  }
  std::printf("── a web editor whose page dies ──\n");
#if defined(_WIN32)
  wchar_t here[MAX_PATH] = L"";
  GetCurrentDirectoryW(MAX_PATH, here);
  SetEnvironmentVariableW(L"LOCALAPPDATA", (std::wstring(here) + L"\\webview_crash_data").c_str());
#endif

  Editor one;
  if (!one.open() || !one.back(0)) {
    std::printf("  ---- no web view here: not exercised ----\n");
    return 0;
  }

#if defined(_WIN32)
  // One folder for every Sonore editor means one browser, and it serves only
  // those who ask with the settings it was started with.
  check(asAnotherHost(nullptr) == 0, "another host's editors come up beside this one");
  check(asAnotherHost(L"--disable-gpu") == 0,
        "...and so do those of a host with browser arguments of its own");
#endif

  one.host.captureKeys = true; // as if a text field had the keyboard
  int seen = one.arrivals;
  int ended = endPage(one.host);
  check(ended > 0 && one.back(seen), "a page whose process ends comes back by itself");
  check(!one.host.captureKeys, "...and the keyboard it had asked for is the host's again");
  check(one.arrivals == seen + 1, "...once");
  // Each arrival takes hold of a parameter and presses a key, for good.
  check(one.begun == 2 && one.ended == 1, "the parameter the dead page held was let go of");
  check(one.notesOn == 2 && one.notesOff == 1, "...and the note it was playing released");

  // The fourth in a minute is a page that will not stay up.
  for (int again = 0; again < 2; ++again) {
    seen = one.arrivals;
    ended = endPage(one.host);
    check(ended > 0 && one.back(seen), again ? "...a third time" : "...a second time");
  }
  check(one.host.status().empty(), "nothing is said while it still comes back");
  seen = one.arrivals;
  endPage(one.host);
  const bool stayedDown = !one.back(seen, 3000);
  check(stayedDown && !one.host.status().empty(),
        "the fourth time in a row it stays down and says so (" + one.host.status() + ")");
  one.host.destroy();
  check(one.ended == one.begun && one.notesOff == one.notesOn, "a closed editor holds nothing");
  check(one.open() && one.back(0) && one.host.status().empty(), "closed and opened again, it works");

  static const unsigned char kFile[] = "x";
  static const UiAsset kItems[] = {{"a.txt", kFile, 1}};
  static const UiAssets kFolder = {kItems, 1, nullptr};
  one.host.destroy();
  check(one.open(&kFolder) && one.back(0), "a page with a folder comes up");
  seen = one.arrivals;
  ended = endPage(one.host);
  check(ended > 0 && one.back(seen), "...and comes back when its process ends");

#if defined(_WIN32)
  // Hidden, there is nobody to bring it back for until it is shown.
  one.host.destroy();
  one.open();
  one.back(0);
  one.host.setVisible(false);
  pump(200);
  seen = one.arrivals;
  ended = endPage(one.host);
  check(ended > 0 && !one.back(seen, 1500), "a hidden editor's page stays down");
  one.host.setVisible(true);
  check(one.back(seen), "...until the editor is shown");

  // The browser is every editor's: all of them go, and all come back.
  Editor two;
  check(two.open() && two.back(0), "a second editor comes up on the same browser");
  // A new browser can take a minute to start on a busy machine. With none
  // there is nothing to end a second time.
  bool both = true;
  for (int again = 0; again < 2 && both; ++again) {
    const int first = one.arrivals, second = two.arrivals;
    const ULONGLONG from = GetTickCount64();
    ended = endProcesses(true);
    const bool oneBack = one.back(first, 120000), twoBack = two.back(second, 120000);
    both = oneBack && twoBack;
    check(ended == 1 && both, again ? "...and once more" : "when the browser ends, both editors come back");
    if (ended != 1 || !both)
      std::printf("       (%d browser(s) ended, the first editor back %d, the second %d, after %.1f s)\n", ended,
                  oneBack, twoBack, (double) (GetTickCount64() - from) / 1000.0);
  }
  // One death counted once: the page's process went with the browser's.
  check(one.host.status().empty() && two.host.status().empty(), "...with nothing to report");
  check(win32::detail::BrowserKeepAlive::browserProcessId() != 0,
        "...and the browser is held for the next editor again");
  one.host.destroy(); // opened anew: its count starts again
  one.open();
  one.back(0);
  one.host.setVisible(false);
  seen = one.arrivals;
  const int second = two.arrivals;
  endProcesses(true);
  check(two.back(second) && one.arrivals == seen, "with one of them hidden, the shown one comes back");
  one.host.setVisible(true);
  check(one.back(seen), "...and the other when it is shown");
  two.host.destroy();
#endif
  one.host.destroy();
  pump(200);

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE WEBVIEW CRASH PASSED\n");
  return g_failures == 0 ? 0 : 1;
}

#else
int main() { return 0; }
#endif
