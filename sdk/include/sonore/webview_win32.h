// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the Windows webview backend (Edge WebView2).
//
// Creates a child HWND the host can embed, hosts a WebView2 inside it, injects
// the `window.sonore` bridge before any page script runs, and pumps parameter
// and meter updates into the page on a timer.
//
// Design notes that are load-bearing:
//
//  - WebView2 comes up ASYNCHRONOUSLY (environment -> controller -> webview,
//    each via a COM completion handler). Every public method therefore has to
//    work BEFORE the webview exists: HTML, size and pending updates are stored
//    and applied on arrival. A DAW opens and closes editors far faster than
//    Edge initialises, so "not ready yet" is the normal case, not an edge one.
//
//  - The runtime may be ABSENT (older Windows without the Edge WebView2
//    Runtime). That degrades to a plain message in the child window, never a
//    failed plugin load, and never a silent black rectangle.
//
//  - The webview is created with a per-plugin user-data folder under %LOCALAPPDATA%.
//    Without an explicit folder WebView2 tries to write beside the host EXE,
//    which fails in Program Files and takes the whole editor down with it.
//
//  - The page is served from memory, as the answer to a request for an
//    address of the plugin's own that never leaves the process
//    (https://<plugin>.sonore.invalid/editor.html, loadPage), so a generated
//    UI is entirely self-contained, reloads like any page, and has an origin
//    of its own: localStorage works and is kept per plugin. And it STAYS the
//    page: every navigation away from it is
//    cancelled (webviewMayNavigate in gui.h), in the page and in its frames,
//    and window.open opens nothing. Before, a link or a script could take the
//    view to a remote site, which then held window.sonore and set parameters;
//    and a window.open popup was a top-level Edge window that outlived the
//    editor.
#pragma once

#if defined(_WIN32)

// windows.h defines min and max as MACROS, which turn any later std::min or
// std::max into a syntax error -- and only when this header happens to be
// included FIRST, which makes it an include-order landmine rather than a bug.
// WIN32_LEAN_AND_MEAN keeps winsock, RPC, OLE and the shell out.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>

#include <atomic>
#include <cstdlib>
#include <functional>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

#include "gui.h"
#include "win_class.h"

#if defined(SONORE_HAS_WEBVIEW2)
#include <WebView2.h>
#endif

namespace sonore {
namespace win32 {

inline std::wstring widen(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int) s.size(), nullptr, 0);
  std::wstring out((size_t) n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int) s.size(), out.data(), n);
  return out;
}

inline std::string narrow(const wchar_t* s) {
  if (!s) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return std::string();
  std::string out((size_t) (n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
  return out;
}

inline LRESULT CALLBACK hostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

/** THIS module, not the host EXE.
 *
 *  GetModuleHandle(nullptr) answers with whatever EXE happens to be running
 *  us, which for a plugin is the DAW. Registering a window class against the
 *  DAW is wrong twice over: the class would be shared with every other module
 *  in the process, and the next module here could not tell that it is the one
 *  to clear it away (win_class.h). */
inline HINSTANCE thisModule() {
  static HINSTANCE instance = [] {
    HMODULE module = nullptr;
    // The address of a function in this header. It is inline, so every module
    // that includes it has a copy of its own and each finds itself.
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR) &hostWndProc, &module);
    return (HINSTANCE) module;
  }();
  return instance;
}

/** The child window class name, unique to THIS module.
 *
 *  A fixed name was a bug with a very specific shape: the first Sonore plugin
 *  in a session registered it and worked, and the second -- a different .clap
 *  or .vst3, in the same DAW process -- got ERROR_CLASS_ALREADY_EXISTS,
 *  failed to make its child window, and showed the user an empty editor. One
 *  plugin looked fine; two did not, which is every real session.
 *
 *  The module's base address makes it unique, is stable for as long as the
 *  module is loaded -- but it is a STARTING POINT, not a guarantee. Modules
 *  are unloaded and reloaded over a session and a later one can be mapped
 *  where an earlier one used to live, so the name is settled by registration
 *  rather than assumed, and only once RegisterClassExW has accepted it. */
inline std::wstring& windowClassNameStorage() {
  static std::wstring name;
  return name;
}

inline const wchar_t* windowClassName() { return windowClassNameStorage().c_str(); }

inline ATOM registerWindowClass() {
  static ATOM atom = 0;
  if (atom) return atom;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = hostWndProc;
  wc.hInstance = thisModule();
  // MAKEINTRESOURCEW, not IDC_ARROW: that macro follows the project's UNICODE
  // setting and yields an LPSTR in ANSI builds, which LoadCursorW rejects. A
  // plugin is compiled inside somebody else's build, so never assume either.
  wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
  // A dark ground so an editor never flashes white before the page paints.
  // Windows owns it with the class, and deletes both together.
  wc.hbrBackground = CreateSolidBrush(RGB(13, 16, 20));
  atom = windowdetail::registerOwnClass(wc, L"SonoreWebViewHost", windowClassNameStorage());
  return atom;
}

#if defined(SONORE_HAS_WEBVIEW2)

/** One-method COM callback, refcounted. WebView2's creation API hands results
 *  back through these; a template keeps the three we need to one implementation. */
