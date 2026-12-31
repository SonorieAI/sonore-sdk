// SPDX-License-Identifier: Apache-2.0
//
// The Win32 window a native editor lives in: the platform peer for a
// component tree.
//
// ── All it does is window, blit and input ───────────────────────────────────
//
// Because everything is rasterised into a Bitmap, this layer never draws. It
// creates a child window inside the host's, copies a buffer into it, and turns
// Windows messages into component events. That is the whole platform surface,
// and it is why porting to GTK or Cocoa is a day rather than a month.
//
// ── The two Win32 rules that break audio plugins ────────────────────────────
//
// SetCapture. Without it a drag that leaves the window stops arriving, and a
// user who drags a knob quickly gets a control that sticks. The component
// tree has its own capture, which decides WHICH component; this is the
// operating system's, which decides whether the messages arrive at all. Both
// are needed and they are not the same thing.
//
// TrackMouseEvent. Windows sends no "the pointer left" message unless it is
// asked, once, per entry. Without it a hover highlight stays lit after the
// user has moved to another plugin -- and it must be re-armed after every
// WM_MOUSELEAVE, because the request is consumed by the message it produces.
#pragma once

#if !defined(_WIN32)
#error "window_win32.h is Windows only"
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// The drag-and-drop half of the shell API. Separate from windows.h and needed
// for HDROP, DragAcceptFiles and DragQueryFile; it links against shell32,
// which every Windows process already has loaded.
#include <shellapi.h>

#include <string>
#include <vector>

#include <algorithm>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "../win_class.h"
#include "../simd.h" // the blit's channel swap uses SSE2 where it is there
#include "backing.h"
#include "component.h"
#include "displays.h"
#include "graphics.h"
#include "mouse_input.h"
#include "text_drag.h"
#include "text_input.h"
#include "uia_win32.h"

namespace sonore {
namespace gfx {

/**
 * The Win32 peer for a component tree: a child window inside a host's HWND
 * (or a top-level window, or a popup), the Backing it paints into, and the
 * translation of Windows messages into MouseRouter calls. What it does and
 * does not do is in the file comment; NativeWindowX11 and NativeWindowCocoa
 * are the same job on the other platforms.
 *
 * open() takes the content by reference and does not own it: the component
 * must outlive the window, or close() must come first -- NativeEditor holds
 * one of these as a member and reuses it across every open. Everything here
 * runs on the thread that called open(), which owns the HWND and receives
 * its messages: the message thread. The window procedure keeps a pointer to
 * this object, and the object owns the router, the UI Automation root and
 * the drop target by raw pointer, so a NativeWindow can be neither copied nor
 * moved -- as NativeWindowX11 and NativeWindowCocoa cannot.
 */
class NativeWindow {
public:
  /** Closed: no HWND until open() or openPopup(). */
  NativeWindow() = default;
  /** Deleted, not left to the compiler: the implicit copy shared the HWND and
   *  every raw pointer above, and the second close() released them again.
   *  Declaring the copy also leaves no implicit move, which would do the
   *  same. */
  NativeWindow(const NativeWindow&) = delete;
  /** Not assignable, for the same reason. */
  NativeWindow& operator=(const NativeWindow&) = delete;
  /** Closes the window if it is open, as close() does. */
  ~NativeWindow() { close(); }

  /**
   * Open as a POPUP: a top-level window with no frame, above everything,
   * holding the mouse until it is dismissed.
   *
   * `screenX/screenY` are desktop coordinates, because a menu has to be placed
   * against the screen's edges and the control that opened it is somewhere
   * inside a host inside a window manager. Converting once, at the call site
   * that knows where the control is, beats threading four coordinate spaces
   * through here.
   *
   * onDismissedOutside fires when the mouse goes down anywhere that is NOT this
   * window -- the whole point of a menu, and the part a component tree cannot
   * see because the click never reaches it.
   */
  bool openPopup(Component& content, int screenX, int screenY, int width, int height,
                 bool grabMouse = true, float scale = 0.0f) {
    isPopup_ = true;
    grabsMouse_ = grabMouse;
    // The scale of the editor that opened it, when it has one. A popup has no
    // parent to read a DPI from, and the monitor's answer is not the editor's
    // when a host has set the editor's scale itself: a menu under a 200%
    // editor came out at 100%, half the size of the control that opened it.
    popupScale_ = scale;
    foreground_ = GetForegroundWindow();
    const bool ok = open(nullptr, content, width, height, screenX, screenY);
    if (!ok) {
      isPopup_ = false;
      popupScale_ = 0.0f;
      return false;
    }
    // Shown WITHOUT activating: a menu that stole focus would take it from the
    // host's keyboard focus and not give it back on dismissal.
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    // The capture is what makes a click outside reach us at all. Without it the
    // click goes to whatever is behind, the menu stays open, and the user has
    // two things responding to one gesture.
    //
    // A tooltip passes false: grabbing would stop the user reaching the very
    // control it is describing.
    if (grabsMouse_) SetCapture(hwnd_);
    return true;
  }

  /** A popup opened with `grabMouse` saw a press outside its content.
   *  The popup stays open: the owner closes it, usually from here. */
  std::function<void()> onDismissedOutside;

  /** Open inside a host's window: `parent` is the HWND a plugin format
   *  hands over, and null makes a top-level window -- which is what the
   *  standalone and the tests use. Sizes as for the overload below. */
  bool open(void* parent, Component& content, int width, int height) {
    return open(parent, content, width, height, 0, 0);
  }

