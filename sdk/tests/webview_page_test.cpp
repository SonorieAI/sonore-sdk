// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: what a web editor's page can and cannot do, on a real WebView2.
//
// The editor's page is the plugin's own, and it has to stay that way: the
// bridge is injected into whatever document the view shows, so a page that
// navigated to a remote site handed it window.sonore and the plugin took its
// parameter changes as the user's. And a page has to come up at all: past
// about 1.5 MB NavigateToString refused the page without an error anybody
// saw, and the editor was blank.
//
// Each case is a page that reports back through the bridge, the only witness
// that cannot be faked from outside.

#if defined(_WIN32)

#include <sonore/webview_win32.h>

#include <tlhelp32.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <malloc.h>
#include <new>
#include <string>
#include <thread>
#include <vector>

// The heap this process holds, counted by the replaced operator new: what a
// closed editor keeps is a number of bytes, and this is where they are.
static std::atomic<long long> g_heapBytes{0};
void* operator new(size_t n) {
  void* p = std::malloc(n ? n : 1);
  if (!p) throw std::bad_alloc();
  g_heapBytes += (long long) _msize(p);
  return p;
}
void* operator new[](size_t n) { return operator new(n); }
void operator delete(void* p) noexcept {
  if (!p) return;
  g_heapBytes -= (long long) _msize(p);
  std::free(p);
}
void operator delete[](void* p) noexcept { operator delete(p); }
void operator delete(void* p, size_t) noexcept { operator delete(p); }
void operator delete[](void* p, size_t) noexcept { operator delete(p); }

using namespace sonore;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

// The window standing in for the host's, and the keys the editor handed it:
// what a DAW's key bindings would have seen.
static HWND g_hostWindow = nullptr;
static std::vector<WPARAM> g_hostKeysDown;

static void pump(int ms) {
  const DWORD until = GetTickCount() + (DWORD) ms;
  while (GetTickCount() < until) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.hwnd == g_hostWindow && g_hostWindow && msg.message == WM_KEYDOWN)
        g_hostKeysDown.push_back(msg.wParam);
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    Sleep(5);
  }
}

/** WebView2 processes descending from this one: its browser is our child,
 *  the GPU process and renderers are the browser's. */
static int webviewProcesses() {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  struct Row {
    DWORD pid, parent;
    bool webview;
  };
  std::vector<Row> all;
  PROCESSENTRY32W e{};
  e.dwSize = sizeof(e);
  if (Process32FirstW(snap, &e)) {
    do {
      all.push_back({e.th32ProcessID, e.th32ParentProcessID, _wcsicmp(e.szExeFile, L"msedgewebview2.exe") == 0});
    } while (Process32NextW(snap, &e));
  }
  CloseHandle(snap);
  std::vector<DWORD> frontier{GetCurrentProcessId()};
  int count = 0;
  while (!frontier.empty()) {
    const DWORD parent = frontier.back();
    frontier.pop_back();
    for (const Row& row : all)
      if (row.parent == parent && row.pid != parent) {
        frontier.push_back(row.pid);
        if (row.webview) ++count;
      }
  }
  return count;
}

/** Windows of the backend's own class on this thread: editors, and the
 *  browser keep-alive's hidden one. */
static BOOL CALLBACK countOurWindow(HWND hwnd, LPARAM counter) {
  wchar_t name[128] = L"";
  GetClassNameW(hwnd, name, 128);
  if (std::wcsncmp(name, L"SonoreWebViewHost_", 18) == 0) ++*(int*) counter;
  return TRUE;
}

static int ourWindows() {
  int count = 0;
  EnumThreadWindows(GetCurrentThreadId(), countOurWindow, (LPARAM) &count);
  return count;
}

struct Outcome {
  bool created = false;
  int readies = 0;
  std::vector<double> sets;
  /** Which parameter each of `sets` was for. */
  std::vector<int> setIndices;
  /** Every captureKeys the page sent, 1 or 0, in order. */
  std::vector<int> captures;
  /** What the page asked to be sent, and when it said it was ready. */
  std::string asks;
  std::vector<WPARAM> hostKeys;
  int hostGot(WPARAM key) const {
    int n = 0;
    for (WPARAM k : hostKeys) n += k == key ? 1 : 0;
    return n;
  }
  bool saw(double v) const {
    for (double s : sets)
      if (s > v - 1e-6 && s < v + 1e-6) return true;
    return false;
  }
};

/** Open `html` in an editor for up to `ms`, or until the page has set `until`. */
// How long a case may take to say what it came to say. Each one stops waiting
// the moment it hears it, so a pass costs what it always did; the ceiling is
// only for a machine that is busy. It was 10 to 15 s, and with a full build
// and a parallel ctest beside it, a WebView2 that took longer to start failed
// a case that passes in two.
static constexpr int kPatience = 30000;

// A page that checks something and reports the verdict on the probe: one
// value for yes, the other for no, so a failure is heard as soon as a pass.
static constexpr double kYes = 0.9, kNo = 0.1;

/** The probe parameter alone, which is all most cases need. */
static const PluginDescriptor& probeDescriptor() {
  static ParamInfo params[1];
  static PluginDescriptor desc;
  params[0].id = "probe";
  params[0].label = "Probe";
  params[0].minValue = 0.0f;
  params[0].maxValue = 1.0f;
  desc.name = "Page Probe";
  desc.params = params;
  desc.numParams = 1;
  return desc;
}