template <typename Interface, typename Arg1, typename Arg2>
class ComCallback final : public Interface { // final: Release() deletes it as itself
public:
  using Fn = std::function<HRESULT(Arg1, Arg2)>;
  explicit ComCallback(Fn fn) : fn_(std::move(fn)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(Interface)) {
      *ppv = static_cast<Interface*>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE Invoke(Arg1 a, Arg2 b) override { return fn_(a, b); }

private:
  Fn fn_;
  std::atomic<ULONG> refs_{1};
};

using EnvHandler = ComCallback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
                               HRESULT, ICoreWebView2Environment*>;
using ControllerHandler = ComCallback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
                                      HRESULT, ICoreWebView2Controller*>;
using SuspendHandler = ComCallback<ICoreWebView2TrySuspendCompletedHandler, HRESULT, BOOL>;
using MessageHandler = ComCallback<ICoreWebView2WebMessageReceivedEventHandler,
                                   ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*>;
using KeyHandler = ComCallback<ICoreWebView2AcceleratorKeyPressedEventHandler,
                               ICoreWebView2Controller*,
                               ICoreWebView2AcceleratorKeyPressedEventArgs*>;
using NavigationHandler = ComCallback<ICoreWebView2NavigationStartingEventHandler,
                                      ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs*>;
using NewWindowHandler = ComCallback<ICoreWebView2NewWindowRequestedEventHandler,
                                     ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs*>;
using ProcessFailedHandler = ComCallback<ICoreWebView2ProcessFailedEventHandler, ICoreWebView2*,
                                         ICoreWebView2ProcessFailedEventArgs*>;
using ResourceHandler = ComCallback<ICoreWebView2WebResourceRequestedEventHandler, ICoreWebView2*,
                                    ICoreWebView2WebResourceRequestedEventArgs*>;

/**
 * Keeps WebView2's processes running between one editor closing and the
 * next one opening.
 *
 * WebView2 shuts its whole process tree down -- browser, GPU, utility --
 * within a quarter of a second of the last webview closing, whatever still
 * holds the environment. So the shared environment above saved nothing on a
 * REOPEN: closing an editor and opening it again a few seconds later, which
 * is how anybody works with a plugin, started Edge from nothing every time.
 * Measured with the saturator's page, reopened three seconds after it
 * closed: the controller arrived in ~290 ms instead of ~40, and the page
 * showed its values ~410 ms after the host's open instead of ~120.
 *
 * What keeps the tree alive is a webview, so this is one: a controller
 * that never navigates, invisible, in a hidden window of its own. It is
 * asked for alongside an editor's -- after it, so the editor is first in
 * line -- and lives while any editor is open and for graceMs() after the
 * last one closes. That is a trade, and it is stated: the tree costs about
 * 130-170 MB of private memory while no editor is open, for that long (the
 * keep-alive itself adds one small renderer, ~3 MB, while editors are
 * open). The grace is the same half minute a hidden editor keeps its
 * renderer (webviewParkAfterMs in clap_wrapper.h); SONORE_WEBVIEW_KEEP_MS
 * sets it, and 0 turns this off and leaves WebView2 to itself.
 *
 * Released no later than the last WebViewHost is destroyed -- one lives in
 * every plugin instance, so that is before the module can be unloaded --
 * because the hidden window runs this module's window procedure, and a
 * window outliving its code crashes at the next message. Everything here
 * happens on the main thread, as everything else in this file does, but for
 * the making of a WebViewHost: a CLAP host may make its instances on any
 * thread while the main one removes others, so those are counted atomically.
 */
namespace detail {
class BrowserKeepAlive {
public:
  static constexpr UINT_PTR kTimerId = 2;

  /** The grace after the last editor closes, in ms; 0 or less is off. */
  static int graceMs() {
    static const int value = [] {
      char text[32]{};
      const DWORD n = GetEnvironmentVariableA("SONORE_WEBVIEW_KEEP_MS", text, sizeof(text));
      if (n == 0 || n >= sizeof(text)) return 30000;
      return std::atoi(text);
    }();
    return value;
  }

  /** An editor has the environment and is about to ask for its controller. */
  static void editorOpened(ICoreWebView2Environment* env) {
    State& s = state();
    ++s.openEditors;
    // Its browser died (crashed, or was ended): this controller holds
    // nothing any more, and it kept a new one from being made.
    if (s.lost) dropController();
    if (s.window && s.timing) {
      KillTimer(s.window, kTimerId);
      s.timing = false;
    }
    if (graceMs() <= 0 || s.controller || s.pending || !env) return;
    if (!s.window)
      s.window = CreateWindowExW(0, windowClassName(), L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                 thisModule(), nullptr);
    if (!s.window) return;
    s.pending = true;
    const unsigned generation = s.generation;
    auto* handler = new ControllerHandler([generation](HRESULT hr, ICoreWebView2Controller* c) -> HRESULT {
      State& st = state();
      // Released while it was being made: close what arrived, and leave the
      // flags alone -- they may already describe a newer request.
      if (generation != st.generation) {
        if (c) c->Close();
        return S_OK;
      }
      st.pending = false;
      if (FAILED(hr) || !c) return S_OK;
      c->put_IsVisible(FALSE);
      st.controller = c;
      st.controller->AddRef();
      ICoreWebView2* webview = nullptr;
      if (SUCCEEDED(c->get_CoreWebView2(&webview)) && webview) {
        // Only noted: nothing may be closed from inside this event.
        auto* failed = new ProcessFailedHandler(
            [](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
              COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
              if (args && SUCCEEDED(args->get_ProcessFailedKind(&kind)) &&
                  kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
                state().lost = true;
              return S_OK;
            });
        EventRegistrationToken token{};
        webview->add_ProcessFailed(failed, &token);
        failed->Release();
        webview->Release();
      }
      return S_OK;
    });
    if (FAILED(env->CreateCoreWebView2Controller(s.window, handler))) s.pending = false;
    handler->Release();
  }

  /** An editor that editorOpened counted has gone: its webview is closed. */
  static void editorClosed() {
    State& s = state();
    if (s.openEditors > 0) --s.openEditors;
    if (s.openEditors > 0 || !s.window) return;
    s.timing = SetTimer(s.window, kTimerId, (UINT) graceMs(), nullptr) != 0;
    if (!s.timing) release();
  }

  /** [any thread] CLAP lets a host create instances on any. */
  static void hostCreated() { state().liveHosts.fetch_add(1); }

  /** The last WebViewHost going means the module may be unloaded next. */
  static void hostDestroyed() {
    if (state().liveHosts.fetch_sub(1) == 1) release();
  }

  /** [any thread] How many WebViewHosts there are. */
  static int hosts() { return state().liveHosts.load(); }

  /** The grace ran out, on the hidden window's timer. */
  static void expired(HWND window) {
    KillTimer(window, kTimerId);
    State& s = state();
    s.timing = false;
    if (s.openEditors == 0) release();
  }

  static bool isKeepAliveWindow(HWND window) { return window && window == state().window; }

  /** The browser process the keep-alive holds, 0 while it holds none. Not
   *  necessarily a child of this process: every Sonore editor on the machine
   *  shares one user-data folder, so a browser another process started (a
   *  DAW, a test run just before) is the one this one joins. */
  static DWORD browserProcessId() {
    State& s = state();
    if (!s.controller) return 0;
    ICoreWebView2* webview = nullptr;
    UINT32 pid = 0;
    if (SUCCEEDED(s.controller->get_CoreWebView2(&webview)) && webview) {
      webview->get_BrowserProcessId(&pid);
      webview->Release();
    }
    return (DWORD) pid;
  }

private:
  struct State {
    HWND window = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    bool pending = false, timing = false;
    bool lost = false; ///< the controller's browser process has exited
    unsigned generation = 0;
    int openEditors = 0;
    std::atomic<int> liveHosts{0}; ///< a count lost would leave the window behind when the module goes
  };
  static State& state() {
    static State s;
    return s;
  }

  static void dropController() {
    State& s = state();
    s.lost = false;
    if (!s.controller) return;
    s.controller->Close();
    s.controller->Release();
    s.controller = nullptr;
  }

  static void release() {
    State& s = state();
    ++s.generation; // a controller still being made is closed when it lands
    s.pending = false;
    dropController();
    if (s.window) {
      if (s.timing) KillTimer(s.window, kTimerId);
      DestroyWindow(s.window);
      s.window = nullptr;
    }
    s.timing = false;
  }
};
} // namespace detail

#endif // SONORE_HAS_WEBVIEW2

/**
 * A webview embedded in a child window.
 *
 * Lifetime: create() makes the HWND immediately (so the host can embed it right
 * away) and kicks off WebView2 creation; the page arrives later. destroy()
 * tears everything down in the reverse order.
 */
class WebViewHost {
public:
  /** Called on the MAIN thread when the page sends a bridge message. */
  std::function<void(const BridgeMessage&)> onMessage;