  /**
   * `width` and `height` are LOGICAL units, as is everything above this file.
   *
   * The conversion to device pixels happens HERE, because this is the boundary:
   * a component asking for a 620-point editor should not have to know what
   * display it is about to appear on, and the caller that did the multiplying
   * itself is the caller that gets it wrong when the answer changes.
   *
   * The scale is read from the PARENT before the window exists, since our own
   * has no DPI yet. Inside a host that parent is the host's window and is on
   * the right monitor by construction; with no parent it is the system's, which
   * is what a standalone gets. It is re-read from our own window immediately
   * after creation, and a disagreement -- possible when a top-level window
   * lands on a different monitor from the one the system prefers -- is applied
   * before the first paint rather than being visible as a jump.
   */
  bool open(void* parent, Component& content, int width, int height, int screenX, int screenY) {
    const bool popup = isPopup_;
    const float popupScale = popupScale_;
    close();
    isPopup_ = popup; // close() resets it; this call is the one that set it
    popupScale_ = popupScale;
    content_ = &content;
    session_ = std::make_shared<WindowSession>(content);
    router_ = &session_->router;
    if (!registerClass()) return false;

    const float openScale = popupScale_ > 0.0f ? popupScale_ : dpiScaleForWindow((HWND) parent);
    logicalWidth_ = (float) width;
    logicalHeight_ = (float) height;
    width = Backing::toDevice(logicalWidth_, openScale);
    height = Backing::toDevice(logicalHeight_, openScale);

    // BEFORE CreateWindowExW, and this order is not cosmetic.
    //
    // CreateWindowExW dispatches WM_NCCREATE, WM_CREATE and WM_SIZE
    // SYNCHRONOUSLY, into a procedure that already has `this`. WM_SIZE calls
    // resized(), which renders. So the backing store paints once before
    // CreateWindowExW has even returned -- and if it is still holding the
    // component from a previous open(), that component was destroyed when the
    // editor closed and this paints through a dangling pointer.
    //
    // It survived the FIRST open of a fresh window, because there the stale
    // pointer is null. It crashed on the second, inside a host, which is where
    // reopening an editor is the ordinary thing to do rather than an edge case.
    backing_.setContent(content_);
    backing_.setScale(openScale);
    backing_.setDeviceSize(width, height);

    // A top-level window is created WITHOUT WS_VISIBLE so a test can drive one
    // without anything appearing on screen; a caller that wants to see it calls
    // ShowWindow. A child window inside a host is visible from the start,
    // because the host has already decided to show the editor.
    // WS_POPUP has no frame and no caption, which is what a menu is. It is also
    // the only style that can sit above the host's own window rather than
    // inside it.
    const DWORD style = isPopup_ ? WS_POPUP
                                 : (parent ? (WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN)
                                           : WS_OVERLAPPEDWINDOW);
    // WS_EX_NOACTIVATE keeps the host's focus where it was; WS_EX_TOPMOST keeps
    // the menu above it. Neither is optional: without the first, dismissing the
    // menu leaves the keyboard somewhere the user did not put it.
    const DWORD exStyle = isPopup_ ? (WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE) : 0;
    RECT r{0, 0, width, height};
    if (!parent && !isPopup_) AdjustWindowRect(&r, style, FALSE);

    hwnd_ = CreateWindowExW(exStyle, className(), L"", style, screenX, screenY,
                            r.right - r.left, r.bottom - r.top,
                            (HWND) parent, nullptr, thisModule(), this);
    if (!hwnd_) {
      session_.reset();
      router_ = nullptr;
      return false;
    }
    detail::peerOpened(hwnd_, backing_);
    refreshDisplays();
    // Our own window's DPI, now that there is one. Usually the parent's, and
    // when it is not -- a top-level window that landed on another monitor --
    // it is applied here, before anything is shown, rather than as a visible
    // jump a frame later.
    const float realScale = popupScale_ > 0.0f ? popupScale_ : dpiScaleForWindow(hwnd_);
    if (realScale != openScale) {
      backing_.setScale(realScale);
      width = Backing::toDevice(logicalWidth_, realScale);
      height = Backing::toDevice(logicalHeight_, realScale);
      SetWindowPos(hwnd_, nullptr, 0, 0, width, height,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
      backing_.setDeviceSize(width, height);
    }
    render();
    // The accessibility provider, which is what a screen reader talks to.
    // Created with the window because WM_GETOBJECT can arrive before anything
    // else -- a reader already running when the editor opens asks immediately.
    uiaRoot_ = new uia::RootProvider(hwnd_, content_, accessibleWindowName_);
    uiaRoot_->setScale(backing_.scale());
    uiaRoot_->setRouter(router_, !isPopup_);
    // Taken now, on this thread: a reader's first call can arrive on one of
    // UIA's own threads, which may not take it, before the clock's first tick
    // -- and an empty snapshot is an editor with nothing in it.
    uiaRoot_->refresh();

    // 33 ms, the same rate as the webview host. Faster is invisible on a
    // knob; slower makes automation look like it is stepping.
    SetTimer(hwnd_, kTimerId, 33, nullptr);
    // Files can be dropped on us. Costs nothing when nothing accepts them: the
    // router finds no interested component and the drop is ignored.
    DragAcceptFiles(hwnd_, TRUE);
    // And text, which only OLE carries -- see text_drag.h for why this is
    // now worth the COM it costs, and why a host thread that refuses OLE
    // leaves the window on WM_DROPFILES exactly as before. Not for a popup:
    // nothing is dropped on a menu.
    if (!isPopup_)
      oleDrop_ = detail::registerOleDropTarget(
          hwnd_, *router_, content,
          [this](LONG sx, LONG sy) {
            POINT p{sx, sy};
            ScreenToClient(hwnd_, &p);
            return backing_.toLogical(p.x, p.y);
          },
          &oleInitialised_, session_);
    if (oleDrop_) {
      oleDrop_->onChanged = [this] { renderIfDirty(); };
      // One of the two and not both. A window that also accepts files the old
      // way takes those the target refuses: the pointer promised a copy where
      // nothing wanted the file, and its source was told it had been taken.
      DragAcceptFiles(hwnd_, FALSE);
    }
    return true;
  }

  /**
   * Destroy the window and let go of the content: the accessibility provider
   * detached, the drop target revoked, the router and the pixels freed. The
   * component itself is untouched, and the object can be opened again. Does
   * nothing more when already closed; the destructor calls it.
   */
  void close() {
    if (session_) session_->open = false;
    if (uiaRoot_) {
      // DETACHED before released: UIA may hold references of its own and go on
      // calling in after the window is gone, and an provider still holding the
      // editor's component tree would walk freed memory. Detaching leaves an
      // object that answers "empty" forever, which is the correct answer for a
      // window that no longer exists.
      uiaRoot_->detach();
      // Tells UIA to drop anything it cached for this window -- while the
      // window still EXISTS. This ran after hwnd_ had been cleared, so UIA was
      // told about a null window and a reader went on announcing controls
      // from an editor that had closed. Then the provider is disconnected, so
      // UIA cannot call into it after this module unloads.
      if (hwnd_ && UiaClientsAreListening()) UiaReturnRawElementProvider(hwnd_, 0, 0, nullptr);
      UiaDisconnectProvider(static_cast<IRawElementProviderSimple*>(uiaRoot_));
      uiaRoot_->Release();
      uiaRoot_ = nullptr;
    }
    // Revoked while the window and the router it delivers into both exist.
    detail::revokeOleDropTarget(hwnd_, oleDrop_, oleInitialised_);
    if (hwnd_) {
      // Cleared BEFORE DestroyWindow: destroying sends WM_DESTROY straight
      // back into the procedure, and a procedure that finds a live pointer
      // there will paint into an object that is halfway gone.
      SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
      KillTimer(hwnd_, kTimerId);
      // And what is embedded in it out first, or it would go with it.
      detail::peerClosing(hwnd_);
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
    // Whoever is delivering something holds a share of it until they are back.
    session_.reset();
    router_ = nullptr;
    content_ = nullptr;
    // The backing store too. It holds the same pointer and outlives the window
    // -- a NativeWindow is a member of NativeEditor and is reused across every
    // open -- so leaving it set means the next paint reaches a component the
    // editor has already destroyed.
    backing_.setContent(nullptr);
    // And its pixels, with the strip the blit converts through. This object
    // outlives the window, so what it holds now it holds until the plugin is
    // unloaded; the next open() allocates both again.
    backing_.release();
    std::vector<uint8_t>().swap(scratch_);
    isPopup_ = false;
    popupScale_ = 0.0f;
    // And what belonged to that window rather than to this object. Reopened with
    // the pointer inside, it never asked again to hear of its leaving; closed by
    // its own clock, it had none the next time.
    trackingLeave_ = false;
    inTick_ = false;
    pendingHighSurrogate_ = 0;
    dropNextChar_ = false;
    dismissingPointers_.clear();
    syncedFocus_ = nullptr;
    scaleGiven_ = false;
  }

  /** Opened by openPopup() and not closed since. */
  bool isPopup() const { return isPopup_; }

  /** Where the pointer last was, in this window's coordinates. Tracked because
   *  a tooltip has to be placed at the pointer and the router only knows which
   *  COMPONENT is under it. */
  Point lastMousePosition() const { return lastMouse_; }

  /**
   * Called about thirty times a second while the window is open.
   *
   * A plugin editor is not driven by its own events alone: automation, a
   * preset load and host undo all change parameters with nobody touching the
   * window, and without a clock those changes appear only the next time the
   * mouse happens to move. The webview host next door runs the same 33 ms
   * timer for the same reason.
   *
   * Set it BEFORE open() -- the timer starts there.
   */
  std::function<void()> onTick;

  /** The window became another size, whoever changed it, and is about to draw.
   *  The content's to lay itself out again: a host may size the view it was
   *  given without saying so to anyone, and an AU's always does. */
  std::function<void()> onResized;

  /** The HWND, or null while closed. */
  void* handle() const { return hwnd_; }
  /** open() or openPopup() succeeded and close() has not run since. */
  bool isOpen() const { return hwnd_ != nullptr; }
  /** The bitmap the tree is painted into, in device pixels: the client
   *  area's size, and empty once closed. For a test reading pixels back. */
  Bitmap& bitmap() { return backing_.bitmap(); }

  /**
   * What one logical pixel is worth here.
   *
   * A host that implements the scale extension overrides whatever the monitor
   * said, because it may be compositing our view into a surface it scales
   * itself -- its answer is about the view, ours is only about the screen. So
   * it holds until close(), whatever monitor the host's window is taken to:
   * the size the host gave the view was worked out with it.
   */
  void setScale(float scale) {
    scaleGiven_ = true;
    backing_.setScale(scale);
    render();
  }

  /** Device pixels per logical unit now: the window's DPI over 96, unless
   *  setScale() or openPopup()'s `scale` said otherwise. */
  float scale() const { return backing_.scale(); }

  /** What a screen reader calls this window. Set BEFORE open(): the provider
   *  is built there, and a reader already running asks the moment it appears. */
  void setAccessibleWindowName(std::string name) { accessibleWindowName_ = std::move(name); }

  /** The client area in LOGICAL units, which is what a caller reasoning about
   *  layout wants and what setSize below is the inverse of. */
  float logicalWidth() const { return backing_.logicalWidth(); }
  /** The client area's height in logical units. */
  float logicalHeight() const { return backing_.logicalHeight(); }
  /** The router the window's input goes to, owned by this object; null while
   *  closed. */
  MouseRouter* router() { return router_; }

  /** End the press in progress, without a click; see MouseRouter. */
  void endPress() {
    const std::shared_ptr<WindowSession> session = session_; // the answer may be to close
    if (session && session->open && content_) session->router.endPressWithin(content_);
  }

  /** SW_SHOWNA, not SW_SHOW: an editor appearing must not steal focus from
   *  whatever the user was typing into. */
  void setVisible(bool shouldBeVisible) {
    if (!hwnd_) return;
    ShowWindow(hwnd_, shouldBeVisible ? SW_SHOWNA : SW_HIDE);
    // A button held as it goes comes up unheard, so the press is over now.
    if (!shouldBeVisible) endPress();
  }

  /** DEVICE pixels -- the same units Windows takes. */
  void setSize(int width, int height) {
    if (!hwnd_ || width <= 0 || height <= 0) return;
    SetWindowPos(hwnd_, nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    resized(width, height);
  }

  /** LOGICAL units, converted at the current scale. What an editor asking for
   *  "620 by 400" means, on any display. */
  void setLogicalSize(float width, float height) {
    logicalWidth_ = width;
    logicalHeight_ = height;
    setSize(Backing::toDevice(width, backing_.scale()),
            Backing::toDevice(height, backing_.scale()));
  }

  /**
   * Repaint if anything asked to be.
   *
   * Called from a timer. Only what changed is repainted: the backing store
   * paints the components under the damage, clipped to it, render() hands
   * Windows those rectangles, and WM_PAINT converts and copies only them.
   */
  bool renderIfDirty() {
    if (!hwnd_ || !content_ || !content_->isDirty()) return false;
    render();
    return true;
  }

  /**
   * Ask Windows for every monitor.
   *
   * Refreshed when a window opens and before a menu or a tooltip is placed,
   * rather than once per process: somebody plugging in a monitor mid-session
   * is a thing that happens, and a list cached at startup would place menus
   * on a screen that is no longer there.
   *
   * The WORK area, not the full bounds, is what a menu is placed inside --
   * otherwise a menu near the bottom of the screen goes under the taskbar,
   * which is where the host's own transport usually is. Each monitor's own
   * DPI scale comes with it (dpiScaleForMonitor).
   */
  static void refreshDisplays() {
    std::vector<Display> found;
    EnumDisplayMonitors(nullptr, nullptr, &monitorCallback, (LPARAM) &found);
    if (!found.empty()) Displays::set(std::move(found));
  }

private:
  static BOOL CALLBACK monitorCallback(HMONITOR monitor, HDC, LPRECT, LPARAM userData) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return TRUE; // skip it, keep enumerating

    Display d;
    d.bounds = Rect((float) info.rcMonitor.left, (float) info.rcMonitor.top,
                    (float) (info.rcMonitor.right - info.rcMonitor.left),
                    (float) (info.rcMonitor.bottom - info.rcMonitor.top));
    d.workArea = Rect((float) info.rcWork.left, (float) info.rcWork.top,
                      (float) (info.rcWork.right - info.rcWork.left),
                      (float) (info.rcWork.bottom - info.rcWork.top));
    d.isMain = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    d.scale = dpiScaleForMonitor(monitor);
    ((std::vector<Display>*) userData)->push_back(d);
    return TRUE;
  }

  /**
   * One monitor's DPI scale, for the list above: Display::scale was never
   * set, so scaleAt() said 1 on every screen.
   *
   * GetDpiForMonitor is shcore's, Windows 8.1 and later, and resolved at
   * runtime as GetDpiForWindow is. Its effective DPI answers in the calling
   * thread's awareness, as GetMonitorInfo's rectangles do: a per-monitor
   * aware thread gets each monitor's own, any other the system's. Before 8.1
   * every monitor has the system's DPI, which is the fallback.
   */
  static float dpiScaleForMonitor(HMONITOR monitor) {
    typedef HRESULT(WINAPI * GetDpiForMonitorFn)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitorFn fn = [] {
      HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      return shcore ? (GetDpiForMonitorFn) (void*) GetProcAddress(shcore, "GetDpiForMonitor") : nullptr;
    }();
    UINT dpiX = 0, dpiY = 0;
    if (fn && monitor && SUCCEEDED(fn(monitor, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX > 0)
      return (float) dpiX / 96.0f;
    return dpiScaleForWindow(nullptr);
  }

  static HMODULE thisModule() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR) &thisModule, &m);
    return m;
  }

  static std::wstring& classNameStorage() {
    static std::wstring name;
    return name;
  }
  static const wchar_t* className() { return classNameStorage().c_str(); }

  static ATOM registerClass() {
    static ATOM atom = 0;
    if (atom) return atom;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS; // CS_DBLCLKS or no double clicks arrive
    wc.lpfnWndProc = wndProc;
    wc.hInstance = thisModule();
    // NULL, deliberately. With a class cursor set, Windows resets the pointer to
    // it on every WM_MOUSEMOVE and a WM_SETCURSOR handler is never consulted --
    // so a knob would show an arrow no matter what the component asked for.
    wc.hCursor = nullptr;
    // No background brush: every pixel is painted from the bitmap, and letting
    // Windows erase first is a flash of flat colour on every resize.
    wc.hbrBackground = nullptr;
    atom = windowdetail::registerOwnClass(wc, L"SonoreNativeUI", classNameStorage());
    return atom;
  }

  /** `width` and `height` are DEVICE pixels, which is what WM_SIZE reports.
   *  The logical size the tree is laid out to is derived from the scale. */
  void resized(int width, int height) {
    if (!content_ || width <= 0 || height <= 0) return;
    backing_.setDeviceSize(width, height);
    // A copy: one that closes the window may take onResized with it.
    if (const std::function<void()> laidOut = onResized) laidOut();
    render();
  }

public:
  /**
   * Hand the OS keyboard focus to this window when -- and only when -- the
   * component the user just focused is a TEXT field, and give it back to the
   * host when it no longer is.
   *
   * Nothing in this SDK called SetFocus. A child HWND inside a DAW does not
   * take the keyboard just because it was clicked, so WM_KEYDOWN and WM_CHAR
   * never arrived: typing a value, Ctrl+C and Ctrl+V were dead in every host,
   * and the tests could not see it because they SendMessage straight to the
   * window. Taking focus on EVERY click is the opposite failure -- knobs and
   * buttons want keyboard focus too (for Tab), and a plugin that grabbed the
   * keyboard whenever a knob moved would swallow the host's space bar. So the
   * test is the caret: a component that has one is being typed into.
   *
   * A screen reader that moves the focus to a knob is the exception: its user
   * works the knob with the keys, so the keyboard stays until a click, or until
   * they go back to the host themselves.
   */
  void syncKeyboardFocus() {
    if (isPopup_ || !hwnd_ || !router_) return;
    Component* focused = router_->focused();
    syncedFocus_ = focused;
    Rect caret;
    const bool typing = focused && focused->caretBounds(&caret);
    const HWND has = GetFocus();
    if (typing && has != hwnd_) {
      SetFocus(hwnd_);
    } else if (!typing && has == hwnd_ &&
               !(focused && uiaRoot_ && uiaRoot_->readerHasKeyboard())) {
      // Back to the window we live in -- the host's. A standalone's window
      // has no parent and simply keeps it.
      if (HWND parent = GetParent(hwnd_)) SetFocus(parent);
    }
  }

  /** Where an input method's candidate window should sit, in DEVICE pixels
   *  relative to the client area; false when nothing focused has a caret.
   *
   *  Separated from the call that uses it so it can be TESTED. Whether
   *  imm32 moved a window is not observable from here; whether the
   *  arithmetic put the point beside the caret of the focused field is
   *  exactly observable, and it is the half that can be wrong. */
  bool compositionPoint(int* x, int* y) const {
    if (!router_ || !x || !y) return false;
    // The caret is in the FOCUSED component's coordinates and the IME wants
    // the window's. focusedCaretInRoot walks up through the parents -- the
    // step that silently produces a point in the top-left corner if it is
    // left out, which looks exactly like not having implemented this at all
    // -- and is the same walk the X11 spot location and the macOS first rect
    // take (gfx/text_input.h). The bottom-left corner: the IME hangs its list
    // below the line.
    Rect caret;
    if (!focusedCaretInRoot(router_, &caret)) return false;
    *x = (int) (caret.x * backing_.scale() + 0.5f);
    *y = (int) ((caret.y + caret.h) * backing_.scale() + 0.5f);
    return true;
  }

  /**
   * Tell the input method where to put its candidate list.
   *
   * imm32 is loaded at RUNTIME rather than linked, which is the same rule
   * every optional backend here follows -- and here it also means no plugin
   * built with this SDK has to add -limm32 to a link line that already works.
   * A machine without imm32 (there is no such Windows, but the check costs
   * nothing) simply gets the default placement.
   */
  void placeCompositionWindow() {
    int x = 0, y = 0;
    if (!compositionPoint(&x, &y)) return;

    using ImmGetContextFn = HIMC(WINAPI*)(HWND);
    using ImmSetCompositionWindowFn = BOOL(WINAPI*)(HIMC, COMPOSITIONFORM*);
    using ImmReleaseContextFn = BOOL(WINAPI*)(HWND, HIMC);
    static HMODULE imm = LoadLibraryExW(L"imm32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!imm) return;
    static auto getContext = (ImmGetContextFn) (void*) GetProcAddress(imm, "ImmGetContext");
    static auto setWindow =
        (ImmSetCompositionWindowFn) (void*) GetProcAddress(imm, "ImmSetCompositionWindow");
    static auto release = (ImmReleaseContextFn) (void*) GetProcAddress(imm, "ImmReleaseContext");
    if (!getContext || !setWindow || !release) return;

    HIMC context = getContext(hwnd_);
    if (!context) return;
    COMPOSITIONFORM form{};
    form.dwStyle = CFS_POINT;
    form.ptCurrentPos.x = x;
    form.ptCurrentPos.y = y;
    setWindow(context, &form);
    release(hwnd_, context);
  }

private:
  /** syncKeyboardFocus for a focus that nothing pressed here just moved: a
   *  button, which acts as it comes UP, a menu's choice, a reader, the plugin's
   *  own clock. The name prompt a Save button opened had the caret, and what was
   *  typed went to the host. Only when it did move, so that a user who has gone
   *  back to the host keeps the keyboard there. And unless the user `acted` in
   *  this window, not while another window is the one in use: SetFocus would
   *  bring ours to the front of it. It is seen to when ours is in use again. */
  void followFocus(bool acted = false) {
    if (!router_ || router_->focused() == syncedFocus_) return;
    if (!acted && GetActiveWindow() != GetAncestor(hwnd_, GA_ROOT)) return;
    syncKeyboardFocus();
  }

  /** Repaint, drawing only what changed.
   *
   *  This is what the comment on renderIfDirty asked for since this file
   *  was written: "the damaged rectangle is currently the whole window
   *  rather than the union the tree reports -- correct, and wasteful. The
   *  damage IS tracked; using it is the optimisation, and it is not free."
   *
   *  It is not free, and here is the price: the ground under the damaged
   *  area has to be cleared before the tree paints over it, or the previous
   *  frame shows through anything transparent. Clearing the WHOLE bitmap
   *  would undo the saving entirely, so it clears exactly the damaged
   *  rectangles (Backing::render does both).
   *
   *  A full repaint is still what happens on the first frame and after a
   *  resize, because there is no previous frame to keep. */
  void render() {
    const std::vector<PixelRect>& changed = backing_.render();
    if (!hwnd_) return;
    // Only the changed rectangles are handed to Windows, so the blit in
    // WM_PAINT copies those and not the window. InvalidateRect unions what it
    // is given with what is already pending, which is exactly right.
    //
    // Device pixels, because that is the only thing Windows has ever heard of.
    // The conversion happens once, in the backing store, rather than at each
    // of the places that used to do it.
    for (const PixelRect& p : changed) {
      RECT win{p.x, p.y, p.right(), p.bottom()};
      InvalidateRect(hwnd_, &win, FALSE);
    }
  }

  /** The ground colour. Not from a LookAndFeel because the window is below
   *  the component tree and must have something to clear to before anything
   *  in the tree has painted. */
  static Colour LookAndFeelBackground() { return palette::background(); }

  /** The most the blit's strip holds: a band of the window's rows -- 42 of
   *  them across a 1560-pixel window. See blit(). */
  static constexpr size_t kBlitBandBytes = 256u * 1024u;

  /**
   * Copy the bitmap into the window.
   *
   * Windows wants BGRA and the rasteriser produces RGBA, so the channels are
   * swapped into a scratch buffer here. Storing BGRA natively would save the
   * pass and would put a platform's byte order into the rasteriser that three
   * platforms share -- the wrong side of the boundary to leak across. So
   * would handing Windows the RGBA masks as BI_BITFIELDS and letting it
   * swap: measured, its own conversion took sixteen times as long as this.
   *
   * A band of rows at a time, through a strip of at most kBlitBandBytes.
   * The scratch used to be a second copy of the whole window, filled where
   * the paint fell and handed over entire: 6 MB beside the bitmap's 6 MB for
   * a 780x500 editor at 200%, half of everything an open editor held, there
   * to copy a meter. Each band is a top-down DIB of its own, drawn at its
   * place in the window -- the whole-DIB call as before, with no start-scan
   * arithmetic, which is where SetDIBitsToDevice's rules for top-down DIBs
   * bite. The pixels Windows is handed are the same, and a strip that stays
   * in the cache is quicker to hand over than a window that does not: a
   * full repaint at 1560x1000 went from 2.25 ms to 1.81 ms.
   */
  void blit(HDC dc, const RECT& area) {
    const Bitmap& bm = backing_.bitmap();
    const int w = bm.width(), h = bm.height();
    if (w <= 0 || h <= 0) return;
    // Only what this paint covers. BeginPaint clips drawing to the update
    // region, whose bounding box is `area`, so a pixel outside it is never
    // shown -- and converting the whole bitmap anyway was most of the cost of
    // every repaint: a 20x20 meter in a 1600x1000 editor took as long as the
    // full window.
    const int x0 = area.left < 0 ? 0 : (int) area.left;
    const int y0 = area.top < 0 ? 0 : (int) area.top;
    const int x1 = area.right > w ? w : (int) area.right;
    const int y1 = area.bottom > h ? h : (int) area.bottom;
    if (x0 >= x1 || y0 >= y1) return;
    const int bandWidth = x1 - x0;
    const size_t rowBytes = (size_t) bandWidth * 4u;
    int bandRows = (int) (kBlitBandBytes / rowBytes);
    if (bandRows < 1) bandRows = 1;
    if (bandRows > y1 - y0) bandRows = y1 - y0;
    scratch_.resize(rowBytes * (size_t) bandRows);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = bandWidth;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    const uint8_t* const src = bm.data();
    for (int top = y0; top < y1; top += bandRows) {
      const int rows = (std::min)(bandRows, y1 - top);
      // A pixel at a time as a 32-bit word, red and blue trading places, and
      // four at a time where SSE2 is there: byte by byte through the two
      // vectors -- which the compiler had to assume might overlap -- this was
      // an eighth of the message thread's busy time while a level display
      // moved. Windows is little-endian everywhere it runs, so RGBA in memory
      // is the word 0xAABBGGRR, and BGRA is 0xAARRGGBB.
      for (int row = 0; row < rows; ++row) {
        const uint8_t* from = src + bm.offsetOf(x0, top + row);
        uint8_t* to = scratch_.data() + (size_t) row * rowBytes;
        int n = bandWidth;
#if defined(SONORE_SIMD_SSE)
        const __m128i greenAlpha = _mm_set1_epi32((int) 0xFF00FF00u);
        const __m128i low = _mm_set1_epi32(0xFF);
        for (; n >= 4; n -= 4, from += 16, to += 16) {
          const __m128i v = _mm_loadu_si128((const __m128i*) from);
          const __m128i swapped =
              _mm_or_si128(_mm_and_si128(v, greenAlpha),
                           _mm_or_si128(_mm_and_si128(_mm_srli_epi32(v, 16), low), _mm_slli_epi32(_mm_and_si128(v, low), 16)));
          _mm_storeu_si128((__m128i*) to, swapped);
        }
#endif
        for (; n > 0; --n, from += 4, to += 4) {
          uint32_t p;
          std::memcpy(&p, from, 4);
          p = (p & 0xFF00FF00u) | ((p >> 16) & 0xFFu) | ((p & 0xFFu) << 16);
          std::memcpy(to, &p, 4);
        }
      }
      // NEGATIVE height: a DIB is bottom-up by default and this strip is
      // top-down. Positive here draws each band upside down.
      info.bmiHeader.biHeight = -rows;
      SetDIBitsToDevice(dc, x0, top, (DWORD) bandWidth, (DWORD) rows, 0, 0, 0, (UINT) rows,
                        scratch_.data(), &info, DIB_RGB_COLORS);
    }
  }

  void armMouseLeave() {
    if (trackingLeave_ || !hwnd_) return;
    TRACKMOUSEEVENT t{};
    t.cbSize = sizeof(t);
    t.dwFlags = TME_LEAVE;
    t.hwndTrack = hwnd_;
    TrackMouseEvent(&t);
    trackingLeave_ = true;
  }

  /**
   * The DPI scale of the monitor a window is on.
   *
   * GetDpiForWindow is Windows 10 1607 and later, and is resolved at runtime
   * rather than linked: a plugin is loaded into whatever host the user has, on
   * whatever Windows they have, and a missing import is a load failure with no
   * message rather than a wrong scale. The fallback is the desktop DC's
   * LOGPIXELSX, which is the system-wide answer and predates all of this.
   */
  static float dpiScaleForWindow(HWND hwnd) {
    typedef UINT(WINAPI * GetDpiForWindowFn)(HWND);
    static GetDpiForWindowFn fn = [] {
      HMODULE user32 = GetModuleHandleW(L"user32.dll");
      return user32 ? (GetDpiForWindowFn) (void*) GetProcAddress(user32, "GetDpiForWindow") : nullptr;
    }();
    if (fn && hwnd) {
      const UINT dpi = fn(hwnd);
      if (dpi > 0) return (float) dpi / 96.0f;
    }
    HDC dc = GetDC(nullptr);
    if (!dc) return 1.0f;
    const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return dpi > 0 ? (float) dpi / 96.0f : 1.0f;
  }

  /** A mouse position from Windows, in the tree's own units.
   *
   *  Windows reports DEVICE pixels, always. At 200% an unconverted position
   *  is twice the coordinate the control was drawn at, so every click lands
   *  on whatever is a screenful down and to the right -- or on nothing,
   *  which does not read as a coordinate bug. It reads as "the plugin
   *  ignores my mouse".
   *
   *  A member rather than a static because the divisor is per-window. */
  Point pointOf(LPARAM lp) const {
    return backing_.toLogical((int) (short) LOWORD(lp), (int) (short) HIWORD(lp));
  }

  /**
   * The character a virtual key would type with no modifiers -- 'a' for VK_A.
   *
   * Used ONLY for modifier combinations, where WM_CHAR gives a control code
   * instead of a letter. MapVirtualKey is a layout-aware lookup, so a French
   * keyboard's Ctrl+A is still the key marked A rather than wherever A sits on
   * an American one.
   *
   * Lowercased for letters, so a shortcut table compares one character and
   * reads shiftDown separately -- otherwise every table needs both cases and
   * one of them is eventually forgotten.
   */
  static uint32_t characterForVirtualKey(int vk) {
    // The high bit of the result marks a DEAD key, which types nothing on its
    // own and must not be reported as a character.
    const UINT mapped = MapVirtualKeyW((UINT) vk, MAPVK_VK_TO_CHAR);
    if (mapped & 0x80000000u) return 0;
    const uint32_t typed = mapped & 0xFFFFu;
    if (typed < 0x20 || typed == 0x7f) return 0;
    if (typed >= 'A' && typed <= 'Z') return typed - 'A' + 'a';
    return typed;
  }

  /** A virtual key code, or None for anything that will arrive as a character.
   *
   *  Deliberately short. Every key not named here reaches the component tree
   *  through WM_CHAR with the user's layout applied, which is the only way a
   *  field can be typed into on a keyboard that is not American. */
  static int namedKey(int vk) {
    // F10 arrives as WM_SYSKEYDOWN, which is why both messages come here: it is
    // the key Windows itself uses to enter a menu bar.
    if (vk >= VK_F1 && vk <= VK_F12) return KeyPress::F1 + (vk - VK_F1);
    switch (vk) {
      case VK_BACK: return KeyPress::Backspace;
      case VK_TAB: return KeyPress::Tab;
      case VK_RETURN: return KeyPress::Return;
      case VK_ESCAPE: return KeyPress::Escape;
      case VK_DELETE: return KeyPress::Delete;
      case VK_LEFT: return KeyPress::Left;
      case VK_RIGHT: return KeyPress::Right;
      case VK_UP: return KeyPress::Up;
      case VK_DOWN: return KeyPress::Down;
      case VK_HOME: return KeyPress::Home;
      case VK_END: return KeyPress::End;
      case VK_PRIOR: return KeyPress::PageUp;
      case VK_NEXT: return KeyPress::PageDown;
      default: return KeyPress::None;
    }
  }

  /** Loaded from the system, never created: these are the shapes the user's
   *  own theme defines, and a plugin drawing its own would be the one thing on
   *  the desktop that looked wrong. */
  static HCURSOR cursorFor(MouseCursor cursor) {
    const wchar_t* name = MAKEINTRESOURCEW(32512); // IDC_ARROW
    switch (cursor) {
      case MouseCursor::Pointing: name = MAKEINTRESOURCEW(32649); break;    // IDC_HAND
      case MouseCursor::DragVertical: name = MAKEINTRESOURCEW(32645); break; // IDC_SIZENS
      case MouseCursor::DragHorizontal: name = MAKEINTRESOURCEW(32644); break; // IDC_SIZEWE
      case MouseCursor::ResizeCorner: name = MAKEINTRESOURCEW(32642); break;    // IDC_SIZENWSE
      case MouseCursor::ResizeLeftRight: name = MAKEINTRESOURCEW(32644); break; // IDC_SIZEWE
      case MouseCursor::ResizeUpDown: name = MAKEINTRESOURCEW(32645); break;    // IDC_SIZENS
      case MouseCursor::Text: name = MAKEINTRESOURCEW(32513); break;        // IDC_IBEAM
      case MouseCursor::Wait: name = MAKEINTRESOURCEW(32514); break;        // IDC_WAIT
      default: break;
    }
    return LoadCursorW(nullptr, name);
  }

  static bool shiftHeld() { return (GetKeyState(VK_SHIFT) & 0x8000) != 0; }
  static bool ctrlHeld() { return (GetKeyState(VK_CONTROL) & 0x8000) != 0; }
  static bool altHeld() { return (GetKeyState(VK_MENU) & 0x8000) != 0; }

  /** Clicks in a row, counted on past two. Windows sends the
   *  third as a plain press, so a triple click was a double and a single. */
  int countClick(bool isDouble, LPARAM lp) {
    const DWORD now = (DWORD) GetMessageTime();
    const int x = (int) (short) LOWORD(lp), y = (int) (short) HIWORD(lp);
    const bool again = clicks_ >= 2 && now - lastClickTime_ <= GetDoubleClickTime() &&
                       std::abs(x - lastClickX_) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                       std::abs(y - lastClickY_) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
    clicks_ = again ? clicks_ + 1 : (isDouble ? 2 : 1);
    lastClickTime_ = now;
    lastClickX_ = x;
    lastClickY_ = y;
    return clicks_;
  }

  static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
      auto* create = (CREATESTRUCTW*) lp;
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR) create->lpCreateParams);
      return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* self = (NativeWindow*) GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!self || !self->router_) return DefWindowProcW(hwnd, msg, wp, lp);
    // Held until this message is dealt with. See WindowSession: any of them may
    // close the window, and the object `self` is may go with it.
    const std::shared_ptr<WindowSession> session = self->session_;
    MouseRouter& router = session->router;
    const auto settled = [&]() -> LRESULT {
      if (session->open) self->followFocus();
      if (session->open) self->renderIfDirty();
      return 0;
    };