static Outcome run(const std::string& html, int ms, double until,
                   const PluginDescriptor& desc = probeDescriptor(), double orUntil = -1.0,
                   const float* values = nullptr, const char* pluginId = "sonore-page-test",
                   const UiAssets* assets = nullptr) {
  Outcome out;
  HWND parent = CreateWindowExW(0, L"STATIC", L"webview page test", WS_OVERLAPPEDWINDOW, 0, 0,
                                760, 520, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  g_hostWindow = parent;
  g_hostKeysDown.clear();
  win32::WebViewHost host;
  host.onMessage = [&out](const BridgeMessage& m) {
    if (m.kind == BridgeMessage::Kind::Ready) {
      ++out.readies;
      out.asks += "ready ";
    }
    if (m.kind == BridgeMessage::Kind::Spectrum) out.asks += m.index ? "spectrum+input " : "spectrum ";
    if (m.kind == BridgeMessage::Kind::UserPreset) out.asks += m.mode + " ";
    if (m.kind == BridgeMessage::Kind::Set) {
      out.sets.push_back(m.value);
      out.setIndices.push_back(m.index);
    }
    if (m.kind == BridgeMessage::Kind::CaptureKeys) out.captures.push_back(m.value >= 0.5 ? 1 : 0);
  };
  host.setAssets(assets);
  out.created = host.create(parent, 700, 420, html, bridgeScript(desc, values), pluginId);
  if (out.created) {
    const DWORD deadline = GetTickCount() + (DWORD) ms;
    while (GetTickCount() < deadline && !out.saw(until) && !(orUntil >= 0.0 && out.saw(orUntil)))
      pump(20);
    pump(200);
  }
  host.destroy();
  out.hostKeys = g_hostKeysDown;
  g_hostWindow = nullptr;
  DestroyWindow(parent);
  pump(100);
  return out;
}

// A page's folder (ui_assets.h), as sonore_add_ui() would have compiled it:
// a module, a module it imports from a folder with a space in its name, a
// worker, and 256 bytes holding every byte value once, so a fetch that
// mangled any of them -- text decoding, a NUL taken for the end -- is seen.
static const char kAnswerJs[] = "export {deep} from './dir with space/deep.js';\nexport const answer = 0.31;\n";
static const char kDeepJs[] = "export const deep = 0.02;\n";
static const char kWorkerJs[] = "onmessage = function (e) { postMessage(e.data * 2); };\n";
static unsigned char g_everyByte[256];
static const UiAsset kFolderItems[] = {
    {"lib/answer.js", (const unsigned char*) kAnswerJs, sizeof(kAnswerJs) - 1},
    {"lib/dir with space/deep.js", (const unsigned char*) kDeepJs, sizeof(kDeepJs) - 1},
    {"worker.js", (const unsigned char*) kWorkerJs, sizeof(kWorkerJs) - 1},
    {"data/bytes.bin", g_everyByte, sizeof(g_everyByte)},
};
static const UiAssets kFolder = {kFolderItems, sizeof(kFolderItems) / sizeof(kFolderItems[0]), nullptr};

/** A page whose module runs `body` once the bridge is ready. */
static std::string modulePage(const std::string& body) {
  return "<!doctype html><html><head><meta charset='utf-8'><title>probe</title></head><body>"
         "<script type='module'>" + body + "</script></body></html>";
}

static std::string page(const std::string& onReady, const std::string& padding = std::string()) {
  return "<!doctype html><html><head><meta charset='utf-8'><title>probe</title></head><body>"
         "<!--" + padding + "-->"
         "<script>window.addEventListener('sonore:ready',function(){" + onReady +
         "});</script></body></html>";
}

// The view inside the host, for the one test that has to act as the browser's
// user: what an explicit instantiation names is not subject to access.
ICoreWebView2* viewOf(win32::WebViewHost& host);
template <ICoreWebView2* win32::WebViewHost::*Member>
struct ViewOf {
  friend ICoreWebView2* viewOf(win32::WebViewHost& host) { return host.*Member; }
};
template struct ViewOf<&win32::WebViewHost::webview_>;

/** Files dropped on a page, by the browser's own debugging protocol: a File
 *  in the page like one from the Explorer's. */
static void testDroppedFiles() {
  wchar_t folder[MAX_PATH] = L"";
  GetTempPathW(MAX_PATH, folder);
  std::wstring paths[2] = {std::wstring(folder) + L"sonore d\u00e9p\u00f4t 1.wav",
                           std::wstring(folder) + L"sonore d\u00e9p\u00f4t 2.wav"};
  std::wstring files;
  for (const std::wstring& p : paths) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    std::wstring json;
    for (wchar_t c : p) json += c == L'\\' ? std::wstring(L"\\\\") : std::wstring(1, c);
    files += (files.empty() ? L"\"" : L",\"") + json + L"\"";
  }
  HWND parent = CreateWindowExW(0, L"STATIC", L"webview drop test", WS_OVERLAPPEDWINDOW, 0, 0, 760, 520, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
  win32::WebViewHost host;
  std::vector<BridgeMessage> chosen;
  double asked = -1.0;
  bool ready = false;
  host.onMessage = [&](const BridgeMessage& m) {
    if (m.kind == BridgeMessage::Kind::Ready) ready = true;
    if (m.kind == BridgeMessage::Kind::ChooseFile) chosen.push_back(m);
    if (m.kind == BridgeMessage::Kind::Set) asked = m.value;
  };
  const std::string html = page(
      "addEventListener('dragover',function(e){e.preventDefault()});"
      "addEventListener('drop',function(e){sonore.set(0,sonore.loadDropped(e,['kick','snare','hat'])/10);"
      "sonore.loadDropped({preventDefault:function(){},dataTransfer:{files:[new File(['x'],'made.wav')]}},'made')});");
  if (host.create(parent, 700, 420, html, bridgeScript(probeDescriptor()), "sonore-page-test")) {
    for (int i = 0; i < kPatience / 20 && !ready; ++i) pump(20);
    pump(200);
    for (const wchar_t* type : {L"dragEnter", L"dragOver", L"drop"}) {
      const std::wstring call = std::wstring(L"{\"type\":\"") + type +
                                L"\",\"x\":50,\"y\":50,\"data\":{\"items\":[],\"files\":[" + files +
                                L"],\"dragOperationsMask\":1}}";
      if (ICoreWebView2* view = viewOf(host))
        view->CallDevToolsProtocolMethod(L"Input.dispatchDragEvent", call.c_str(), nullptr);
      pump(100);
    }
    for (int i = 0; i < 500 && chosen.size() < 2; ++i) pump(20);
    pump(300);
  }
  check(asked > 0.19 && asked < 0.21, "two files dropped for three purposes are two files");
  check(chosen.size() == 2 && chosen[0].purpose == "kick" && chosen[0].path == win32::narrow(paths[0].c_str()) &&
            chosen[1].purpose == "snare" && chosen[1].path == win32::narrow(paths[1].c_str()),
        "each reaches the plugin with its path, and one the page made up does not");
  host.destroy();
  DestroyWindow(parent);
  for (const std::wstring& p : paths) DeleteFileW(p.c_str());
}

/** A page is as wide as its window's pixels over what the HOST says one of the
 *  page's is worth, whatever this screen's own scale is. */
static void testHostScale() {
  // Shown, though off the screen and without taking the focus: a page in a
  // window that never was hears of its second size late or not at all.
  HWND parent = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"webview scale test", WS_POPUP, -4000,
                                -4000, 1300, 900, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  ShowWindow(parent, SW_SHOWNOACTIVATE);
  win32::WebViewHost host;
  std::vector<double> widths;
  host.onMessage = [&](const BridgeMessage& m) {
    if (m.kind == BridgeMessage::Kind::Set) widths.push_back(m.value * 10000.0);
  };
  const std::string html = page("setInterval(function(){sonore.set(0,(innerWidth+devicePixelRatio/10)/10000)},50);");
  auto settles = [&](double width, double scale) {
    const double wanted = width + scale / 10.0;
    for (int i = 0; i < kPatience / 20; ++i) {
      // The browser rounds a part of a pixel up to one.
      const double off = widths.empty() ? 1.0e9 : widths.back() - wanted;
      if (std::fabs(off) < 0.02 || std::fabs(off - 1.0) < 0.02) return true;
      pump(20);
    }
    std::printf("  (the page is %.2f, not %.2f)\n", widths.empty() ? -1.0 : widths.back(), wanted);
    return false;
  };
  host.setScale(1.75);
  if (host.create(parent, 700, 420, html, bridgeScript(probeDescriptor()), "sonore-page-test")) {
    check(settles(400, 1.75), "a window the host made at 175% shows a page laid out at 400, not at 700");
    host.setScale(2.5);
    host.setSize(1000, 600);
    check(settles(400, 2.5), "and moved to a screen at 250%, the same page, larger");
    host.setScale(1.0);
    host.setSize(400, 240);
    check(settles(400, 1.0), "and in a host that says nothing of it, all of the page");
  }
  host.destroy();
  DestroyWindow(parent);
}

// The browser's own window inside an editor, and the webview's controller.
ICoreWebView2Controller* controllerOf(win32::WebViewHost& host);
template <ICoreWebView2Controller* win32::WebViewHost::*Member>
struct ControllerOf {
  friend ICoreWebView2Controller* controllerOf(win32::WebViewHost& host) { return host.*Member; }
};
template struct ControllerOf<&win32::WebViewHost::controller_>;
static BOOL CALLBACK findBrowserWindow(HWND hwnd, LPARAM found) {
  wchar_t name[64] = L"";
  GetClassNameW(hwnd, name, 64);
  if (std::wcscmp(name, L"Chrome_WidgetWin_1") != 0) return TRUE;
  *(HWND*) found = hwnd;
  return FALSE;
}

/** Keys as Windows brings them to the browser, to a page that uses one of them:
 *  that one is the page's, the other the host's. The browser asks the program
 *  first for a key with no character, and the page never saw one. */
static void testKeysFromWindows() {
  HWND parent = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"webview key test", WS_POPUP, -4000,
                                -4000, 720, 460, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  ShowWindow(parent, SW_SHOWNOACTIVATE);
  g_hostWindow = parent;
  g_hostKeysDown.clear();
  win32::WebViewHost host;
  std::vector<int> pageHad;
  bool ready = false;
  host.onMessage = [&](const BridgeMessage& m) {
    if (m.kind == BridgeMessage::Kind::Ready) ready = true;
    if (m.kind == BridgeMessage::Kind::CaptureKeys) host.captureKeys = m.value >= 0.5;
    if (m.kind == BridgeMessage::Kind::Set) pageHad.push_back((int) (m.value * 1000.0 + 0.5));
  };
  const std::string html = page("addEventListener('keydown',function(e){sonore.set(0,e.keyCode/1000);"
                                "if(e.key==='ArrowUp')e.preventDefault();});"
                                "addEventListener('keyup',function(e){if(e.keyCode===90)sonore.set(0,0.9);});");
  if (host.create(parent, 700, 420, html, bridgeScript(probeDescriptor()), "sonore-page-test")) {
    for (int i = 0; i < kPatience / 20 && !ready; ++i) pump(20);
    pump(300);
    BOOL browserKeys = -1;
    ICoreWebView2Settings* settings = nullptr;
    ICoreWebView2Settings3* more = nullptr;
    if (viewOf(host) && SUCCEEDED(viewOf(host)->get_Settings(&settings)) && settings) {
      if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&more))) && more) {
        more->get_AreBrowserAcceleratorKeysEnabled(&browserKeys);
        more->Release();
      }
      settings->Release();
    }
    check(browserKeys == FALSE, "F5, Ctrl+R and Ctrl+F are no browser's here: nothing reloads the page or opens a window over it");
    if (ICoreWebView2Controller* c = controllerOf(host)) c->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump(200);
    HWND browser = nullptr;
    EnumChildWindows(parent, findBrowserWindow, (LPARAM) &browser);
    const auto send = [browser](int key, bool down) {
      const LPARAM scan = 1 | ((LPARAM) MapVirtualKeyW((UINT) key, 0) << 16) | (key == VK_UP || key == VK_DELETE ? 1 << 24 : 0);
      PostMessageW(browser, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM) key, down ? scan : scan | (LPARAM) 0xC0000000);
    };
    for (int key : {VK_UP, VK_DELETE, VK_F2}) {
      send(key, true);
      send(key, false);
    }
    for (int i = 0; i < 250 && g_hostKeysDown.size() < 2; ++i) pump(20);
    pump(300);
    check(pageHad == std::vector<int>{VK_UP, VK_DELETE, VK_F2}, "an arrow, Delete and an F key are given to the page");
    check(g_hostKeysDown == std::vector<WPARAM>{VK_DELETE, VK_F2}, "...and the host has the two the page did not use, not the arrow it did");
    // Ctrl+Z is the host's, Ctrl let go of first. That Z is up again, and the
    // next is the page's to the end, with Ctrl held by then or not.
    pageHad.clear();
    const auto ctrl = [](bool held) {
      BYTE keys[256];
      GetKeyboardState(keys);
      keys[VK_CONTROL] = keys[VK_LCONTROL] = held ? 0x80 : 0;
      SetKeyboardState(keys);
    };
    ctrl(true);
    send('Z', true);
    for (int i = 0; i < 250 && g_hostKeysDown.size() < 3; ++i) pump(20);
    ctrl(false);
    const bool direct = pageHad.empty() && g_hostKeysDown.back() == 'Z';
    send('Z', false);
    for (int i = 0; i < 250 && pageHad.empty(); ++i) pump(20);
    send('Z', true);
    for (int i = 0; i < 250 && pageHad.size() < 2; ++i) pump(20);
    ctrl(true);
    send('Z', false);
    for (int i = 0; i < 100 && pageHad.size() < 3; ++i) pump(20);
    ctrl(false);
    check(direct && pageHad == std::vector<int>{900, 'Z', 900}, "a key the page saw go down comes up there, after a Ctrl+Z that was the host's");
  }
  host.destroy();
  g_hostWindow = nullptr;
  DestroyWindow(parent);
}