  /**
   * Whether the PAGE wants the keyboard.
   *
   * False by default, and that default is the whole point. A webview with
   * focus swallows every keystroke, so a plugin whose editor is open eats the
   * spacebar -- and the spacebar is transport in every DAW there is. The user
   * clicks the plugin, presses play, and nothing happens; nothing looks
   * broken, and the plugin gets blamed.
   *
   * So keys are handed BACK to the host unless a page says it needs them,
   * which it does while a text field has focus. A page that never asks
   * behaves like a plugin with no text entry, which is most of them.
   */
  bool captureKeys = false;

#if defined(SONORE_HAS_WEBVIEW2)
  WebViewHost() { detail::BrowserKeepAlive::hostCreated(); }
  ~WebViewHost() {
    onMessage = nullptr; // whoever it told is being destroyed too
    destroy();
    detail::BrowserKeepAlive::hostDestroyed();
  }
#else
  WebViewHost() = default;
  ~WebViewHost() {
    onMessage = nullptr;
    destroy();
  }
#endif
  // Counted, so never copied: the window procedure holds `this` as well.
  WebViewHost(const WebViewHost&) = delete;
  WebViewHost& operator=(const WebViewHost&) = delete;

private:
  /** Set when the shared environment could not be had; read by create(). */
  [[maybe_unused]] bool runtimeMissing_ = false; // unread when built without WebView2
  [[maybe_unused]] int foldersTried_ = 0;        // likewise: see anotherFolder

public:

  /** The folder the page is served with (ui_assets.h), for a page that is
   *  not the plugin's own -- a test's. Before create(); without it create()
   *  takes the plugin's (registeredUiAssets), which is null for a plugin
   *  whose page is one string. */
  void setAssets(const UiAssets* assets) { assets_ = assets; }

  bool create(HWND parent, uint32_t width, uint32_t height, std::string html,
              std::string bridge, std::string userDataName) {
    if (hwnd_) return true;
    if (!assets_) assets_ = registeredUiAssets();
    width_ = width;
    height_ = height;
    html_ = std::move(html);
    bridge_ = std::move(bridge);
    userDataName_ = std::move(userDataName);
    status_.clear(); // the last editor's trouble, not this one's
#if defined(SONORE_HAS_WEBVIEW2)
    servedPage_ = servedPageFor(userDataName_);
#endif

    // WebView2 is COM, and COM needs this thread to be in a single-threaded
    // apartment. A DAW's main thread already is, in which case this returns
    // S_FALSE and we still balance it; RPC_E_CHANGED_MODE means the thread is
    // deliberately in a different apartment and must NOT be uninitialised by us.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    comInitialised_ = SUCCEEDED(co);

    if (!registerWindowClass()) return false;
    hwnd_ = CreateWindowExW(0, windowClassName(), L"", WS_CHILD | WS_CLIPCHILDREN | WS_VISIBLE,
                            0, 0, (int) width_, (int) height_, parent, nullptr, thisModule(),
                            nullptr);
    if (!hwnd_) return false;
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, (LONG_PTR) this);

#if defined(SONORE_HAS_WEBVIEW2)
    runtimeMissing_ = false;
    foldersTried_ = 0;
    startWebView();
    if (runtimeMissing_) {
      // Known NOW, not later: CreateCoreWebView2EnvironmentWithOptions
      // refuses synchronously when there is no runtime, and the refusal has
      // already run. Said here, every wrapper opens its native editor in
      // place of this one -- the plugin loses its designed face and keeps its
      // controls. Returning true left the user a window that said the
      // runtime was not installed, and nothing to turn.
      destroy();
      return false;
    }
    // The UI clock: parameter echoes and meters, ~30 Hz. Cheap, and it stops
    // the moment the editor closes.
    SetTimer(hwnd_, kTimerId, 33, nullptr);
    return true;
#else
    // No backend at all: the same answer, for the same fallback. The clock
    // and the `return true` stay in the branch above: after this return
    // they were unreachable, and /W4 says so (C4702) in every build without
    // the WebView2 SDK -- a generated project's, for one.
    destroy();
    return false;
#endif
  }

  void destroy() {
    holds_.letGo(onMessage);
    holds_.setShown(true, nullptr); // the next one is, until it is hidden
    // First, before anything is released: any handler that has not run yet
    // must find out it is too late while this object is still whole.
    alive_->store(false);
    alive_ = std::make_shared<std::atomic<bool>>(true);
    if (hwnd_) KillTimer(hwnd_, kTimerId);
#if defined(SONORE_HAS_WEBVIEW2)
    closeWebView();
    deaths_ = 0;
    waitingDeath_ = Death::None;
#endif
    if (hwnd_) {
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
    ready_ = false;
    // The keyboard was the PAGE's to ask for, and the page is gone. Kept, a
    // page closed or parked with a text field focused handed its claim to
    // the next one, which never asked: every key stayed in the editor, the
    // spacebar never reached the host, and nothing on the page said why.
    captureKeys = false;
    // And this editor's copy of the page and its bridge, which create() took
    // by value. This object is a member of the plugin instance and outlives
    // every editor it shows, so what it kept here stayed until the plugin
    // was removed: a generated page with an inlined filmstrip is 1.4 MB, in
    // each instance whose editor had ever been opened. The next create()
    // is handed both again.
    std::string().swap(html_);
    std::string().swap(bridge_);
    if (comInitialised_) {
      CoUninitialize();
      comInitialised_ = false;
    }
  }

#if defined(SONORE_HAS_WEBVIEW2)
  /** The path of the file the page sent along, or empty: from a runtime of
   *  before 2023, or for a file the page made itself. */
  static std::string pathOfFile(ICoreWebView2WebMessageReceivedEventArgs* args) {
    std::string path;
    ICoreWebView2WebMessageReceivedEventArgs2* more = nullptr;
    if (FAILED(args->QueryInterface(IID_PPV_ARGS(&more))) || !more) return path;
    ICoreWebView2ObjectCollectionView* sent = nullptr;
    if (SUCCEEDED(more->get_AdditionalObjects(&sent)) && sent) {
      IUnknown* object = nullptr;
      if (SUCCEEDED(sent->GetValueAtIndex(0, &object)) && object) {
        ICoreWebView2File* file = nullptr;
        LPWSTR raw = nullptr;
        if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&file))) && file) {
          if (SUCCEEDED(file->get_Path(&raw)) && raw) path = narrow(raw);
          if (raw) CoTaskMemFree(raw);
          file->Release();
        }
        object->Release();
      }
      sent->Release();
    }
    more->Release();
    return path;
  }