    switch (msg) {
      case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        self->blit(dc, ps.rcPaint);
        EndPaint(hwnd, &ps);
        return 0;
      }
      case WM_TIMER:
        if (wp == kTimerId && self->menuLostTheMouse()) {
          if (const std::function<void()> dismissed = self->onDismissedOutside) dismissed();
          return 0;
        }
        if (wp == kTimerId && !self->inTick_) {
          self->inTick_ = true;
          // A copy: one that destroys the window destroys onTick with it.
          const std::function<void()> tick = self->onTick;
          if (tick) tick();
          if (!session->open) return 0;
          self->inTick_ = false;
          if (self->uiaRoot_ && GetFocus() != hwnd) self->uiaRoot_->forgetReader(); // the user has left
          self->followFocus();
          if (!session->open) return 0;
          // And repaint if the tick changed anything. Without this the clock
          // pulls new values into the widgets and leaves the old picture on
          // screen -- which is worse than having no clock, because the state
          // and the pixels then disagree.
          self->renderIfDirty();
          // The accessibility snapshot, retaken on this thread -- the only one
          // that may walk the tree -- while a client listens: what UIA's own
          // threads read between their visits here is at most a tick old.
          // And what changed, told to the reader: the focus, the focused
          // control's value. Only once a reader has asked for THIS window's
          // provider: UiaClientsAreListening is true on nearly every machine
          // -- an IME, the touch keyboard, any UIA client anywhere -- and
          // every open editor walked its tree thirty times a second for
          // nobody.
          if (self->uiaRoot_ && self->uiaAsked_ && UiaClientsAreListening()) {
            // Whoever changed it: a reader that holds a control does not ask
            // the window again.
            self->uiaRoot_->setScale(self->backing_.scale());
            self->uiaRoot_->refresh();
            self->uiaRoot_->announce(GetTickCount64());
          }
        }
        return 0;
      // The pointer moved over this window and Windows is asking what it should
      // look like. Answering means returning TRUE; falling through to
      // DefWindowProc lets the parent decide, which for a plugin is the host.
      case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
          SetCursor(cursorFor(router.cursorForPointer()));
          return TRUE;
        }
        break;