/** Hidden with a key and a knob held, by a page that will not hear them come
 *  up: hidden, it does not run. */
static void testHiddenWhileHeld() {
  HWND parent = CreateWindowExW(0, L"STATIC", L"webview hold test", WS_OVERLAPPEDWINDOW, 0, 0, 720, 460, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
  win32::WebViewHost host;
  int ons = 0, offs = 0, begins = 0, ends = 0;
  host.onMessage = [&](const BridgeMessage& m) {
    ons += m.kind == BridgeMessage::Kind::NoteOn;
    offs += m.kind == BridgeMessage::Kind::NoteOff && m.note == 60;
    begins += m.kind == BridgeMessage::Kind::GestureBegin;
    ends += m.kind == BridgeMessage::Kind::GestureEnd;
  };
  const std::string html = page("sonore.begin(0);sonore.noteOn(60,100);");
  if (host.create(parent, 700, 420, html, bridgeScript(probeDescriptor()), "sonore-page-test")) {
    for (int i = 0; i < kPatience / 20 && !(ons && begins); ++i) pump(20);
    check(ons == 1 && begins == 1 && offs == 0 && ends == 0, "a page holds a note and a knob");
    host.setVisible(false);
    check(offs == 1 && ends == 1, "and hidden, it holds neither");
  }
  host.destroy();
  check(offs == 1 && ends == 1, "...let go of once");
  DestroyWindow(parent);
}

/** A double click on a page's Load button. Each click opened a dialog, the
 *  second as the first closed. */
static void testAskedTwice() {
  HWND parent = CreateWindowExW(0, L"STATIC", L"webview ask test", WS_OVERLAPPEDWINDOW, 0, 0, 720, 460, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
  win32::WebViewHost host;
  std::string asked;
  bool done = false;
  host.onMessage = [&](const BridgeMessage& m) {
    if (m.kind == BridgeMessage::Kind::ChooseFile) asked += m.purpose + " ";
    if (m.kind == BridgeMessage::Kind::Set) done = true;
  };
  const auto heard = [&] {
    for (int i = 0; i < kPatience / 20 && !done; ++i) pump(20);
    done = false;
    return asked;
  };
  const std::string html = page("sonore.chooseFile('kick');sonore.chooseFile('kick');sonore.chooseFile('snare');"
                                "sonore.set(0,0.5);");
  if (host.create(parent, 700, 420, html, bridgeScript(probeDescriptor()), "sonore-page-test")) {
    check(heard() == "kick snare ", "a file asked for twice in a moment is asked for once");
    host.eval(fileAnswerScript("kick", ""));
    host.eval("sonore.chooseFile('kick');sonore.set(0,0.6);");
    check(heard() == "kick snare kick ", "and again as soon as it was answered");
  }
  host.destroy();
  DestroyWindow(parent);
}

/** A slider pressed and let go of without a move, in each of the ways a pointer
 *  lets go: the host hears the gesture end. On 'change' it did not, as that
 *  never comes when the value is what it was. */
static void testSliderLetGo(const std::string& html, const char* what) {
  // Last in the page, so that its rows are there when this listener runs.
  const std::string touch =
      "<script>window.addEventListener('sonore:ready',function(){var s=document.querySelector('input[type=range]');"
      "['pointerdown','pointerup','pointerdown','pointercancel'].forEach(function(t){"
      "s.dispatchEvent(new PointerEvent(t,{pointerId:1,bubbles:true}));});sonore.set(0,0.5);});</script>";
  const size_t end = html.rfind("</body>");
  HWND parent = CreateWindowExW(0, L"STATIC", L"webview slider test", WS_OVERLAPPEDWINDOW, 0, 0, 720, 460, nullptr,
                                nullptr, GetModuleHandleW(nullptr), nullptr);
  win32::WebViewHost host;
  std::string heard;
  bool done = false;
  host.onMessage = [&](const BridgeMessage& m) {
    if (m.kind == BridgeMessage::Kind::GestureBegin) heard += "begin ";
    if (m.kind == BridgeMessage::Kind::GestureEnd) heard += "end ";
    if (m.kind == BridgeMessage::Kind::Set) done = true;
  };
  if (end != std::string::npos &&
      host.create(parent, 700, 420, html.substr(0, end) + touch + html.substr(end), bridgeScript(probeDescriptor()),
                  "sonore-page-test"))
    for (int i = 0; i < kPatience / 20 && !done; ++i) pump(20);
  if (heard != "begin end begin end ") std::printf("  (heard: %s)\n", heard.c_str());
  check(heard == "begin end begin end ", what);
  host.destroy();
  DestroyWindow(parent);
}

/** The page the web editor guide starts a reader with. */
static std::string guidePage() {
  std::ifstream in(SONORE_WEB_EDITOR_GUIDE, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(in)), {});
  const std::string open = "#define SONORE_UI_HTML R\"HTML(";
  const size_t from = text.find(open), to = text.find(")HTML\"", from);
  return from == std::string::npos || to == std::string::npos ? std::string()
                                                              : text.substr(from + open.size(), to - from - open.size());
}

/** Instances made on several threads while others are removed, as a CLAP host
 *  may. One count lost, and the window that keeps the browser was still there
 *  when the plugin's module was gone. */
static void testHostsOnManyThreads() {
  using Hosts = win32::detail::BrowserKeepAlive;
  const int before = Hosts::hosts();
  win32::WebViewHost kept; // so that no thread but this one has the last
  std::atomic<int> ready{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&ready] {
      ++ready;
      while (ready < 4) {
      }
      for (int i = 0; i < 50000; ++i) {
        Hosts::hostCreated();
        Hosts::hostDestroyed();
      }
    });
  for (std::thread& t : threads) t.join();
  check(Hosts::hosts() == before + 1, "instances made and removed on several threads are all counted");
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── a web editor's page ──\n");
  testHostsOnManyThreads();

  // The runtime may be absent on a bare machine; the other GUI tests say so
  // and move on, and so does this one.
  const Outcome probe = run(page("sonore.set(0,0.5);"), kPatience, 0.5);
  if (!probe.created || probe.readies == 0) {
    std::printf("  ---- no WebView2 runtime here: not exercised ----\n");
    return 0;
  }
  check(probe.saw(0.5), "a page comes up and talks through the bridge");

  testDroppedFiles();
  testHostScale();
  testKeysFromWindows();
  testHiddenWhileHeld();
  testAskedTwice();
  testSliderLetGo(fallbackHtml(probeDescriptor()), "a slider of the generated panel is let go of, moved or not");
  testSliderLetGo(guidePage(), "...and one of the guide's page");

  // A page that tries to leave. Cancelled, it is still there 1.5 s later to
  // say so; followed, its document would have been replaced by the error page
  // of an address that cannot resolve, and the timer with it.
  {
    const Outcome o = run(page("sonore.set(0,0.1);"
                               "setTimeout(function(){location.href='https://sonore-test.invalid/';},50);"
                               "setTimeout(function(){sonore.set(0,0.2);},1500);"),
                          kPatience, 0.2);
    check(o.saw(0.2) && o.readies == 1,
          "a page that navigates to a remote address stays where it is");
  }

  // window.open, which on WebView2 opened a top-level browser window that
  // outlived the editor and the process.
  {
    const Outcome o = run(page("var w=window.open('about:blank');sonore.set(0,w?0.9:0.3);"), kPatience,
                          0.3);
    check(o.saw(0.3) && !o.saw(0.9), "window.open opens nothing and returns null");
  }

  // A remote iframe: refused before it loads, so nothing in it can reach the
  // bridge. The page still comes up around it.
  {
    const Outcome o = run(page("var f=document.createElement('iframe');"
                               "f.src='https://sonore-test.invalid/frame.html';"
                               "document.body.appendChild(f);"
                               "setTimeout(function(){sonore.set(0,0.4);},500);"),
                          kPatience, 0.4);
    check(o.saw(0.4), "a page with a remote iframe in it still comes up");
  }

  // Past what NavigateToString takes: a page carrying an inlined filmstrip or
  // font. 2.5 MB, well past the ~1.5 MB where it was refused.
  {
    const Outcome o = run(page("sonore.set(0,0.6);", std::string(2500000, 'x')), kPatience, 0.6);
    check(o.saw(0.6), "a 2.5 MB page comes up and talks through the bridge");
  }
  {
    const Outcome o =
        run(page("sonore.set(0,0.1);"
                 "setTimeout(function(){location.href='https://sonore-test.invalid/';},50);"
                 "setTimeout(function(){sonore.set(0,0.7);},1500);",
                 std::string(2500000, 'x')),
            kPatience, 0.7);
    check(o.saw(0.7) && o.readies == 1, "…and it cannot navigate away either");
  }

  // A key the page handles is the page's. The bridge passes the rest to the
  // host -- the spacebar is transport -- unless the page called
  // preventDefault. A page playing notes from the computer keyboard in a
  // WINDOW keydown listener had every key it took sent to the host as well:
  // the bridge's own window listener was added first, so it ran first and
  // found nothing prevented. The same handler on document was fine.
  {
    const Outcome o = run(
        page("['a','b','c'].forEach(function(k){document.body.dispatchEvent(new KeyboardEvent("
             "'keydown',{key:k,keyCode:k.toUpperCase().charCodeAt(0),bubbles:true,cancelable:true}));});"
             "setTimeout(function(){sonore.set(0,0.8);},300);") +
            "<script>window.addEventListener('keydown',function(e){if(e.key==='a')e.preventDefault();});"
            "document.addEventListener('keydown',function(e){if(e.key==='c')e.preventDefault();});"
            "</script>",
        kPatience, 0.8);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a key the page took in a window listener stays the page's (host got %d; "
                  "a key it left: %d, want 1; one it took on document: %d)",
                  o.hostGot('A'), o.hostGot('B'), o.hostGot('C'));
    check(o.saw(0.8) && o.hostGot('A') == 0 && o.hostGot('B') == 1 && o.hostGot('C') == 0, line);
  }

  // A key with no character is asked about the same way. The page's arrows
  // move its slider, Tab and Enter do what they do on any page, and what a
  // page has no use for goes on.
  {
    const std::string html =
        "<!doctype html><html><body><input id=s type=range><input id=t type=text><script>"
        "function press(id,k,c){var e=document.getElementById(id)||document.body;"
        "var ev=new KeyboardEvent('keydown',{key:k,keyCode:c,bubbles:true,cancelable:true});"
        "e.dispatchEvent(ev);return ev.defaultPrevented;}"
        "addEventListener('keydown',function(e){if(e.key==='Home')e.preventDefault();});"
        "addEventListener('sonore:ready',function(){press('','Delete',46);press('','ArrowLeft',37);press('','Home',36);"
        "press('s','Escape',27);press('t','F2',113);"
        "var left=!press('s','ArrowRight',39)&&!press('s','PageUp',33)&&!press('','Tab',9)&&!press('','Enter',13)&&"
        "!press('','Shift',16);"
        "setTimeout(function(){sonore.set(0,left?0.9:0.1);},300);});</script></body></html>";
    const Outcome o = run(html, kPatience, kYes, probeDescriptor(), kNo);
    check(o.hostKeys == std::vector<WPARAM>{VK_DELETE, VK_LEFT, VK_ESCAPE},
          "Delete, an arrow and Escape go on to the host, and not one the page took or a text field's");
    check(o.saw(kYes), "...and the arrows of a slider, Tab and Enter are left to the browser");
  }

  // Asked for by the page's own script, before anything is ready, as the
  // guide's samples do. A page that is ready is a new page to the plugin,
  // which forgets what the one before it asked for, and it forgot this.
  {
    const Outcome o = run("<!doctype html><html><body><script>sonore.onSpectrum(function(){},{input:true});"
                          "sonore.onPresets(function(){});"
                          "addEventListener('sonore:ready',function(){sonore.set(0,0.35);});</script></body></html>",
                          kPatience, 0.35);
    const size_t ready = o.asks.find("ready ");
    const std::string after = ready == std::string::npos ? std::string() : o.asks.substr(ready);
    check(after == "ready spectrum+input watch ",
          "a spectrum and presets asked for as the page loads are asked for once it is ready");
  }

  // A page that had the keyboard and is loaded again does not have it. Nothing
  // told the plugin, and the host never got another key.
  {
    const Outcome o = run(page("if(performance.getEntriesByType('navigation')[0].type==='reload'){sonore.set(0,0.85);}"
                               "else{sonore.captureKeys(true);setTimeout(function(){location.reload();},100);}"),
                          kPatience, 0.85);
    check(o.saw(0.85) && o.captures.size() > 1 && o.captures[o.captures.size() - 2] == 1 && o.captures.back() == 0,
          "a page that is loaded again gives the keyboard back");
  }

  // A text field keeps its keys; a slider does not type. The bridge took
  // every <input> for a text field, so once the user had touched an
  // <input type=range> -- every slider of the generated fallback page, and
  // of many a designed one -- the spacebar stopped at the page until focus
  // moved: tweak a knob, press play, nothing.
  {
    const std::string html =
        "<!doctype html><html><body><input id=s type=range><input id=c type=checkbox>"
        "<input id=t type=text><script>"
        "function press(id,k){var e=document.getElementById(id);e.focus();"
        "e.dispatchEvent(new KeyboardEvent('keydown',{key:k,keyCode:k.toUpperCase().charCodeAt(0),"
        "bubbles:true,cancelable:true}));}"
        "window.addEventListener('sonore:ready',function(){press('s',' ');press('c','q');"
        "press('t','w');setTimeout(function(){sonore.set(0,0.65);},300);});"
        "</script></body></html>";
    const Outcome o = run(html, kPatience, 0.65);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a slider or a checkbox with focus passes the spacebar on; a text field keeps "
                  "its keys (host got space %d, Q %d, W %d; want 1, 1, 0)",
                  o.hostGot(VK_SPACE), o.hostGot('Q'), o.hostGot('W'));
    check(o.saw(0.65) && o.hostGot(VK_SPACE) == 1 && o.hostGot('Q') == 1 && o.hostGot('W') == 0,
          line);
  }

  // ...and a text field keeps ALL its keys while it has focus, the page
  // having said nothing. The native side forwards Delete, the arrows, Tab
  // and every Ctrl shortcut to the host unless the keyboard was asked for,
  // and only a page that knew to call captureKeys asked: in any other text
  // field Delete deleted the DAW's selection, and Ctrl+V pasted nothing --
  // the licence overlay's activation code field among them. Real keys
  // cannot be sent from here; what is checked is that the bridge asks for
  // the keyboard while a text field has focus and gives it back after. The
  // test's window never has the system focus, so the browser moves the
  // focus without announcing it, and the page announces it itself.
  {
    const std::string html =
        "<!doctype html><html><body><input id=t type=text><input id=s type=range><script>"
        "function move(id){var e=document.getElementById(id);e.focus();"
        "e.dispatchEvent(new FocusEvent('focusin',{bubbles:true}));}"
        "window.addEventListener('sonore:ready',function(){move('t');"
        "setTimeout(function(){move('s');setTimeout(function(){sonore.set(0,0.45);},100);},100);});"
        "</script></body></html>";
    const Outcome o = run(html, kPatience, 0.45);
    std::string seen;
    for (int c : o.captures) seen += c ? '1' : '0';
    // A "give it back" before anything was taken is harmless; what matters is
    // one ask for the field, then one give-back for the slider.
    const size_t first = seen.find('1');
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a focused text field has the keyboard and a slider gives it back (asked: '%s', "
                  "want '10')",
                  seen.c_str());
    check(o.saw(0.45) && first != std::string::npos && seen.substr(first) == "10" &&
              seen.find_first_not_of('0') == first,
          line);
  }

  // sonore.format is the host's readout in the page's hands, and plugin.h's
  // formatParamValue is the host's: the two must print the same text. A VST3
  // host keeps a position in single precision, so REAPER hands 0 dB of a
  // -60..12 dB control back as 0.83333331 -- -0.0000014 dB -- which the host
  // shows as "0.0 dB" and the page showed as "-0.000 dB".
  {
    static ParamInfo params[2];
    params[0] = probeDescriptor().params[0];
    params[1].id = "gain";
    params[1].label = "Gain";
    params[1].unit = "dB";
    params[1].minValue = -60.0f;
    params[1].maxValue = 12.0f;
    params[1].defaultValue = 0.0f;
    PluginDescriptor desc = probeDescriptor();
    desc.params = params;
    desc.numParams = 2;
    const float zero = clampToRange(params[1], (float) toPlainValue(params[1], (double) 0.83333331f));
    char value[40], text[64];
    jsNumber(value, sizeof(value), (double) zero);
    formatParamValue(params[1], zero, text, sizeof(text));
    const Outcome o = run(page(std::string("sonore.set('probe',sonore.format('gain',") + value +
                               ")==='" + escapeForJs(text) + "'?0.9:0.1);"),
                          kPatience, kYes, desc, kNo);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "the page prints a value as the host does (%s, which the host shows as \"%s\")",
                  value, text);
    check(o.saw(kYes), line);
  }

  // And every other value: a quarter, a half, a step, one that rounds to
  // nothing from below. JavaScript rounds a tie away from zero and C to the
  // even digit, so 1.25 % was 1.3 on the page and 1.2 in the host.
  {
    static ParamInfo params[6];
    params[0] = probeDescriptor().params[0];
    const auto control = [](int i, const char* unit, float lo, float hi, int steps) {
      static const char* const ids[] = {"", "mix", "freq", "gain", "width", "eighths"};
      params[i].id = params[i].label = ids[i];
      params[i].unit = unit;
      params[i].minValue = lo;
      params[i].maxValue = hi;
      params[i].defaultValue = lo;
      params[i].stepCount = steps;
    };
    control(1, "%", 0.0f, 100.0f, 0);
    control(2, "Hz", 20.0f, 20000.0f, 0);
    control(3, "dB", -60.0f, 12.0f, 0);
    control(4, "", 0.0f, 2.0f, 0);
    control(5, "", -1.0f, 1.0f, 17);
    PluginDescriptor desc = probeDescriptor();
    desc.params = params;
    desc.numParams = 6;
    std::string table;
    int count = 0;
    const auto add = [&](int i, float v) {
      char value[40], text[64];
      jsNumber(value, sizeof(value), (double) v);
      formatParamValue(params[i], v, text, sizeof(text));
      table += std::string(count++ ? ",[" : "[") + std::to_string(i) + "," + value + ",'" + escapeForJs(text) + "']";
    };
    const float steps[] = {0.0f, 0.25f, 12.5f, 0.125f, 0.005f, 0.0625f};
    for (int i = 1; i < 6; ++i)
      for (int k = 0; k < 1700 && params[i].minValue + (float) k * steps[i] <= params[i].maxValue; ++k)
        add(i, params[i].minValue + (float) k * steps[i]);
    for (float v : {-0.0004f, -0.00049f, -0.004f, 0.155f, -0.155f, 0.05f}) add(v < 0.0f ? 3 : 4, v);
    const Outcome o = run(page("var t=[" + table + "],bad=0;t.forEach(function(r){var s=sonore.format(r[0],r[1]);"
                               "if(s!==r[2])bad++;});sonore.set(0,0.5);sonore.set(0,bad?bad/10000:0.9);"),
                          kPatience, kYes, desc, 0.5);
    char line[200];
    std::snprintf(line, sizeof(line), "...and so for %d values of five controls (%.0f differ)", count,
                  o.saw(kYes) || o.sets.empty() ? 0.0 : o.sets.back() * 10000.0);
    check(o.saw(kYes), line);
  }

  // A page's first frame shows the values the plugin has NOW. It draws from
  // the table in its 'sonore:ready' handler, before the editor's tick has
  // pushed anything, and a table holding the defaults drew every control at
  // its default for that frame and up to 33 ms after it. Nothing here ticks,
  // so what the page reads is only what the bridge was built with.
  {
    static const float now[1] = {0.25f};
    const Outcome o = run(page("var p=sonore.params[0];"
                               "sonore.set(0,(p.value===0.25&&sonore.get('probe')===0.25&&p.default===0)"
                               "?0.9:0.1);"),
                          kPatience, kYes, probeDescriptor(), kNo, now);
    check(o.saw(kYes), "a page opens on the values the plugin has now, not on its defaults");
  }

  // A stepped control on the page sits where the plugin puts it. The plugin
  // snaps a value to its step (clampToRange) and spreads the steps evenly
  // whatever the skew (toNormalisedValue); the page did neither, so a
  // switch set to 0.4 read 0.4 in sonore.get() while the plugin was Off,
  // and a skewed stepped knob pointed elsewhere than the host's lane.
  {
    static const char* modeNames[] = {"Off", "On"};
    static ParamInfo params[3];
    params[0] = probeDescriptor().params[0];
    params[1].id = "ratio";
    params[1].label = "Ratio";
    params[1].minValue = 1.0f;
    params[1].maxValue = 20.0f;
    params[1].defaultValue = 1.0f;
    params[1].stepCount = 20;
    params[1].skew = 0.5f;
    params[2].id = "mode";
    params[2].label = "Mode";
    params[2].minValue = 0.0f;
    params[2].maxValue = 1.0f;
    params[2].stepCount = 2;
    params[2].valueNames = modeNames;
    params[2].numValueNames = 2;
    PluginDescriptor desc = probeDescriptor();
    desc.params = params;
    desc.numParams = 3;
    char where[40], mode[40];
    jsNumber(where, sizeof(where), toNormalisedValue(params[1], 5.0));
    jsNumber(mode, sizeof(mode), (double) clampToRange(params[2], 0.4f));
    const Outcome o = run(
        page(std::string("var a=sonore.toNormalised('ratio',5),b=sonore.fromNormalised('ratio',") +
             where + ");sonore.set('mode',0.4);"
             "sonore.set('probe',Math.abs(a-" + where + ")<1e-6&&Math.abs(b-5)<1e-4&&"
             "sonore.get('mode')===" + mode + "?0.9:0.1);"),
        kPatience, kYes, desc, kNo);
    double sent = -1.0;
    for (size_t i = 0; i < o.sets.size(); ++i)
      if (o.setIndices[i] == 2) sent = o.sets[i];
    char line[240];
    std::snprintf(line, sizeof(line),
                  "a stepped control on the page is where the plugin has it (ratio 5 at %s, the "
                  "host's position; mode set to 0.4 reads and sends %s; sent %g)",
                  where, mode, sent);
    check(o.saw(kYes) && sent == (double) clampToRange(params[2], 0.4f), line);
  }

  // The page follows its window, however the window was resized. An LV2
  // host has no call to resize a ui:WindowsUI and resizes the widget's
  // window itself; the backend laid the webview out at the size it was last
  // TOLD, so the page stayed 700 wide in a 1000-wide window, with a dark
  // band beside it. Shown, because a webview nobody can see does not lay
  // its page out again.
  {
    HWND parent = CreateWindowExW(0, L"STATIC", L"webview resize test",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 1400, 900, nullptr, nullptr,
                                  GetModuleHandleW(nullptr), nullptr);
    win32::WebViewHost host;
    std::vector<double> widths;
    host.onMessage = [&widths](const BridgeMessage& m) {
      if (m.kind == BridgeMessage::Kind::Set) widths.push_back(m.value * 2000.0);
    };
    const std::string html =
        "<!doctype html><html><body><script>"
        "function tell(){sonore.set(0,window.innerWidth/2000);}"
        "window.addEventListener('resize',tell);window.addEventListener('sonore:ready',tell);"
        "</script></body></html>";
    double before = -1.0, after = -1.0;
    if (host.create(parent, 700, 420, html, bridgeScript(probeDescriptor()), "sonore-page-test")) {
      DWORD deadline = GetTickCount() + (DWORD) kPatience;
      while (widths.empty() && GetTickCount() < deadline) pump(20);
      pump(200);
      if (!widths.empty()) before = widths.back();
      SetWindowPos(host.hwnd(), nullptr, 0, 0, 1000, 600, SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
      deadline = GetTickCount() + 5000;
      while (GetTickCount() < deadline && !(widths.back() > 999.0 && widths.back() < 1001.0))
        pump(20);
      after = widths.empty() ? -1.0 : widths.back();
    }
    host.destroy();
    DestroyWindow(parent);
    pump(100);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a page follows its window when the host resizes the window itself (%.0f px, "
                  "then %.0f in a 1000 px window)",
                  before, after);
    check(before > 699.0 && before < 701.0 && after > 999.0 && after < 1001.0, line);
  }

  // A served page that reloads itself comes back. The editor lets go of its
  // copy of a page once NavigateToString has it, but a served page keeps
  // its copy while the editor is open, because a reload asks for it again.
  // The bridge comes back with it: WebView2 keeps the script and runs it on
  // each new document, so the editor's own copy goes once it is handed over.
  {
    const Outcome o = run(page("var n=performance.getEntriesByType('navigation')[0];"
                               "if(n&&n.type==='reload'){sonore.set(0,0.85);}"
                               "else{sonore.set(0,0.15);location.reload();}",
                               std::string(2500000, 'x')),
                          kPatience, 0.85);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a 2.5 MB served page that reloads itself comes back, bridge and all (before %d, "
                  "after %d, %d readies)",
                  o.saw(0.15) ? 1 : 0, o.saw(0.85) ? 1 : 0, o.readies);
    check(o.saw(0.15) && o.saw(0.85) && o.readies == 2, line);
  }

  // A page of ordinary size that reloads itself comes back as well. Up to
  // 1 MiB the page went by NavigateToString, and a reload of that had
  // nothing to reload from: the editor came back blank.
  {
    const Outcome o = run(page("var n=performance.getEntriesByType('navigation')[0];"
                               "if(n&&n.type==='reload'){sonore.set(0,0.85);}"
                               "else{sonore.set(0,0.15);location.reload();}"),
                          kPatience, 0.85);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a page of ordinary size that reloads itself comes back (before %d, after %d, "
                  "%d readies)",
                  o.saw(0.15) ? 1 : 0, o.saw(0.85) ? 1 : 0, o.readies);
    check(o.saw(0.15) && o.saw(0.85) && o.readies == 2, line);
  }

  // A page has an origin, its plugin's own. NavigateToString gave it none:
  // localStorage threw. Served, it works, what a page stores is there at the
  // next open of the same plugin, and another plugin -- every Sonore editor
  // shares one user-data folder -- does not see it. The token is new each
  // run, and taken away again at the end.
  {
    const std::string token = std::to_string(GetTickCount64() * 31u + GetCurrentProcessId());
    const std::string key = "'sonore-page-test-token'";
    const Outcome wrote =
        run(page("try{localStorage.setItem(" + key + ",'" + token + "');sonore.set(0,0.21);}"
                 "catch(e){sonore.set(0,0.29);}"),
            kPatience, 0.21, probeDescriptor(), 0.29);
    const std::string read = "var v=null;try{v=localStorage.getItem(" + key + ");}catch(e){}"
                             "sonore.set(0,v==='" + token + "'?0.31:0.39);";
    const Outcome other =
        run(page(read), kPatience, 0.31, probeDescriptor(), 0.39, nullptr, "sonore-page-test-other");
    const Outcome same =
        run(page(read + "try{localStorage.removeItem(" + key + ");}catch(e){}"), kPatience, 0.31,
            probeDescriptor(), 0.39);
    check(wrote.saw(0.21), "a page's localStorage works");
    check(same.saw(0.31), "...what it stored is there at the plugin's next open");
    check(other.saw(0.39) && !other.saw(0.31), "...and another plugin's page does not see it");
  }

  // What a closed editor keeps. The WebViewHost is a member of the plugin
  // instance and outlives every editor it shows, and it kept its copy of the
  // page and of the bridge until the plugin was removed: 2.5 MB here, in
  // each instance whose editor had ever been opened.
  {
    HWND parent = CreateWindowExW(0, L"STATIC", L"webview page test", WS_OVERLAPPEDWINDOW, 0, 0, 760,
                                  520, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    win32::WebViewHost host;
    bool shown = false;
    host.onMessage = [&shown](const BridgeMessage& m) {
      if (m.kind == BridgeMessage::Kind::Set && m.value > 0.549 && m.value < 0.551) shown = true;
    };
    const long long before = g_heapBytes.load();
    if (host.create(parent, 700, 420, page("sonore.set(0,0.55);", std::string(2500000, 'x')),
                    bridgeScript(probeDescriptor()), "sonore-page-test")) {
      const DWORD deadline = GetTickCount() + (DWORD) kPatience;
      while (!shown && GetTickCount() < deadline) pump(20);
      pump(200);
    }
    host.destroy();
    pump(200);
    const long long kept = g_heapBytes.load() - before;
    DestroyWindow(parent);
    pump(100);
    char line[200];
    std::snprintf(line, sizeof(line), "a closed editor keeps no copy of its 2.5 MB page (%lld bytes kept)",
                  kept);
    check(shown && kept < 256 * 1024, line);
  }

  // ── A page's folder (ui_assets.h, sonore_add_ui) ──
  for (int i = 0; i < 256; ++i) g_everyByte[i] = (unsigned char) i;
  const double kAnswer = 0.33; // 0.31 + 0.02: both modules, one importing the other
  {
    const Outcome o = run(modulePage("import {answer, deep} from './lib/answer.js';"
                                     "addEventListener('sonore:ready',()=>sonore.set(0,answer+deep));"),
                          kPatience, kAnswer, probeDescriptor(), -1.0, nullptr, "sonore-page-test", &kFolder);
    check(o.saw(kAnswer), "an ES module imports a module from the folder, which imports another from a folder with a space in its name");
  }
  {
    const Outcome o = run(page("fetch('data/bytes.bin').then(function(r){return r.arrayBuffer();}).then(function(b){"
                               "var a=new Uint8Array(b),ok=a.length===256;"
                               "for(var i=0;ok&&i<256;i++)ok=a[i]===i;sonore.set(0,ok?0.9:0.1);})"
                               ".catch(function(){sonore.set(0,0.1);});"),
                          kPatience, kYes, probeDescriptor(), kNo, nullptr, "sonore-page-test", &kFolder);
    check(o.saw(kYes), "a fetch from the folder brings back all 256 byte values exactly");
  }
  {
    const Outcome o = run(page("Promise.all([fetch('lib/answer.js'),fetch('data/bytes.bin'),fetch('missing.txt'),"
                               "fetch('lib/answer.js?v=2#x')]).then(function(r){"
                               "var js=(r[0].headers.get('content-type')||'').indexOf('text/javascript')===0;"
                               "var bin=(r[1].headers.get('content-type')||'')==='application/octet-stream';"
                               "sonore.set(0,js&&bin&&r[2].status===404&&r[3].status===200?0.9:0.1);})"
                               ".catch(function(){sonore.set(0,0.1);});"),
                          kPatience, kYes, probeDescriptor(), kNo, nullptr, "sonore-page-test", &kFolder);
    check(o.saw(kYes), "a script is served as JavaScript, bytes as bytes, a query is ignored, and a missing file is a 404");
  }
  {
    // As a player asks for a sound it jumps about in: a part, the end, and
    // past the end. Always given all of it, <audio> could not be sought in.
    const Outcome o = run(page("var ask=function(h){return fetch('data/bytes.bin',{headers:{Range:h}}).then(function(r){"
                               "return r.arrayBuffer().then(function(b){var a=new Uint8Array(b);return r.status+' '+"
                               "r.headers.get('content-range')+' '+a.length+' '+(a[0]||0)+' '+(a[a.length-1]||0);});});};"
                               "Promise.all([ask('bytes=10-19'),ask('bytes=250-'),ask('bytes=-2'),ask('bytes=256-')])"
                               ".then(function(r){sonore.set(0,r.join('|')==='206 bytes 10-19/256 10 10 19|"
                               "206 bytes 250-255/256 6 250 255|206 bytes 254-255/256 2 254 255|"
                               "416 bytes */256 0 0 0'?0.9:0.1);}).catch(function(){sonore.set(0,0.1);});"),
                          kPatience, kYes, probeDescriptor(), kNo, nullptr, "sonore-page-test", &kFolder);
    check(o.saw(kYes), "a part of a file is served when a part is asked for");
  }
  {
    const Outcome o = run(page("var w=new Worker('worker.js');w.onmessage=function(e){sonore.set(0,e.data);};"
                               "w.onerror=function(){sonore.set(0,0.1);};w.postMessage(0.35);"),
                          kPatience, 0.7, probeDescriptor(), kNo, nullptr, "sonore-page-test", &kFolder);
    check(o.saw(0.7), "a Web Worker starts from a script in the folder and answers");
  }
  {
    // WebGL2, drawn and read back: a context that exists but draws nothing
    // (a blocked GPU, a software path that is off) would still pass a test
    // that only asked getContext.
    const Outcome o = run(page("var c=document.createElement('canvas');c.width=c.height=4;"
                               "var gl=c.getContext('webgl2');if(!gl){sonore.set(0,0.1);return;}"
                               "gl.clearColor(1,0.5,0,1);gl.clear(gl.COLOR_BUFFER_BIT);"
                               "var p=new Uint8Array(4);gl.readPixels(1,1,1,1,gl.RGBA,gl.UNSIGNED_BYTE,p);"
                               "sonore.set(0,p[0]===255&&p[1]>120&&p[1]<136&&p[2]===0&&p[3]===255?0.9:0.1);"),
                          kPatience, kYes, probeDescriptor(), kNo, nullptr, "sonore-page-test", &kFolder);
    check(o.saw(kYes), "WebGL2 draws, and what it drew reads back");
  }
  {
    const Outcome o = run(page("fetch('lib/answer.js').then(function(r){sonore.set(0,r.status===404?0.9:0.1);})"
                               ".catch(function(){sonore.set(0,0.1);});"),
                          kPatience, kYes, probeDescriptor(), kNo);
    check(o.saw(kYes), "a page with no folder gets a 404 for a file, not a network error");
  }

  // The browser outlives the editor, for the next one. WebView2 shut its
  // whole process tree down a quarter of a second after the last webview
  // closed, so every reopen started Edge again: ~410 ms to a page showing
  // its values instead of ~120. A host's plugin instance outlives its
  // editors, and while one does the processes stay for the next open --
  // and once the last WebViewHost is gone, nothing of the keep-alive is
  // left behind, since the module may be unloaded next.
  // Which browser is asked about, not how many of this process's children
  // run: every Sonore editor shares one user-data folder, so when a test that
  // ran just before left its browser shutting down, this one joined that
  // browser -- not a child of this process -- and a count of children read 0
  // with the browser held and running.
  {
    double reopenedAt = -1.0;
    int windowsHeld = 0, ours = 0;
    DWORD browser = 0;
    bool browserRunning = false;
    {
      win32::WebViewHost instance; // never opened: the plugin instance holding the editor
      const Outcome first = run(page("sonore.set(0,0.4);"), kPatience, 0.4);
      pump(1000);
      browser = win32::detail::BrowserKeepAlive::browserProcessId();
      if (HANDLE h = browser ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, browser) : nullptr) {
        DWORD code = 0;
        browserRunning = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
        CloseHandle(h);
      }
      windowsHeld = ourWindows();
      ours = webviewProcesses();
      const Outcome again = run(page("sonore.set(0,0.6);"), kPatience, 0.6);
      reopenedAt = again.saw(0.6) && first.saw(0.4) ? 1.0 : -1.0;
    }
    pump(200);
    char line[200];
    std::snprintf(line, sizeof(line),
                  "a second after the last editor closed, WebView2 is still running for the next "
                  "(browser %lu %s, %d window held, %d processes of ours)",
                  (unsigned long) browser, browserRunning ? "running" : "not running", windowsHeld, ours);
    check(browserRunning && windowsHeld == 1, line);
    check(reopenedAt > 0.0, "...and the next editor comes up on it");
    std::snprintf(line, sizeof(line),
                  "nothing of it is left once the last WebViewHost is gone (%d windows)", ourWindows());
    check(ourWindows() == 0, line);
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE WEBVIEW PAGE PASSED\n");
  return g_failures == 0 ? 0 : 1;
}

#else
int main() { return 0; }
#endif