#endif

  /**
   * Hand the host back the keys the page does not want.
   *
   * WebView2 raises AcceleratorKeyPressed for what is pressed with Ctrl or
   * Alt and for keys with no character -- escape, delete, function and arrow
   * keys -- BEFORE the page sees them. Marking one handled stops the browser
   * acting on it, and reposting it to the window above ours puts it where a
   * DAW's key bindings live.
   *
   * Only with Ctrl or Alt down. Another key is the page's to use first, and
   * the bridge hands on the ones it did not: taken here, a page's keydown
   * never came, and the arrows meant for its knob moved the DAW's cursor.
   *
   * Only when the page has not asked for the keyboard. A page editing text
   * needs its space bar, and the two cannot both be true at once.
   */
  void installKeyForwarding() {
#if defined(SONORE_HAS_WEBVIEW2)
    if (!controller_) return;
    auto* handler = new KeyHandler(
        [this](ICoreWebView2Controller*,
               ICoreWebView2AcceleratorKeyPressedEventArgs* args) -> HRESULT {
          if (!args || captureKeys) return S_OK;
          COREWEBVIEW2_KEY_EVENT_KIND kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
          UINT key = 0;
          args->get_KeyEventKind(&kind);
          args->get_VirtualKey(&key);
          const bool down = kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN ||
                            kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN;
          if (key >= 256) return S_OK;
          // What went down to the host comes up there, Ctrl let go of or not.
          const bool ours = down ? GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0 : tookKey_[key];
          tookKey_[key] = down && ours;
          if (!ours) return S_OK;
          args->put_Handled(TRUE);
          // To the window ABOVE the plugin's, which is the host's. Posting
          // rather than sending: this is inside the webview's own event
          // handler, and a DAW that opened a dialog in response would be
          // re-entering it.
          if (HWND parent = GetParent(hwnd_))
            PostMessageW(parent, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM) key, 0);
          return S_OK;
        });
    EventRegistrationToken token{};
    controller_->add_AcceleratorKeyPressed(handler, &token);
    handler->Release();
#endif
  }

  HWND hwnd() const { return hwnd_; }
  /** The platform window this view lives in, as an opaque handle: an HWND on
   *  Windows, a GtkWidget* under GTK, an NSView* on macOS. Only a modal
   *  dialog needs it, and only so the dialog is owned by the editor rather
   *  than floating loose behind the DAW. */
  void* nativeWindow() const { return (void*) hwnd_; }
  /** The platform-neutral name every backend exposes, so the wrapper's GUI code
   *  is written once rather than once per OS. */
  void* handle() const { return (void*) hwnd_; }
  bool ready() const { return ready_; }
  /** Why there is no webview, when there isn't one. Empty means healthy.
   *  A host that logs this gets a real answer instead of a blank rectangle. */
  const std::string& status() const { return status_; }

  /**
   * How many device pixels the host says one of the page's is worth.
   *
   * The host makes the window that much bigger, or, saying nothing, not at
   * all. WebView2 left to itself asks the SCREEN, times the size of text the
   * user chose in Windows, and wherever the two differ the page is laid out
   * in a space that is not the window's: at 150% in a host that never said so
   * the page was cut off at two thirds, and in one with a zoom of its own it
   * filled a corner. May be called before create(); never called, the screen
   * decides.
   */
  void setScale(double scale) {
    if (!(scale > 0.0)) return;
    scale_ = scale;
    applyScale();
  }

  void setSize(uint32_t width, uint32_t height) {
    width_ = width;
    height_ = height;
    if (hwnd_) SetWindowPos(hwnd_, nullptr, 0, 0, (int) width, (int) height,
                            SWP_NOZORDER | SWP_NOMOVE | SWP_NOACTIVATE);
    layout();
  }

  /**
   * Hiding SUSPENDS, showing resumes.
   *
   * Hosts hide editors far more often than they close them, and before this
   * a hidden editor kept its renderer fully warm: webview_bench measured
   * hiding six editors at -0.1 MB. Telling WebView2 the view is invisible
   * lets it drop rendering resources, and TrySuspend freezes the renderer
   * the way a background browser tab is frozen -- DOM and JS state intact,
   * which is exactly the difference between this and destroying the editor.
   *
   * Two details are load-bearing:
   *
   * - put_IsVisible(FALSE) must come BEFORE TrySuspend, which refuses while
   *   the view is visible. The result callback is deliberately a no-op: a
   *   refused suspend (a navigation in flight, devtools open) just means the
   *   renderer stays warm, which was yesterday's behaviour.
   *
   * - eval() must go quiet while hidden -- see the guard there. The meter
   *   tick keeps arriving from the wrapper, and ExecuteScript on a suspended
   *   renderer RESUMES it, so one frame of an invisible meter would undo the
   *   whole saving forever.
   */
  void setVisible(bool visible) {
    holds_.setShown(visible, onMessage); // before it is frozen with a note on
    if (hwnd_) ShowWindow(hwnd_, visible ? SW_SHOW : SW_HIDE);
    visible_ = visible;
#if defined(SONORE_HAS_WEBVIEW2)
    // Died while nobody was looking: brought back now that somebody is.
    if (visible && waitingDeath_ != Death::None) {
      const Death death = waitingDeath_;
      waitingDeath_ = Death::None;
      recover(death);
      if (death == Death::Browser) return; // a new one, on its way
    }
    if (!ready_ || !controller_) return;
    if (visible) {
      controller_->put_IsVisible(TRUE);
      ICoreWebView2_19* v19 = nullptr;
      if (webview_ && SUCCEEDED(webview_->QueryInterface(IID_PPV_ARGS(&v19))) && v19) {
        v19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
        v19->Release();
      }
      ICoreWebView2_3* v3 = nullptr;
      if (webview_ && SUCCEEDED(webview_->QueryInterface(IID_PPV_ARGS(&v3))) && v3) {
        v3->Resume();
        v3->Release();
      }
    } else {
      controller_->put_IsVisible(FALSE);
      // Freezing alone stops CPU but returns almost no memory -- measured at
      // -1.9 MB across six hidden editors. The LOW memory target is the API
      // built for a hidden view: the renderer purges caches and runs an
      // aggressive GC, and THAT is where the commit comes back. Set before
      // the suspend, so the purge happens while the renderer can still run.
      ICoreWebView2_19* v19 = nullptr;
      if (webview_ && SUCCEEDED(webview_->QueryInterface(IID_PPV_ARGS(&v19))) && v19) {
        v19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
        v19->Release();
      }
      ICoreWebView2_3* v3 = nullptr;
      if (webview_ && SUCCEEDED(webview_->QueryInterface(IID_PPV_ARGS(&v3))) && v3) {
        // The result is deliberately ignored: a refused suspend (navigation in
        // flight, devtools open) just leaves the renderer warm, which was the
        // old behaviour. Both calls were verified succeeding -- S_OK, ok=1 --
        // while this was being measured; the numbers in webview_bench are the
        // real observability.
        auto* done = new SuspendHandler([](HRESULT, BOOL) -> HRESULT { return S_OK; });
        v3->TrySuspend(done);
        done->Release();
        v3->Release();
      }
    }
#endif
  }

  /** Run JS in the page. Silently ignored until the webview exists: callers
   *  are timers and parameter echoes, and dropping one frame of a meter while
   *  Edge starts is correct behaviour, not an error to report. */
  void eval(const std::string& js) {
#if defined(SONORE_HAS_WEBVIEW2)
    // Nothing to say is nothing to send: an empty ExecuteScript is still a
    // round trip that wakes the renderer, and a tick with no change is empty.
    if (js.empty() || !ready_ || !webview_) return;
    // Silent while hidden, and not merely as an optimisation: ExecuteScript
    // on a suspended renderer WAKES it, so the wrapper's 33 ms meter tick
    // would resurrect every hidden editor within one frame of it suspending.
    // Nothing is lost -- the tick keeps running, and the first one after
    // setVisible(true) repaints the meters from current state.
    if (!visible_) return;
    webview_->ExecuteScript(widen(js).c_str(), nullptr);
#else
    (void) js;
#endif
  }

  /** Called by the window procedure on WM_TIMER. */
  std::function<void()> onTick;