      // A screen reader asking what is in this window.
      //
      // OBJID_CLIENT is the one UIA uses. The other object ids -- the title
      // bar, the menu, the scroll bars -- belong to the window frame and are
      // DefWindowProc's business; answering them with our provider would tell
      // a reader the editor's controls are the window's title bar.
      case WM_GETOBJECT:
        if (self->uiaRoot_ && (DWORD) lp == (DWORD) UiaRootObjectId) {
          self->uiaAsked_ = true;
          self->uiaRoot_->setScale(self->backing_.scale());
          self->uiaRoot_->refresh();
          return UiaReturnRawElementProvider(
              hwnd, wp, lp, static_cast<IRawElementProviderSimple*>(self->uiaRoot_));
        }
        break;

      // A reader asking a control to act: on one of UIA's threads, and
      // carried out on this one.
      case uia::kRequestMessage:
        if (self->uiaRoot_) self->uiaRoot_->performRequests();
        return settled();

      case WM_ERASEBKGND:
        // Claimed, and nothing drawn. Letting Windows erase means a flash of
        // flat colour before every paint.
        return 1;
      case WM_SIZE:
        self->resized((int) LOWORD(lp), (int) HIWORD(lp));
        return 0;
      // Dragged onto a monitor with a different DPI. Windows sends the new DPI
      // in wParam and the size it wants the window to become in lParam, and a
      // window that ignores this keeps the old scale until something else
      // resizes it -- which for a standalone is never.
      //
      // The suggested rectangle is used rather than computed: Windows has
      // already worked out where the window should sit so it does not jump
      // across the monitor boundary it was dragged over.
      case WM_DPICHANGED: {
        self->backing_.setScale((float) LOWORD(wp) / 96.0f);
        const RECT* suggested = (const RECT*) lp;
        if (suggested)
          SetWindowPos(self->hwnd_, nullptr, suggested->left, suggested->top,
                       suggested->right - suggested->left, suggested->bottom - suggested->top,
                       SWP_NOZORDER | SWP_NOACTIVATE);
        self->render();
        return 0;
      }
      // The same move, as a CHILD window sees it. WM_DPICHANGED goes to
      // top-level windows only; an editor embedded in a host's window gets
      // this once the parent has moved to the new monitor, and ignored it
      // kept its old scale until a host happened to call setScale -- blurred,
      // or twice the size, on the new screen. The window's DPI is read back
      // rather than carried: the message's own parameters are unused.
      //
      // Not over a scale somebody gave: a host with a zoom of its own, or one
      // that was told a size at a scale of 1, has a window made for that, and
      // the editor drawn at the monitor's was cut off in it.
      case 0x02E3: { // WM_DPICHANGED_AFTERPARENT
        const float scale = dpiScaleForWindow(hwnd);
        if (!self->scaleGiven_ && scale > 0.0f && std::fabs(scale - self->backing_.scale()) > 0.001f) {
          self->backing_.setScale(scale);
          // The same pixels are another size to the content now.
          if (const std::function<void()> laidOut = self->onResized) laidOut();
          if (session->open) self->render();
        }
        return 0;
      }
      case WM_LBUTTONDOWN:
      case WM_LBUTTONDBLCLK: {
        // With capture held by a popup, a click ANYWHERE arrives here, in this
        // window's coordinates -- which for a click outside are negative or
        // past the edge. That is how the menu learns it was dismissed, and it
        // is the reason the capture is taken in the first place.
        if (self->isPopup_ && self->grabsMouse_) {
          const Point p = self->pointOf(lp);
          const Rect bounds = self->content_ ? self->content_->bounds() : Rect();
          if (!bounds.contains(p)) {
            if (const std::function<void()> dismissed = self->onDismissedOutside) dismissed();
            return 0;
          }
        }
        SetCapture(hwnd);
        self->lastMouse_ = self->pointOf(lp); // a press may come before any move
        // The mouse's MouseInputSource first, so a mouseDown asking it how
        // many clicks this is, or whether it is down, hears about this one.
        detail::noteWin32Mouse(PointerSample::Phase::Down, self->pointOf(lp));
        router.mouseDown(self->pointOf(lp), self->countClick(msg == WM_LBUTTONDBLCLK, lp), shiftHeld(),
                                 ctrlHeld(), altHeld());
        if (session->open) {
          if (self->uiaRoot_) self->uiaRoot_->forgetReader();
          self->syncKeyboardFocus();
        }
        return settled();
      }
      // ── An input method is about to compose ─────────────────────────────
      //
      // The candidate window -- the list of characters offered while typing
      // Japanese, Chinese or Korean -- is placed by the OS, and by default it
      // has no idea where the caret is. It lands in a corner of the window,
      // unrelated to the field being typed in.
      //
      // WM_IME_STARTCOMPOSITION is where that is fixed, and it must be fixed
      // BEFORE the default handler runs, because the default handler is what
      // shows the window. So this positions and then falls through rather than
      // returning: DefWindowProc still has to do everything else about the
      // composition, and swallowing the message would leave the user with no
      // candidate list at all.
      case WM_IME_STARTCOMPOSITION:
      case WM_IME_COMPOSITION: {
        self->placeCompositionWindow();
        break; // NOT return: DefWindowProc does the rest
      }
      case WM_RBUTTONDOWN:
      case WM_RBUTTONDBLCLK: { // the second press of a quick pair
        // No SetCapture: a right-click starts no gesture, so there is nothing
        // to follow the pointer for. Taking capture here would mean holding it
        // until a WM_RBUTTONUP that a host's own menu may swallow, and a window
        // that keeps the mouse after its menu closes is a window nothing else
        // on the desktop can be clicked past.
        if (self->isPopup_ && self->grabsMouse_ && self->content_ &&
            !self->content_->bounds().contains(self->pointOf(lp))) {
          // Either button, as in every other menu.
          if (const std::function<void()> dismissed = self->onDismissedOutside) dismissed();
          return 0;
        }
        self->lastMouse_ = self->pointOf(lp);
        detail::noteWin32Mouse(PointerSample::Phase::Down, self->pointOf(lp), /*rightButton=*/true);
        router.mouseDown(self->pointOf(lp), 1, shiftHeld(), ctrlHeld(), altHeld(),
                                 /*rightButton=*/true);
        return settled();
      }
      case WM_MOUSEMOVE:
        self->lastMouse_ = self->pointOf(lp);
        self->armMouseLeave();
        detail::noteWin32Mouse(PointerSample::Phase::Move, self->pointOf(lp));
        router.mouseMove(self->pointOf(lp), shiftHeld(), ctrlHeld(), altHeld());
        return settled();
      case WM_LBUTTONUP:
        // The router FIRST, then ReleaseCapture -- and the order is the whole
        // of it.
        //
        // ReleaseCapture sends WM_CAPTURECHANGED synchronously, and the
        // handler below ends the gesture as a cancel at (-1,-1). Releasing
        // first therefore cancelled every click before its mouse-up arrived:
        // a button pressed and released cleanly did nothing at all, and only
        // a test driving a real window with real messages could see it.
        detail::noteWin32Mouse(PointerSample::Phase::Up, self->pointOf(lp));
        router.mouseUp(self->pointOf(lp), shiftHeld(), ctrlHeld(), altHeld());
        // Only OUR capture. ReleaseCapture releases the thread's, and a combo
        // box opens its menu inside the mouseUp above -- the menu takes the
        // capture to hear clicks outside it, and releasing here took it away
        // again: the menu could then never be dismissed except by choosing.
        // And a menu keeps its own, for the same reason.
        if (session->open && !self->isPopup_ && GetCapture() == hwnd) ReleaseCapture();
        if (session->open) self->followFocus(/*acted=*/true);
        return settled();
      case WM_MOUSELEAVE:
        // Consumed by the message it produced: re-armed on the next move, or
        // the second exit never arrives.
        self->trackingLeave_ = false;
        router.mouseExitWindow();
        return settled();
      case WM_MOUSEWHEEL: {
        // Wheel coordinates are in SCREEN space, unlike every other mouse
        // message. Using them unconverted sends the event to whatever is at
        // that spot on the desktop, which inside a host is another plugin.
        POINT p{(short) LOWORD(lp), (short) HIWORD(lp)};
        ScreenToClient(hwnd, &p);
        const float delta = (float) GET_WHEEL_DELTA_WPARAM(wp) / (float) WHEEL_DELTA;
        router.mouseWheel(self->backing_.toLogical(p.x, p.y), delta, shiftHeld(),
                                  ctrlHeld(), altHeld());
        return settled();
      }
      // A host's window may be a dialog, and a dialog keeps Tab, Return, Escape
      // and the arrows for itself unless the window that has the keyboard says it
      // wants them.
      case WM_GETDLGCODE:
        if (router.focused()) return DLGC_WANTALLKEYS | DLGC_WANTCHARS | DLGC_WANTARROWS;
        break;
      // ── Keyboard ───────────────────────────────────────────────────────
      //
      // Windows reports a key twice and means different things each time.
      // WM_KEYDOWN is a KEY -- a physical one, before the layout, which is
      // where arrows and Return and Tab come from. WM_CHAR is a CHARACTER,
      // after the layout, dead keys and any input method have had their say,
      // and it is the only one that knows what an AltGr combination on a
      // German keyboard actually produced.
      //
      // Handling only the first gives a field that cannot type an accent.
      // Handling only the second gives one where the arrow keys do nothing.
      case WM_KEYDOWN:
      case WM_SYSKEYDOWN: {
        const bool ctrl = ctrlHeld(), alt = altHeld();
        const int code = self->namedKey((int) wp);
        self->dropNextChar_ = false;

        if (code == KeyPress::None) {
          // ── A modifier combination ──
          //
          // Ctrl+A does not reach WM_CHAR as 'a'. It reaches it as 0x01, the
          // ASCII control code -- and Ctrl+S as 0x13, and Ctrl+[ as 0x1b,
          // which is indistinguishable from Escape. So every shortcut in this
          // SDK was dead: TextEditor compares key.character against 'a' for
          // select-all, and nothing ever delivered that. Select-all, copy, cut
          // and paste by keyboard did NOTHING in any generated plugin, and the
          // unit tests passed because they synthesise a KeyPress the peer
          // could not produce.
          //
          // The letter is recovered from the virtual key here, and ONLY here.
          // Without a modifier, WM_CHAR remains the only correct source --
          // it is the one that has seen the user's layout, their dead keys and
          // their input method, and taking letters from the virtual key would
          // give an American keyboard to everybody.
          if (!ctrl && !alt) break; // an ordinary letter; WM_CHAR has it
          // AltGr, which Windows reports as Ctrl and the right-hand Alt. It is
          // how a German keyboard types @ and a Polish one half its letters, and
          // WM_CHAR has what it typed. As a shortcut, AltGr+V pasted.
          if (ctrl && alt && (GetKeyState(VK_RMENU) & 0x8000) != 0) break;
          const uint32_t typed = characterForVirtualKey((int) wp);
          if (typed == 0) break;
          KeyPress key;
          key.character = typed;
          key.shiftDown = shiftHeld();
          key.ctrlDown = ctrl;
          key.altDown = alt;
          if (router.keyPressed(key) || !session->open) {
            // The character it would have typed is already in the queue.
            if (session->open) self->dropNextChar_ = true;
            return settled();
          }
          break;
        }

        KeyPress key;
        key.keyCode = code;
        key.shiftDown = shiftHeld();
        key.ctrlDown = ctrl;
        key.altDown = alt;
        if (router.keyPressed(key) || !session->open) {
          // Return or Escape may have ended the edit, and the host wants its
          // keyboard back the moment nobody is typing.
          if (session->open) self->syncKeyboardFocus();
          return settled();
        }
        break;
      }
      // What Alt with a letter types, after the shortcut it was. Left to Windows,
      // Alt+F opened the host's File menu as well.
      case WM_SYSCHAR:
        if (!self->dropNextChar_) break;
        self->dropNextChar_ = false;
        return 0;
      case WM_CHAR: {
        if (self->dropNextChar_) { // of a shortcut that has been acted on
          self->dropNextChar_ = false;
          return 0;
        }
        // Surrogates arrive as two separate WM_CHARs. Pairing them is what
        // makes anything outside the basic plane -- an emoji in a preset name
        // -- arrive as one character instead of two broken halves.
        const wchar_t unit = (wchar_t) wp;
        if (unit >= 0xd800 && unit <= 0xdbff) {
          self->pendingHighSurrogate_ = unit;
          return 0;
        }
        uint32_t cp = unit;
        if (unit >= 0xdc00 && unit <= 0xdfff) {
          if (self->pendingHighSurrogate_ == 0) return 0; // an orphan; nothing to pair
          cp = 0x10000u + (((uint32_t) self->pendingHighSurrogate_ - 0xd800u) << 10) +
               ((uint32_t) unit - 0xdc00u);
        }
        self->pendingHighSurrogate_ = 0;
        // Return, Escape, Ctrl+A: WM_KEYDOWN has delivered those, by name.
        if (cp < 0x20 || cp == 0x7f) break;
        KeyPress key;
        key.character = cp;
        key.shiftDown = shiftHeld();
        // AltGr is reported as Ctrl+Alt. A PRINTABLE character arriving with
        // both is text the layout produced -- @, the euro sign, braces and the
        // pipe on German and French keyboards -- not a shortcut, and passing
        // the modifiers on made the text field refuse every one of them.
        const bool ctrl = ctrlHeld(), alt = altHeld();
        const bool altGr = ctrl && alt && cp >= 0x20;
        key.ctrlDown = ctrl && !altGr;
        key.altDown = alt && !altGr;
        if (router.keyPressed(key) || !session->open) {
          return settled();
        }
        break;
      }
      // ── Files dropped from the desktop ─────────────────────────────────
      //
      // WM_DROPFILES rather than a full IDropTarget. The difference matters and
      // the trade is deliberate: IDropTarget gives live feedback WHILE the
      // pointer is over the window -- a highlight, a copy cursor -- and costs a
      // COM object, an OLE initialisation the host may or may not have done on
      // this thread, and a registration to unwind. WM_DROPFILES gives no
      // feedback until the drop but needs one call and no COM at all.
      //
      // A plugin is a guest in someone else's process. Calling OleInitialize on
      // a thread the host already initialised with different flags fails, and
      // failing to unregister on unload leaves a dangling interface pointer in
      // the shell. So: the simple one, and fileDragEnter is delivered at the
      // moment of the drop rather than before it. The component tree's
      // interface is the same either way, so a peer that CAN do better -- X11
      // must, because XDND requires answering before the release -- does.
      case WM_DROPFILES: {
        HDROP drop = (HDROP) wp;
        std::vector<std::string> files;
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
          const UINT chars = DragQueryFileW(drop, i, nullptr, 0);
          if (chars == 0) continue;
          std::wstring wide((size_t) chars + 1, L'\0');
          DragQueryFileW(drop, i, &wide[0], chars + 1);
          wide.resize(chars);
          const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int) wide.size(),
                                                nullptr, 0, nullptr, nullptr);
          std::string utf8((size_t) bytes, '\0');
          if (bytes > 0)
            WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int) wide.size(), &utf8[0], bytes,
                                nullptr, nullptr);
          files.push_back(std::move(utf8));
        }
        POINT at{};
        DragQueryPoint(drop, &at);
        // FINISHED before anything else runs. A handler that opens a file
        // dialog or blocks would otherwise hold the shell's memory for as long
        // as it takes, and the shell is waiting on us.
        DragFinish(drop);

        if (!files.empty()) {
          // DragQueryPoint answers in DEVICE pixels like every other Windows
          // coordinate, so it goes through the same conversion. Missed on the
          // first pass through this file, and it would have been invisible:
          // at 200% a dropped file lands on whatever is twice as far down and
          // across, which for a sampler means the wrong pad or none at all.
          const Point p = self->backing_.toLogical(at.x, at.y);
          // Enter and exit around the drop, so a target that highlights on
          // fileDragEnter gets its highlight turned off again -- the
          // WM_DROPFILES path never delivers a hover, and a target written
          // against the X11 one would otherwise stay lit forever.
          router.fileDragMove(files, p);
          router.filesDropped(files, p);
        }
        return settled();
      }

#if defined(SONORE_HAS_WIN32_POINTER)
      // ── Pens and fingers ────────────────────────────────────────────────
      //
      // Handled here, they are delivered with their pressure, tilt and
      // finger index (mouse_input.h), and returning 0 stops Windows turning
      // them into the WM_LBUTTONDOWN and WM_MOUSEMOVE above -- so nothing
      // arrives twice. The mouse is not a pointer here (nobody called
      // EnableMouseInPointer, and a plugin must not), so it keeps the legacy
      // path; anything the handler declines goes to DefWindowProc, which
      // makes legacy messages of it as it always did.
      case WM_POINTERDOWN:
      case WM_POINTERUPDATE:
      case WM_POINTERUP:
      case WM_POINTERLEAVE:
      case WM_POINTERCAPTURECHANGED: {
        // A finger is sent to the window under it whoever has the mouse, so a
        // menu's capture never tells it of one outside. Told here: it is
        // dismissed, and that touch goes nowhere else, as a click does not.
        const int pointer = (int) LOWORD(wp);
        std::vector<int>& dismissing = self->dismissingPointers_;
        const auto known = std::find(dismissing.begin(), dismissing.end(), pointer);
        const bool dismisses = known != dismissing.end();
        if (dismisses && msg != WM_POINTERUPDATE) dismissing.erase(known); // over
        if (msg == WM_POINTERDOWN) {
          if (NativeWindow* menu = self->menuWithTheMouse()) {
            dismissing.push_back(pointer);
            if (const std::function<void()> dismissed = menu->onDismissedOutside) dismissed();
            return 0;
          }
        } else if (dismisses) {
          return 0; // DefWindowProc would make a click of it
        }
        if (handleWin32PointerMessage(
                router, hwnd, msg, wp,
                [self](int x, int y) { return self->backing_.toLogical(x, y); }, shiftHeld(),
                ctrlHeld(), altHeld())) {
          if (session->open && msg == WM_POINTERDOWN) {
            if (self->uiaRoot_) self->uiaRoot_->forgetReader();
            self->syncKeyboardFocus();
          }
          if (session->open && msg == WM_POINTERUP) self->followFocus(/*acted=*/true);
          return settled();
        }
        break;
      }