private:
  static constexpr UINT_PTR kTimerId = 1;

  void applyScale() {
#if defined(SONORE_HAS_WEBVIEW2)
    ICoreWebView2Controller3* scaled = nullptr;
    if (!controller_ || !(scale_ > 0.0) || FAILED(controller_->QueryInterface(IID_PPV_ARGS(&scaled))) || !scaled) return;
    scaled->put_ShouldDetectMonitorScaleChanges(FALSE);
    scaled->put_RasterizationScale(scale_);
    scaled->Release();
#endif
  }

  void layout() {
#if defined(SONORE_HAS_WEBVIEW2)
    if (controller_) {
      RECT r{0, 0, (LONG) width_, (LONG) height_};
      controller_->put_Bounds(r);
    }
#endif
  }

  /** A last-resort face when there is no webview at all: centred text, drawn by
   *  the window procedure. Better than a black rectangle the user can't read.
   *  Also reported to the debugger and stderr: "the editor is blank" is
   *  otherwise the least actionable bug report a user can send. */
  void setStatusText(std::string text) {
    status_ = std::move(text);
    const std::string line = "[sonore:webview] " + status_ + "\n";
    OutputDebugStringA(line.c_str());
    std::fputs(line.c_str(), stderr);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, TRUE);
  }

#if defined(SONORE_HAS_WEBVIEW2)
  /**
   * One WebView2 environment for the whole binary, and one user-data folder
   * for ALL Sonore plugins.
   *
   * Both halves exist for the same measured reason. WebView2 shares the
   * browser and GPU processes between webviews created against the SAME
   * user-data folder and runtime version -- and the folder used to be
   * per-plugin, which GUARANTEED two different Sonore plugins in one session
   * paid for two complete browser trees. webview_bench measured it: the
   * second plugin's first editor cost +152 MB where a shared-tree editor
   * costs ~30 MB. The folder is now one per vendor, so every Sonore editor
   * in a host shares one browser and one GPU process, and only the ~30 MB
   * renderer is per-editor.
   *
   * The environment SINGLETON is the in-process half: creating an
   * environment per editor open redid async startup work per open and could
   * never share the object. One static, callbacks queued while creation is
   * in flight, all on the main STA thread so there is nothing to lock. A
   * FAILED creation is deliberately not cached -- the ordinary failure is
   * "runtime not installed", and a user who installs it mid-session should
   * get an editor on the next open, not a cached refusal.
   *
   * What survives from the old comment, because it is the part that was
   * always load-bearing: the folder lives under LOCALAPPDATA. Letting
   * WebView2 default to the host EXE's directory fails inside Program Files
   * and takes the editor down with it.
   *
   * One folder for everybody is also one that somebody else can hold. A
   * folder has one browser, and a second process gets no webview from it
   * unless it asks with the very settings the browser was started with: a
   * host with WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS set, a session of
   * another desktop. Every other Sonore editor on the machine then said "The
   * webview could not be created" for as long as that one was open. So a
   * folder that gives nothing is left for the next of a few (anotherFolder).
   */
  struct Shared {
    ICoreWebView2Environment* env = nullptr;
    std::vector<std::function<void(ICoreWebView2Environment*)>>* pending = nullptr;
    int folder = 0;
    HRESULT error = S_OK; ///< why `env` is null, once a creation has failed
  };
  static Shared& shared() {
    static Shared s;
    return s;
  }
  static constexpr int kFolders = 4;

  /** `failed` gave no webview (null: no environment came at all). Whether to
   *  start again: false when this editor has tried every folder. The first
   *  editor to say so moves everyone on; one that failed beside it finds
   *  that done. The environment left is not released: another editor's
   *  handler may still be on its way with it, and there are kFolders at
   *  most. */
  bool anotherFolder(ICoreWebView2Environment* failed) {
    if (++foldersTried_ >= kFolders) return false;
    Shared& s = shared();
    if (s.env == failed && !s.pending) {
      s.env = nullptr;
      s.folder = (s.folder + 1) % kFolders;
    }
    return true;
  }

  static void sharedEnvironment(std::function<void(ICoreWebView2Environment*)> onReady) {
    Shared& s = shared();
    if (s.env) {
      onReady(s.env);
      return;
    }
    if (s.pending) { // creation already in flight: join it
      s.pending->push_back(std::move(onReady));
      return;
    }

    wchar_t appData[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", appData, MAX_PATH)) {
      onReady(nullptr);
      return;
    }
    std::wstring folder = std::wstring(appData) + L"\\Sonore\\WebView2";
    if (s.folder > 0) folder += L"-" + std::to_wstring(s.folder + 1);
    createFolders(folder);

    s.pending = new std::vector<std::function<void(ICoreWebView2Environment*)>>();
    s.pending->push_back(std::move(onReady));

    auto* handler = new EnvHandler([](HRESULT hr, ICoreWebView2Environment* created) -> HRESULT {
      Shared& done = shared();
      done.error = hr;
      if (SUCCEEDED(hr) && created) {
        done.env = created;
        created->AddRef(); // process-lifetime, on purpose: every future editor uses it
      } else {
        created = nullptr;
      }
      auto* waiters = done.pending;
      done.pending = nullptr; // cleared BEFORE the callbacks, so a retry from one is clean
      for (auto& waiter : *waiters) waiter(created);
      delete waiters;
      return S_OK;
    });
    const HRESULT hr =
        CreateCoreWebView2EnvironmentWithOptions(nullptr, folder.c_str(), nullptr, handler);
    handler->Release();
    if (FAILED(hr)) {
      s.error = hr;
      auto* waiters = s.pending;
      s.pending = nullptr;
      for (auto& waiter : *waiters) waiter(nullptr);
      delete waiters;
    }
  }

  /** Create this editor's webview once the shared environment is ready --
   *  if the object these callbacks were made for is still there.
   *
   *  WebView2 starts asynchronously and takes a few hundred milliseconds. A
   *  user who opens an editor and closes it inside that window -- clicking
   *  the wrong plugin, or a host that probes an editor to measure it -- had
   *  the completion handler fire into freed memory, because the handlers held
   *  a bare `this`. It is a crash you cannot reproduce by hand reliably and
   *  which lands on whoever happens to close a window quickly.
   *
   *  A token both sides share settles it: destroy() marks this generation
   *  dead and starts a new one, so a late handler can tell it is late. */
  void startWebView() {
    auto alive = alive_;
    sharedEnvironment([this, alive](ICoreWebView2Environment* env) {
      if (!alive->load()) return; // the editor closed while Edge was starting
      if (!env) {
        const bool absent = shared().error == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        if (!absent && anotherFolder(nullptr)) {
          startWebView();
          return;
        }
        // Synchronously, from inside create(), when the runtime is absent:
        // create() sees this and reports failure. Asynchronously -- an
        // environment that failed to start after all -- the window is
        // already the host's, and the message is what is left to show.
        runtimeMissing_ = true;
        setStatusText(absent ? "Microsoft Edge WebView2 Runtime is not installed."
                             : "The webview could not be created.");
        return;
      }
      auto* controllerHandler =
          new ControllerHandler([this, alive, env](HRESULT hr2, ICoreWebView2Controller* c) -> HRESULT {
            if (!alive->load()) {
              // Closed while the controller was being built. It arrived after
              // its window did not: close it, or a live controller sits
              // parented to a destroyed HWND for the life of the process.
              if (c) c->Close();
              return S_OK;
            }
            if (FAILED(hr2) || !c) {
              controllerFailed(env);
              return S_OK;
            }
            foldersTried_ = 0;
            controller_ = c;
            controller_->AddRef();
            controller_->get_CoreWebView2(&webview_);
            if (!webview_) {
              setStatusText("The webview could not be created.");
              return S_OK;
            }
            configure();
            installKeyForwarding();
            ready_ = true;
            applyScale();
            layout();
            // Inject the bridge so it exists before ANY page script, then load.
            // WebView2 runs it on every document from here on; ours is kept,
            // as the page is, for the webview that replaces this one if its
            // browser dies (recover), and let go in destroy().
            webview_->AddScriptToExecuteOnDocumentCreated(widen(bridge_).c_str(), nullptr);
            loadPage(env);
            return S_OK;
          });
      const HRESULT asked = env->CreateCoreWebView2Controller(hwnd_, controllerHandler);
      // The API holds its own reference now; keeping ours would leak the
      // handler once per editor open.
      controllerHandler->Release();
      if (FAILED(asked)) { // refused at once: the handler never runs
        controllerFailed(env);
        return;
      }
      // Second in line, behind this editor's own controller.
      detail::BrowserKeepAlive::editorOpened(env);
      keepAliveCounted_ = true;
    });
  }

  void controllerFailed(ICoreWebView2Environment* env) {
    closeWebView(); // its place in the keep-alive; there is no webview
    if (anotherFolder(env)) startWebView();
    else setStatusText("The webview could not be created.");
  }

  void configure() {
    ICoreWebView2Settings* settings = nullptr;
    if (SUCCEEDED(webview_->get_Settings(&settings)) && settings) {
      // A plugin face is an appliance, not a browser: no dev tools, no context
      // menu, no status bar, and no zoom gesture that would desync the layout
      // from the size the host was told.
      settings->put_AreDefaultContextMenusEnabled(FALSE);
      settings->put_AreDevToolsEnabled(FALSE);
      settings->put_IsStatusBarEnabled(FALSE);
      settings->put_IsZoomControlEnabled(FALSE);
      settings->put_AreHostObjectsAllowed(FALSE);
      settings->put_IsWebMessageEnabled(TRUE);
      // Nor F5, Ctrl+R, Ctrl+F, Ctrl+P or Ctrl+J, which the browser took for
      // itself while a text field had the keyboard: the page was loaded again
      // and what had been typed was gone, or a window of Edge's opened. Copy,
      // paste and undo are not among them. A runtime from before 2021 has no
      // such setting.
      ICoreWebView2Settings3* keys = nullptr;
      if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&keys))) && keys) {
        keys->put_AreBrowserAcceleratorKeysEnabled(FALSE);
        keys->Release();
      }
      settings->Release();
    }

    EventRegistrationToken token{};
    auto* messageHandler =
        new MessageHandler([this](ICoreWebView2*,
                                  ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
          if (!args || !onMessage) return S_OK;
          LPWSTR raw = nullptr;
          if (SUCCEEDED(args->TryGetWebMessageAsString(&raw)) && raw) {
            BridgeMessage msg = parseBridgeMessage(narrow(raw));
            if (msg.kind == BridgeMessage::Kind::Dropped && !takeDropped(msg, pathOfFile(args))) {
              CoTaskMemFree(raw);
              return S_OK;
            }
            if (msg.kind == BridgeMessage::Kind::Key) {
              // A key the page passed on: to the host, the way the
              // accelerator handler sends the rest. Come up here, it is not
              // still down there: Ctrl was let go of first.
              if (msg.index > 0 && msg.index < 256 && msg.value < 0.5) tookKey_[msg.index] = false;
              if (!captureKeys && msg.index > 0 && msg.index < 256)
                if (HWND parent = GetParent(hwnd_))
                  PostMessageW(parent, msg.value >= 0.5 ? WM_KEYDOWN : WM_KEYUP,
                               (WPARAM) msg.index, 0);
            } else {
              holds_.deliver(onMessage, msg);
            }
            CoTaskMemFree(raw);
          }
          return S_OK;
        });
    webview_->add_WebMessageReceived(messageHandler, &token);
    // The webview holds the subscription's reference for its own lifetime.
    messageHandler->Release();

    // The page stays the page: see webviewMayNavigate. One handler for the
    // top document and for frames -- FrameNavigationStarting is the frames'.
    auto* navigationHandler =
        new NavigationHandler([this](ICoreWebView2*,
                                     ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
          if (!args) return S_OK;
          LPWSTR uri = nullptr;
          const bool allowed = SUCCEEDED(args->get_Uri(&uri)) && uri &&
                               (webviewMayNavigate(narrow(uri)) || servedPage_ == uri);
          if (uri) CoTaskMemFree(uri);
          if (!allowed) args->put_Cancel(TRUE);
          return S_OK;
        });
    webview_->add_NavigationStarting(navigationHandler, &token);
    webview_->add_FrameNavigationStarting(navigationHandler, &token);
    navigationHandler->Release();

    // Handled, with no new window given: window.open returns null. Unhandled,
    // WebView2 opened a top-level browser window that outlived the editor.
    auto* newWindowHandler =
        new NewWindowHandler([](ICoreWebView2*,
                                ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
          if (args) args->put_Handled(TRUE);
          return S_OK;
        });
    webview_->add_NewWindowRequested(newWindowHandler, &token);
    newWindowHandler->Release();

    // Posted, not done here: WebView2 allows no closing or reloading from
    // inside this event, and a message to this editor's window dies with it.
    auto* failedHandler = new ProcessFailedHandler(
        [this](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
          COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
          if (!args || FAILED(args->get_ProcessFailedKind(&kind))) return S_OK;
          // The rest -- GPU, utility, a frame's -- the browser replaces by
          // itself, and a page that is only slow may yet answer.
          if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
            PostMessageW(hwnd_, kPageDiedMessage, (WPARAM) Death::Browser, 0);
          else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED)
            PostMessageW(hwnd_, kPageDiedMessage, (WPARAM) Death::Page, 0);
          return S_OK;
        });
    webview_->add_ProcessFailed(failedHandler, &token);
    failedHandler->Release();
  }

  static constexpr UINT kPageDiedMessage = WM_APP + 1;
  enum class Death { None, Page, Browser };

  /** The webview and its place in the keep-alive, not the window. */
  void closeWebView() {
    for (bool& key : tookKey_) key = false; // their releases go elsewhere
    if (controller_) {
      controller_->Close();
      controller_->Release();
      controller_ = nullptr;
    }
    if (webview_) {
      webview_->Release();
      webview_ = nullptr;
    }
    // After the close, so the browser this editor used is still held while
    // it lets go: the last editor out starts the keep-alive's grace.
    if (keepAliveCounted_) {
      keepAliveCounted_ = false;
      detail::BrowserKeepAlive::editorClosed();
    }
  }

  /**
   * The page's process has gone: it crashed, ran out of memory, or was
   * ended -- and with the browser's, which every Sonore editor in the
   * session shares, every one of them went at once. Unanswered, the editor
   * stayed a dead rectangle until the user closed it and opened it again,
   * with nothing on it to say so.
   *
   * A dead page is loaded again into the webview it had; a dead browser
   * takes the webview with it, so that one is made anew. The page says
   * ready as it does at every load and is told the plugin's values then.
   * Three times within a minute of each other is a page that will not stay
   * up, and says so instead -- as webview_gtk.h does.
   */
  void recover(Death death) {
    if (!webview_) return;
    holds_.letGo(onMessage);
    if (!webview_) return;
    if (!visible_) { // no work for a face nobody sees; setVisible comes back
      if (waitingDeath_ != Death::Browser) waitingDeath_ = death;
      return;
    }
    // The keyboard was the dead page's to ask for (see destroy), and its
    // notes and gestures were let go of when it died.
    captureKeys = false;
    const ULONGLONG now = GetTickCount64();
    if (now - diedAtMs_ > 60000) deaths_ = 0;
    diedAtMs_ = now;
    if (++deaths_ > 3) {
      ready_ = false;
      closeWebView();
      setStatusText("This interface keeps stopping. Close the window and open it again.");
      return;
    }
    if (death == Death::Page) {
      if (servedPage_.empty() || FAILED(webview_->Navigate(servedPage_.c_str()))) webview_->Reload();
      return;
    }
    ready_ = false;
    closeWebView();
    startWebView();
  }

  /** The address the page is served at: https://<label>.sonore.invalid/
   *  editor.html, the label made from the plugin's id. .invalid is reserved
   *  and never resolves, so the request cannot leave the process even if the
   *  handler were missing. One per plugin because the address is the page's
   *  origin, and an origin is what localStorage and IndexedDB are kept by:
   *  every Sonore editor shares one user-data folder, so a shared address
   *  would have handed one vendor's plugin another's stored settings. The
   *  label is the id's letters and digits, lowered, the rest made hyphens,
   *  and a hash of the whole id, so two ids that read alike stay apart. */
  static std::wstring servedPageFor(const std::string& id) {
    // uiOriginLabel is ASCII, so widening it is exact.
    return L"https://" + widen(uiOriginLabel(id)) + L".sonore.invalid/editor.html";
  }

  /** The page, as the answer to a request for servedPage_, from memory.
   *
   *  It went by NavigateToString up to 1 MiB, and only past that by this
   *  road, since NavigateToString refuses more than 2 MB of data: URL (the
   *  page base64-encoded, about 1.5 MB of HTML) without a word: measured, a
   *  1.9 MB page left the editor blank. But a page NavigateToString gave has
   *  nothing to reload from: one that called location.reload() came back
   *  blank. And it had no origin of its own -- localStorage threw. Served,
   *  every page reloads, and stores what it stores under its plugin's
   *  address. The copy is kept while the editor is open, as the answer to
   *  every request, and let go in destroy(). Only with no environment to
   *  make a response in does the page go by NavigateToString.
   *
   *  The page's FOLDER is answered here too (ui_assets.h): every request to
   *  this editor's origin -- a module, a fetch, an image, a worker -- is
   *  looked up in it, and one it does not hold is a 404, never a trip to the
   *  network (.invalid could not go anywhere anyway). A page without a
   *  folder gets 404s for anything but itself, which is what it had. */
  void loadPage(ICoreWebView2Environment* env) {
    if (!env) {
      webview_->NavigateToString(widen(html_).c_str());
      std::string().swap(html_);
      return;
    }
    const std::wstring origin = servedPage_.substr(0, servedPage_.rfind(L'/') + 1);
    webview_->AddWebResourceRequestedFilter((origin + L"*").c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    EventRegistrationToken token{};
    auto* handler = new ResourceHandler(
        [this, env, origin](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
          ICoreWebView2WebResourceRequest* request = nullptr;
          if (!args || FAILED(args->get_Request(&request)) || !request) return S_OK;
          LPWSTR uri = nullptr;
          std::wstring address;
          if (SUCCEEDED(request->get_Uri(&uri)) && uri) address = uri;
          if (uri) CoTaskMemFree(uri);
          std::string asked; // which part of the file; most requests do not say
          ICoreWebView2HttpRequestHeaders* sent = nullptr;
          if (SUCCEEDED(request->get_Headers(&sent)) && sent) {
            LPWSTR value = nullptr;
            if (SUCCEEDED(sent->GetHeader(L"Range", &value)) && value) asked = narrow(value);
            if (value) CoTaskMemFree(value);
            sent->Release();
          }
          request->Release();
          if (address.compare(0, origin.size(), origin) != 0) return S_OK;
          const std::string path = narrow(address.substr(origin.size()).c_str());
          const unsigned char* data = nullptr;
          size_t size = 0;
          std::wstring headers = L"Content-Type: text/html; charset=utf-8";
          int status = 200;
          if (uiAssetPath(path) == "editor.html") {
            data = (const unsigned char*) html_.data();
            size = html_.size();
          } else if (const UiAsset* asset = assets_ ? assets_->find(path) : nullptr) {
            data = asset->data;
            size = asset->size;
            headers = L"Content-Type: " + widen(uiMimeFor(asset->path)) + L"\r\nAccept-Ranges: bytes";
            const UiRange part = uiRangeFor(asked, size);
            status = part.status;
            if (status == 206) data += part.from;
            size = part.length;
            if (!part.contentRange.empty()) headers += L"\r\nContent-Range: " + widen(part.contentRange);
          } else {
            status = 404;
            headers = L"Content-Type: text/plain; charset=utf-8";
          }
          // A memory stream copies what it is given, so the answer outlives
          // nothing it points at.
          const bool hasBody = status == 200 || status == 206;
          IStream* body = hasBody ? SHCreateMemStream(data, (UINT) size) : nullptr;
          const wchar_t* reason = status == 200   ? L"OK"
                                  : status == 206 ? L"Partial Content"
                                  : status == 416 ? L"Range Not Satisfiable"
                                                  : L"Not Found";
          ICoreWebView2WebResourceResponse* response = nullptr;
          if ((body || !hasBody) &&
              SUCCEEDED(env->CreateWebResourceResponse(body, status, reason, headers.c_str(), &response)) &&
              response) {
            args->put_Response(response);
            response->Release();
          }
          if (body) body->Release();
          return S_OK;
        });
    webview_->add_WebResourceRequested(handler, &token);
    handler->Release();
    webview_->Navigate(servedPage_.c_str());
  }

  static void createFolders(const std::wstring& path) {
    // CreateDirectory only makes one level, so walk the path.
    for (size_t i = 3; i <= path.size(); ++i) {
      if (i == path.size() || path[i] == L'\\') {
        const std::wstring part = path.substr(0, i);
        CreateDirectoryW(part.c_str(), nullptr);
      }
    }
  }

  ICoreWebView2Controller* controller_ = nullptr;
  ICoreWebView2* webview_ = nullptr;
  /** Keys installKeyForwarding() told the host went down. */
  bool tookKey_[256] = {};
  /** Whether BrowserKeepAlive counts this editor as open. */
  bool keepAliveCounted_ = false;
  /** Deaths in a row, when the last one was, and one that waits for the
   *  editor to be shown; see recover. */
  int deaths_ = 0;
  ULONGLONG diedAtMs_ = 0;
  Death waitingDeath_ = Death::None;
#endif // SONORE_HAS_WEBVIEW2

  HWND hwnd_ = nullptr;
  double scale_ = 0.0; // what the host said; 0 when it has said nothing
  uint32_t width_ = 700;
  uint32_t height_ = 420;
  bool ready_ = false;
  bool visible_ = true;
  bool comInitialised_ = false;
  /** Shared with every pending async handler; see startWebView. */
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  std::string html_, bridge_, userDataName_, status_;
  /** What the page holds, let go of when it goes. */
  bridgedetail::PageHolds holds_;
  /** The page's folder, served beside it; null when it has none. */
  const UiAssets* assets_ = nullptr;
  /** Where this editor's page is served (servedPageFor), set by create(). */
  std::wstring servedPage_;

  friend LRESULT CALLBACK hostWndProc(HWND, UINT, WPARAM, LPARAM);
};