#endif
      case WM_CAPTURECHANGED:
        // Something took capture away -- a modal dialog, Alt-Tab. The gesture
        // is over whether the component liked it or not, and leaving the
        // router mid-drag would deliver the next unrelated move as a drag.
        //
        // Harmless after a normal release, because the router has already
        // ended that gesture and has nothing captured to tell.
        if ((HWND) lp == hwnd) return 0; // taken again by us, which is no loss
        if (self->menuLostTheMouse()) {
          // A menu that cannot hear a click outside is over.
          if (const std::function<void()> dismissed = self->onDismissedOutside) dismissed();
          return 0;
        }
        detail::noteWin32Mouse(PointerSample::Phase::Cancel, {-1.0f, -1.0f});
        router.cancelDrag(); // nobody let go of it, so it is not dropped
        router.mouseUp({-1.0f, -1.0f});
        return settled();
      default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
  }

  HWND hwnd_ = nullptr;
  Component* content_ = nullptr;
  std::shared_ptr<WindowSession> session_;
  MouseRouter* router_ = nullptr; // the session's, while there is one
  Backing backing_;
  uia::RootProvider* uiaRoot_ = nullptr;
  detail::OleDropTarget* oleDrop_ = nullptr;
  bool oleInitialised_ = false;
  bool uiaAsked_ = false; // a reader has asked for this window's provider
  /** What a reader calls this window. Set before open(); a plugin's name is
   *  the only thing distinguishing one editor from another in a host running
   *  twelve of them. */
  std::string accessibleWindowName_ = "Plugin editor";
  std::vector<uint8_t> scratch_;
  /** What the caller ASKED for, kept so a scale change can re-derive the device
   *  size. Recomputing it from the current device size and scale would drift by
   *  a rounding every time somebody dragged the window between monitors. */
  float logicalWidth_ = 0.0f, logicalHeight_ = 0.0f;
  Point lastMouse_;
  /** The user has gone somewhere that this menu will not hear a click from. */
  bool menuLostTheMouse() const {
    return session_ && session_->open && isPopup_ && grabsMouse_ &&
           (GetCapture() != hwnd_ || GetForegroundWindow() != foreground_);
  }

  /** The menu, another of this module's windows, that holds the mouse; null
   *  when none does or this window is one itself. */
  NativeWindow* menuWithTheMouse() const {
    if (isPopup_ && grabsMouse_) return nullptr;
    const HWND holder = GetCapture();
    if (!holder || (ATOM) GetClassLongPtrW(holder, GCW_ATOM) != registerClass()) return nullptr;
    auto* menu = (NativeWindow*) GetWindowLongPtrW(holder, GWLP_USERDATA);
    return menu && menu->isPopup_ && menu->grabsMouse_ ? menu : nullptr;
  }

  HWND foreground_ = nullptr;   // when the menu opened
  std::vector<int> dismissingPointers_; // the fingers and pens put down to close a menu, until they lift
  bool dropNextChar_ = false;   // a shortcut's, already acted on
  Component* syncedFocus_ = nullptr; // as of the last syncKeyboardFocus; compared, never followed
  bool scaleGiven_ = false;     // by setScale(), so not the monitor's to change
  bool trackingLeave_ = false;
  bool inTick_ = false;
  int clicks_ = 0; // in a row
  DWORD lastClickTime_ = 0;
  int lastClickX_ = 0, lastClickY_ = 0;
  bool isPopup_ = false;
  /** A popup's scale, from the editor that opened it; 0 = the monitor's. */
  float popupScale_ = 0.0f;
  bool grabsMouse_ = true;
  wchar_t pendingHighSurrogate_ = 0;
  static constexpr UINT_PTR kTimerId = 1;
};

} // namespace gfx
} // namespace sonore