inline LRESULT CALLBACK hostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  auto* host = (WebViewHost*) GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  switch (msg) {
    case WM_SIZE:
      // The size the window HAS, not the size it was last told: an LV2 host
      // has no call to resize a ui:WindowsUI and moves the widget's window
      // itself, and the webview stayed at the old size inside it. setSize()
      // arrives here too, with the same numbers.
      if (host && wp != SIZE_MINIMIZED) {
        host->width_ = LOWORD(lp);
        host->height_ = HIWORD(lp);
        host->layout();
      }
      return 0;
    case WM_TIMER:
#if defined(SONORE_HAS_WEBVIEW2)
      // The keep-alive's hidden window has no host; its one timer is the grace.
      if (!host && wp == detail::BrowserKeepAlive::kTimerId &&
          detail::BrowserKeepAlive::isKeepAliveWindow(hwnd)) {
        detail::BrowserKeepAlive::expired(hwnd);
        return 0;
      }
#endif
      if (host && host->onTick) host->onTick();
      return 0;
#if defined(SONORE_HAS_WEBVIEW2)
    case WebViewHost::kPageDiedMessage:
      if (host) host->recover((WebViewHost::Death) wp);
      return 0;
#endif
    case WM_PAINT: {
      if (host && !host->status_.empty()) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r{};
        GetClientRect(hwnd, &r);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(190, 205, 220));
        const std::wstring text = widen(host->status_);
        DrawTextW(dc, text.c_str(), (int) text.size(), &r,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_WORDBREAK);
        EndPaint(hwnd, &ps);
        return 0;
      }
      break;
    }
    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace win32
} // namespace sonore

#endif // _WIN32
