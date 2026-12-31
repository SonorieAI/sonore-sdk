// SPDX-License-Identifier: Apache-2.0
//
// The X11 window, so the native UI is not a Windows-only thing.
//
// ── Why this is small ───────────────────────────────────────────────────────
//
// The rasteriser is shared. Everything with a rule in it -- coverage, winding,
// gradients, text, hit-testing, gestures -- already ran and was checked before
// this file existed, and is byte-for-byte identical on every platform. What is
// left for a platform is three things: make a window, put a rectangle of pixels
// in it, and turn its input into MouseEvents. That is the whole file.
//
// ── Why libX11 is opened rather than linked ─────────────────────────────────
//
// Same reasoning as the GTK webview next door. A plugin that links libX11 hard
// fails to LOAD on a host that does not have it -- a Wayland-only session, a
// headless render farm -- and it fails with a loader error, which is the least
// diagnosable failure a plugin can have. Opened at runtime, the plugin loads,
// says why it has no native window, and the wrapper falls back.
//
// ── The headers, though ─────────────────────────────────────────────────────
//
// XEvent is a union of thirty structures and its layout is the ABI. Hand-rolling
// it the way the AU shim hand-rolls Apple's declarations would be inviting a
// silent mismatch, so this compiles against <X11/Xlib.h> when it is there and
// compiles to "unavailable, and here is why" when it is not. Nothing links.
//
// Including them is not free, and the cost is names. Xlib puts Window, Font,
// Cursor, Screen and Time into the GLOBAL namespace as typedefs, and None,
// Bool, Success, Always and Complex in as MACROS. The macros are put away at
// the bottom of this file. The typedefs cannot be -- they are types, not
// definitions -- and two of them collide with names this SDK already has:
//
//   sonore::gfx::Font  vs  ::Font    (an XID for a server-side font)
//   sonore::Window     vs  ::Window  (fft.h has a window-function selector)
//
// Inside this file every X11 type is spelled ::Window, ::Font and so on. A file
// that says `using namespace sonore::gfx` AND includes this one has to spell
// ours out the same way. There is no version of this that costs nothing.
//
// ── Input methods (XIM) -- compiled, not run ────────────────────────────────
//
// As of 2026-10-14 the XIM half of this file has been compiled against the
// real Xlib.h and never run: there is no X server here, and the CI that runs
// x11_window_test under Xvfb has no input method server either. What a Linux
// developer runs to see it work is tests/x11_input_selftest.cpp.
//
// Opened LAZILY, the first time a text field takes the focus: an editor of
// knobs never talks to an input method server at all. Then:
//
//  - XOpenIM after XSetLocaleModifiers(""), which is how XMODIFIERS
//    (@im=ibus, @im=fcitx) picks the server. No server means no XIM; the
//    peer says so, registers to be told when one starts, and types as before.
//  - XCreateIC with the first style the server offers, in this order:
//    on-the-spot (XIMPreeditCallbacks) -- the composition drawn in the field
//    through gfx/text_input.h, as on macOS -- then over-the-spot
//    (XIMPreeditPosition: the server draws it at XNSpotLocation, the caret),
//    then root-window (XIMPreeditNothing: the server's own window). In a
//    locale that is not UTF-8 over-the-spot comes first: Xlib converts the
//    preedit into the locale's encoding before the callbacks see it, and
//    Japanese does not survive the C locale. SONORE_XIM_STYLE overrides the
//    order (callbacks, position, nothing); SONORE_X11_NO_IME turns it off.
//  - XFilterEvent on every event first, as the protocol requires, and
//    Xutf8LookupString for committed text -- which arrives as a KeyPress the
//    server sends back, and may be a whole word.
//  - XSetICFocus while a text field has the focus and the window has the X
//    focus; XUnsetICFocus otherwise, so the input method does not compose
//    over a knob's shortcuts.
//
// Every failure is reported in inputMethodStatus() and, once per process, on
// stderr: an input method that silently does nothing is indistinguishable
// from one nobody wrote.
#pragma once

#if defined(__linux__) && defined(__has_include)
#if __has_include(<X11/Xlib.h>)
#define SONORE_X11_HEADERS 1
#endif
#endif

#if defined(SONORE_X11_HEADERS)

#include <dlfcn.h>
#include <langinfo.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// X.h defines KeyPress and KeyRelease as event-type CONSTANTS, and this SDK
// has a KeyPress struct. Left alone, every `sonore::gfx::KeyPress` below
// expands to `sonore::gfx::2` and the compiler reports it from inside X.h,
// hundreds of lines from anything that mentions either name.
//
// Captured as real constants and undefined here, BEFORE component.h declares
// the struct. The rest of X11's macro pollution is put away at the bottom of
// this file; these two cannot wait that long.
namespace sonore {
namespace gfx {
namespace x11 {
constexpr int kKeyPressEvent = KeyPress;
constexpr int kKeyReleaseEvent = KeyRelease;
/** X11's None: the null resource id. Our KeyPress enum has a None too, and
 *  `KeyPress::None` expanding to `KeyPress::0L` is the same collision one line
 *  down. */
constexpr unsigned long kNoneResource = None;
} // namespace x11
} // namespace gfx
} // namespace sonore
#undef KeyPress
#undef KeyRelease
#undef None

#include "../path_io.h"
#include "clipboard.h"
#include "backing.h"
#include "component.h"
#include "displays.h"
#include "external_drag.h"
#include "graphics.h"
#include "vblank.h"
#include "text_drag.h"
#include "text_input.h"
#include "uri_list.h"

namespace sonore {
namespace gfx {
namespace x11 {

/**
 * The pieces of Xlib this needs, resolved once.
 *
 * Deliberately a short list. Every entry here is a thing a plugin window
 * genuinely cannot do without, and the list not growing is the measure of
 * whether the shared-rasteriser design held.
 */
struct XlibApi {
  bool ok = false;

  ::Display* (*XOpenDisplay)(const char*) = nullptr;
  int (*XCloseDisplay)(::Display*) = nullptr;
  ::Window (*XCreateWindow)(::Display*, ::Window, int, int, unsigned, unsigned, unsigned, int, unsigned,
                          ::Visual*, unsigned long, ::XSetWindowAttributes*) = nullptr;
  int (*XDestroyWindow)(::Display*, ::Window) = nullptr;
  int (*XSelectInput)(::Display*, ::Window, long) = nullptr;
  int (*XMapWindow)(::Display*, ::Window) = nullptr;
  int (*XUnmapWindow)(::Display*, ::Window) = nullptr;
  int (*XResizeWindow)(::Display*, ::Window, unsigned, unsigned) = nullptr;
  int (*XFlush)(::Display*) = nullptr;
  int (*XSync)(::Display*, Bool) = nullptr;
  unsigned long (*XNextRequest)(::Display*) = nullptr;
  int (*XGetInputFocus)(::Display*, ::Window*, int*) = nullptr;
  int (*XSetInputFocus)(::Display*, ::Window, int, ::Time) = nullptr;
  ::XErrorHandler (*XSetErrorHandler)(::XErrorHandler) = nullptr;
  int (*XPending)(::Display*) = nullptr;
  int (*XNextEvent)(::Display*, ::XEvent*) = nullptr;
  int (*XPeekEvent)(::Display*, ::XEvent*) = nullptr;
  Bool (*XCheckIfEvent)(::Display*, ::XEvent*, Bool (*)(::Display*, ::XEvent*, ::XPointer),
                        ::XPointer) = nullptr;
  ::GC (*XCreateGC)(::Display*, ::Drawable, unsigned long, ::XGCValues*) = nullptr;
  int (*XFreeGC)(::Display*, ::GC) = nullptr;
  ::XImage* (*XCreateImage)(::Display*, ::Visual*, unsigned, int, int, char*, unsigned, unsigned, int,
                          int) = nullptr;
  int (*XPutImage)(::Display*, ::Drawable, ::GC, ::XImage*, int, int, int, int, unsigned,
                   unsigned) = nullptr;
  int (*XFree)(void*) = nullptr;
  int (*XConnectionNumber)(::Display*) = nullptr;
  Status (*XGetWindowAttributes)(::Display*, ::Window, ::XWindowAttributes*) = nullptr;
  int (*XDefaultScreen)(::Display*) = nullptr;
  ::Visual* (*XDefaultVisual)(::Display*, int) = nullptr;
  ::Colormap (*XDefaultColormap)(::Display*, int) = nullptr;
  int (*XDefaultDepth)(::Display*, int) = nullptr;
  int (*XGrabPointer)(::Display*, ::Window, Bool, unsigned, int, int, ::Window, Cursor,
                      ::Time) = nullptr;
  int (*XUngrabPointer)(::Display*, ::Time) = nullptr;
  int (*XDisplayWidth)(::Display*, int) = nullptr;
  /** The X resource database as one string. How a desktop environment tells
   *  everybody its DPI: GNOME, KDE and every login script write Xft.dpi there,
   *  and it is the only answer that reflects what the USER chose rather than
   *  what the monitor's EDID claims. Optional -- a bare server has none. */
  char* (*XResourceManagerString)(::Display*) = nullptr;
  /** The screen's physical width in millimetres, for the fallback when no
   *  desktop has said anything. Optional for the same reason. */
  int (*XDisplayWidthMM)(::Display*, int) = nullptr;
  int (*XDisplayHeight)(::Display*, int) = nullptr;
  Bool (*XTranslateCoordinates)(::Display*, ::Window, ::Window, int, int, int*, int*,
                                ::Window*) = nullptr;
  /** Turns a key event into BOTH a keysym and the text it produced, applying
   *  the layout and any modifiers. Doing this by hand from the keycode would
   *  mean reimplementing every keyboard layout in the world. */
  int (*XLookupString)(::XKeyEvent*, char*, int, ::KeySym*, ::XComposeStatus*) = nullptr;
  Cursor (*XCreateFontCursor)(::Display*, unsigned int) = nullptr;
  int (*XDefineCursor)(::Display*, ::Window, Cursor) = nullptr;
  int (*XFreeCursor)(::Display*, Cursor) = nullptr;
  int (*XSetSelectionOwner)(::Display*, ::Atom, ::Window, ::Time) = nullptr;
  ::Window (*XGetSelectionOwner)(::Display*, ::Atom) = nullptr;
  int (*XDeleteProperty)(::Display*, ::Window, ::Atom) = nullptr;
  ::Atom (*XInternAtom)(::Display*, const char*, Bool) = nullptr;
  int (*XChangeProperty)(::Display*, ::Window, ::Atom, ::Atom, int, int, const unsigned char*,
                         int) = nullptr;
  int (*XGetWindowProperty)(::Display*, ::Window, ::Atom, long, long, Bool, ::Atom, ::Atom*, int*,
                            unsigned long*, unsigned long*, unsigned char**) = nullptr;
  int (*XSendEvent)(::Display*, ::Window, Bool, long, ::XEvent*) = nullptr;
  int (*XConvertSelection)(::Display*, ::Atom, ::Atom, ::Atom, ::Window, ::Time) = nullptr;

  // ── Input methods (XIM) ──
  //
  // OPTIONAL, like XResourceManagerString: every libX11 since X11R6 has them,
  // but a peer that could draw and click without them must not be refused
  // over them. hasInputMethods() is the question; a peer without them says
  // so in inputMethodStatus() and types as it always did.
  ::XIM (*XOpenIM)(::Display*, struct _XrmHashBucketRec*, char*, char*) = nullptr;
  Status (*XCloseIM)(::XIM) = nullptr;
  char* (*XGetIMValues)(::XIM, ...) = nullptr;
  char* (*XSetIMValues)(::XIM, ...) = nullptr;
  ::XIC (*XCreateIC)(::XIM, ...) = nullptr;
  void (*XDestroyIC)(::XIC) = nullptr;
  void (*XSetICFocus)(::XIC) = nullptr;
  void (*XUnsetICFocus)(::XIC) = nullptr;
  char* (*XSetICValues)(::XIC, ...) = nullptr;
  char* (*XGetICValues)(::XIC, ...) = nullptr;
  char* (*Xutf8ResetIC)(::XIC) = nullptr;
  Bool (*XFilterEvent)(::XEvent*, ::Window) = nullptr;
  int (*Xutf8LookupString)(::XIC, ::XKeyPressedEvent*, char*, int, ::KeySym*, Status*) = nullptr;
  ::XVaNestedList (*XVaCreateNestedList)(int, ...) = nullptr;
  char* (*XSetLocaleModifiers)(const char*) = nullptr;
  Bool (*XSupportsLocale)() = nullptr;
  Bool (*XRegisterIMInstantiateCallback)(::Display*, struct _XrmHashBucketRec*, char*, char*,
                                         ::XIDProc, ::XPointer) = nullptr;
  Bool (*XUnregisterIMInstantiateCallback)(::Display*, struct _XrmHashBucketRec*, char*, char*,
                                           ::XIDProc, ::XPointer) = nullptr;

  bool hasInputMethods() const {
    return XOpenIM && XCloseIM && XGetIMValues && XCreateIC && XDestroyIC && XSetICFocus &&
           XUnsetICFocus && XSetICValues && XGetICValues && XFilterEvent && Xutf8LookupString &&
           XVaCreateNestedList;
  }
};

inline const XlibApi& xlib() {
  static XlibApi api = [] {
    XlibApi a;
    // .so.6 first because that is what every current distribution ships; the
    // bare name only exists where the -dev package is installed, which on a
    // user's machine it is not.
    void* lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_GLOBAL);
    if (!lib) lib = dlopen("libX11.so", RTLD_LAZY | RTLD_GLOBAL);
    if (!lib) return a;

    bool all = true;
    auto bind = [&](const char* name, void* slot) {
      void* sym = dlsym(lib, name);
      if (!sym) all = false;
      std::memcpy(slot, &sym, sizeof(sym));
    };
    bind("XOpenDisplay", &a.XOpenDisplay);
    bind("XCloseDisplay", &a.XCloseDisplay);
    bind("XCreateWindow", &a.XCreateWindow);
    bind("XDestroyWindow", &a.XDestroyWindow);
    bind("XSelectInput", &a.XSelectInput);
    bind("XMapWindow", &a.XMapWindow);
    bind("XUnmapWindow", &a.XUnmapWindow);
    bind("XResizeWindow", &a.XResizeWindow);
    bind("XFlush", &a.XFlush);
    bind("XSync", &a.XSync);
    bind("XNextRequest", &a.XNextRequest);
    bind("XGetInputFocus", &a.XGetInputFocus);
    bind("XSetInputFocus", &a.XSetInputFocus);
    bind("XSetErrorHandler", &a.XSetErrorHandler);
    bind("XPending", &a.XPending);
    bind("XNextEvent", &a.XNextEvent);
    bind("XPeekEvent", &a.XPeekEvent);
    bind("XCheckIfEvent", &a.XCheckIfEvent);
    bind("XCreateGC", &a.XCreateGC);
    bind("XFreeGC", &a.XFreeGC);
    bind("XCreateImage", &a.XCreateImage);
    bind("XPutImage", &a.XPutImage);
    bind("XFree", &a.XFree);
    bind("XConnectionNumber", &a.XConnectionNumber);
    bind("XGetWindowAttributes", &a.XGetWindowAttributes);
    bind("XDefaultScreen", &a.XDefaultScreen);
    bind("XDefaultVisual", &a.XDefaultVisual);
    bind("XDefaultColormap", &a.XDefaultColormap);
    bind("XDefaultDepth", &a.XDefaultDepth);
    bind("XGrabPointer", &a.XGrabPointer);
    bind("XUngrabPointer", &a.XUngrabPointer);
    bind("XDisplayWidth", &a.XDisplayWidth);
    // Not through bind(): a server with no resource manager is normal, and
    // marking the whole API unusable over it would turn "no Xft.dpi" into "no
    // X11 peer at all".
    a.XResourceManagerString =
        (char* (*) (::Display*) ) dlsym(lib, "XResourceManagerString");
    a.XDisplayWidthMM = (int (*)(::Display*, int)) dlsym(lib, "XDisplayWidthMM");
    bind("XDisplayHeight", &a.XDisplayHeight);
    bind("XTranslateCoordinates", &a.XTranslateCoordinates);
    bind("XLookupString", &a.XLookupString);
    bind("XCreateFontCursor", &a.XCreateFontCursor);
    bind("XDefineCursor", &a.XDefineCursor);
    bind("XFreeCursor", &a.XFreeCursor);
    bind("XSetSelectionOwner", &a.XSetSelectionOwner);
    bind("XGetSelectionOwner", &a.XGetSelectionOwner);
    bind("XDeleteProperty", &a.XDeleteProperty);
    bind("XInternAtom", &a.XInternAtom);
    bind("XChangeProperty", &a.XChangeProperty);
    bind("XGetWindowProperty", &a.XGetWindowProperty);
    bind("XSendEvent", &a.XSendEvent);
    bind("XConvertSelection", &a.XConvertSelection);
    // Not through bind(): see the note on the struct. A missing one leaves its
    // slot null and hasInputMethods() false.
    auto optional = [&](const char* name, void* slot) {
      void* sym = dlsym(lib, name);
      std::memcpy(slot, &sym, sizeof(sym));
    };
    optional("XOpenIM", &a.XOpenIM);
    optional("XCloseIM", &a.XCloseIM);
    optional("XGetIMValues", &a.XGetIMValues);
    optional("XSetIMValues", &a.XSetIMValues);
    optional("XCreateIC", &a.XCreateIC);
    optional("XDestroyIC", &a.XDestroyIC);
    optional("XSetICFocus", &a.XSetICFocus);
    optional("XUnsetICFocus", &a.XUnsetICFocus);
    optional("XSetICValues", &a.XSetICValues);
    optional("XGetICValues", &a.XGetICValues);
    optional("Xutf8ResetIC", &a.Xutf8ResetIC);
    optional("XFilterEvent", &a.XFilterEvent);
    optional("Xutf8LookupString", &a.Xutf8LookupString);
    optional("XVaCreateNestedList", &a.XVaCreateNestedList);
    optional("XSetLocaleModifiers", &a.XSetLocaleModifiers);
    optional("XSupportsLocale", &a.XSupportsLocale);
    optional("XRegisterIMInstantiateCallback", &a.XRegisterIMInstantiateCallback);
    optional("XUnregisterIMInstantiateCallback", &a.XUnregisterIMInstantiateCallback);
    a.ok = all;
    return a;
  }();
  return api;
}

/** Whether the next event says the same thing later: the mouse further on, or
 *  the window at its next size. X keeps every one, up to a thousand moves a
 *  second, where Windows and macOS keep the newest: with a window laid out and
 *  painted after each, a knob ran on for as long as that took after the hand
 *  had stopped. Only neighbours, so nothing changes places with a press or a
 *  release; and only looked at, so an event loop run by a handler finds the
 *  queue as it is. */
inline bool overtaken(::Display* display, const ::XEvent& event) {
  const XlibApi& x = xlib();
  if ((event.type != MotionNotify && event.type != ConfigureNotify) || x.XPending(display) <= 0) return false;
  ::XEvent next;
  x.XPeekEvent(display, &next);
  if (next.type != event.type) return false;
  if (event.type == MotionNotify)
    return next.xmotion.window == event.xmotion.window && next.xmotion.state == event.xmotion.state;
  return next.xconfigure.window == event.xconfigure.window;
}

/** Say whose a window on the desktop is. A taskbar groups windows, and finds
 *  their icon, by the class; a desktop that is told nothing shows "Unknown",
 *  and has no process to offer to end when the window stops answering. */
inline void nameProgram(::Display* display, ::Window window) {
  const XlibApi& x = xlib();
  const std::string name = pathio::programName();
  std::string both = name; // the instance and the class, each with its end
  both += '\0';
  both += name;
  both += '\0';
  x.XChangeProperty(display, window, 67 /*XA_WM_CLASS*/, 31 /*XA_STRING*/, 8, PropModeReplace,
                    (const unsigned char*) both.data(), (int) both.size());
  // The process means something only beside the machine it is on.
  char machine[256] = {};
  if (gethostname(machine, sizeof(machine) - 1) != 0 || !machine[0]) return;
  x.XChangeProperty(display, window, 36 /*XA_WM_CLIENT_MACHINE*/, 31 /*XA_STRING*/, 8, PropModeReplace,
                    (const unsigned char*) machine, (int) std::strlen(machine));
  const long pid = (long) getpid(); // a format of 32 is given in longs
  x.XChangeProperty(display, window, x.XInternAtom(display, "_NET_WM_PID", 0), 6 /*XA_CARDINAL*/, 32, PropModeReplace,
                    (const unsigned char*) &pid, 1);
}

/**
 * Survives a request about a window somebody else can destroy, for as long as it
 * lives: ANOTHER program's, or ours, which goes with the host's.
 *
 * That window can be gone by the time the server reads the request, and an X
 * error nobody handles is not returned from anything: Xlib prints it and calls
 * exit(). In a plugin that is the host and the session, because a file manager
 * crashed. XDND's specification asks for exactly this handler.
 *
 * The handler is one per PROCESS, so it is held for one request and a round
 * trip, and an error on anybody else's connection goes to whoever had it.
 */
class ErrorTrap {
public:
  explicit ErrorTrap(::Display* display)
      : display_(display), first_(xlib().XNextRequest(display)), outer_(innermost()) {
    innermost() = this;
    previous_ = xlib().XSetErrorHandler(&ErrorTrap::handle);
  }
  ~ErrorTrap() {
    // An error is only here once the server has answered. Nothing was asked of
    // it, no wait: this is on the path of every repaint and every idle tick.
    if (xlib().XNextRequest(display_) != first_) xlib().XSync(display_, 0);
    xlib().XSetErrorHandler(previous_);
    innermost() = outer_;
  }
  ErrorTrap(const ErrorTrap&) = delete;
  ErrorTrap& operator=(const ErrorTrap&) = delete;

  /** Whether anything asked for so far has failed. Waits for the server. */
  bool failed() {
    xlib().XSync(display_, 0);
    return failed_;
  }

private:
  static ErrorTrap*& innermost() {
    static ErrorTrap* trap = nullptr;
    return trap;
  }
  static int handle(::Display* display, ::XErrorEvent* error) {
    // Traps nest: a menu opens on its own connection while the editor under it
    // is being painted. Only the outermost has somebody else's handler.
    ::XErrorHandler others = nullptr;
    for (ErrorTrap* trap = innermost(); trap; trap = trap->outer_) {
      if (trap->display_ == display) {
        trap->failed_ = true;
        return 0;
      }
      others = trap->previous_;
    }
    return others ? others(display, error) : 0;
  }

  ::Display* display_;
  unsigned long first_;
  ErrorTrap* outer_;
  ::XErrorHandler previous_ = nullptr;
  bool failed_ = false;
};

/** The key event a window is delivering to its tree, while it does: for a
 *  component that passes it on whole, as XEmbed asks. Null at any other time,
 *  and for a key that did not come from the server. */
inline const ::XKeyEvent*& currentKeyEvent() {
  static const ::XKeyEvent* event = nullptr;
  return event;
}

} // namespace x11

/**
 * The XDND atoms.
 *
 * X has no drag-and-drop of its own. XDND is a CONVENTION built on client
 * messages and selections, and every desktop implements it because there is
 * nothing else. It is a real handshake, not a notification: the source asks
 * whether we will take the drop and WAITS for an answer before the user is even
 * allowed to release, which is why the X11 peer can light a target on hover
 * where the Win32 one cannot.
 *
 * Interned once per display, because a round trip per atom per drag event would
 * be a dozen round trips a frame while the pointer moves.
 */
struct XdndAtoms {
  ::Atom aware = 0, enter = 0, position = 0, status = 0, drop = 0, leave = 0, finished = 0;
  ::Atom selection = 0, typeList = 0, actionCopy = 0;
  ::Atom uriList = 0, plainText = 0, plainTextUtf8 = 0, property = 0, proxy = 0;
  /** The CLIPBOARD selection, and the pieces of answering a request for it. */
  ::Atom clipboard = 0, utf8String = 0, targets = 0, clipboardProperty = 0, incremental = 0;

  void intern(::Display* display) {
    const x11::XlibApi& x = x11::xlib();
    auto get = [&](const char* name) { return x.XInternAtom(display, name, 0); };
    aware = get("XdndAware");
    enter = get("XdndEnter");
    position = get("XdndPosition");
    status = get("XdndStatus");
    drop = get("XdndDrop");
    leave = get("XdndLeave");
    finished = get("XdndFinished");
    selection = get("XdndSelection");
    typeList = get("XdndTypeList");
    actionCopy = get("XdndActionCopy");
    uriList = get("text/uri-list");
    plainText = get("text/plain");
    plainTextUtf8 = get("text/plain;charset=utf-8");
    proxy = get("XdndProxy");
    property = get("SonoreXdndDrop");
    clipboard = get("CLIPBOARD");
    utf8String = get("UTF8_STRING");
    targets = get("TARGETS");
    clipboardProperty = get("SonoreClipboard");
    incremental = get("INCR");
  }
};

/**
 * The source's half of XDND: a drag that began in one of our windows.
 *
 * The button is held by the window it was pressed in, so every move and the
 * release come to that window wherever the pointer is. Each move finds the
 * window below it that knows the protocol, says Enter to a new one and
 * Position to the same one, and hears back whether it would have the drop.
 * Positions wait for that answer, one at a time, as the specification asks.
 * What is dragged is served as a selection to whoever wants to read it.
 *
 * Every message is to a window of another program's, which may have gone.
 */
class X11DragSource {
public:
  /** What is offered, the best first. */
  using Payload = std::vector<std::pair<::Atom, std::string>>;

  X11DragSource(::Display* display, ::Window window, const XdndAtoms& atoms, Payload payload)
      : display_(display), window_(window), atoms_(atoms), payload_(std::move(payload)) {}

  /** Takes the pointer and the selection. False if somebody else has it. */
  bool begin(::Time when) {
    const x11::XlibApi& x = x11::xlib();
    if (!x.XSetSelectionOwner || !x.XGetSelectionOwner) return false;
    x.XSetSelectionOwner(display_, atoms_.selection, window_, when);
    if (x.XGetSelectionOwner(display_, atoms_.selection) != window_) return false;
    when_ = when;
    showPointer(when);
    return true;
  }

  /** Whether `event` was the drag's. Once it isOver() it wants no more. */
  bool handle(const ::XEvent& event) {
    switch (event.type) {
      case MotionNotify:
        if (stage_ != Stage::Carried) return false;
        rootX_ = event.xmotion.x_root;
        rootY_ = event.xmotion.y_root;
        when_ = event.xmotion.time;
        moved();
        return true;
      case ButtonPress:
        return stage_ == Stage::Carried;
      case ButtonRelease:
        if (stage_ != Stage::Carried) return false;
        if (event.xbutton.button != Button1) return true;
        when_ = event.xbutton.time;
        releasePointer();
        stage_ = Stage::LetGo;
        since_ = Clock::now();
        letGo();
        return true;
      case ClientMessage: {
        const ::XClientMessageEvent& m = event.xclient;
        const bool status = m.message_type == atoms_.status, finished = m.message_type == atoms_.finished;
        if (!status && !finished) return false;
        if (!over_ || (::Window) m.data.l[0] != over_) return true; // one it has left
        if (status) heard((m.data.l[1] & 1) != 0);
        else if (stage_ == Stage::Dropped) end(version_ < 5 || (m.data.l[1] & 1) != 0);
        return true;
      }
      case SelectionRequest:
        if (event.xselectionrequest.selection != atoms_.selection) return false;
        serve(event.xselectionrequest);
        return true;
      default:
        return false;
    }
  }

  /** A program that never answers is not waited for. */
  void tick() {
    const double waited = std::chrono::duration<double>(Clock::now() - since_).count();
    if (stage_ == Stage::LetGo && waited > 2.0) cancel();
    // Whoever has read it has it, and only forgot to say so.
    else if (stage_ == Stage::Dropped && waited > 10.0) end(served_);
    else if (stage_ == Stage::Carried && asked_ && waited > 1.0) {
      asked_ = false;
      if (moreToSay_) sayPosition();
    }
  }

  /** Escape, or the window closing. */
  void cancel() {
    if (stage_ == Stage::Over) return;
    if (stage_ == Stage::Dropped) {
      end(served_);
      return;
    }
    say(atoms_.leave, 0, 0, 0, 0);
    end(false);
  }

  bool isCarried() const { return stage_ == Stage::Carried; }
  bool isOver() const { return stage_ == Stage::Over; }
  bool wasTaken() const { return taken_; }

private:
  using Clock = std::chrono::steady_clock;
  /** With the button down; released, and waiting to hear if it is wanted;
   *  dropped, and waiting to hear that it was read; and over. */
  enum class Stage { Carried, LetGo, Dropped, Over };

  void moved() {
    int version = 0;
    ::Window to = 0;
    const ::Window over = findTarget(&to, &version);
    if (over != over_) {
      say(atoms_.leave, 0, 0, 0, 0);
      over_ = over;
      to_ = to;
      version_ = version < 5 ? version : 5;
      asked_ = moreToSay_ = false;
      setWanted(false);
      long types[3] = {0, 0, 0};
      for (size_t i = 0; i < payload_.size() && i < 3; ++i) types[i] = (long) payload_[i].first;
      say(atoms_.enter, (long) version_ << 24, types[0], types[1], types[2]);
    }
    if (over_) sayPosition();
  }

  void sayPosition() {
    if (asked_) {
      moreToSay_ = true;
      return;
    }
    moreToSay_ = false;
    asked_ = true;
    since_ = Clock::now();
    say(atoms_.position, 0, ((long) (rootX_ & 0xffff) << 16) | (long) (rootY_ & 0xffff), (long) when_,
        (long) atoms_.actionCopy);
  }

  void heard(bool wanted) {
    asked_ = false;
    setWanted(wanted);
    if (moreToSay_ && stage_ != Stage::Dropped) sayPosition(); // the last place is what counts
    if (stage_ == Stage::LetGo) letGo();
  }

  void letGo() {
    if (asked_) return; // the answer is on its way
    if (!over_ || !wanted_) {
      cancel();
      return;
    }
    stage_ = Stage::Dropped;
    since_ = Clock::now();
    say(atoms_.drop, 0, (long) when_, 0, 0);
  }

  void end(bool taken) {
    releasePointer();
    taken_ = taken;
    stage_ = Stage::Over;
  }

  /** The window under the pointer that takes drops, from the outermost in:
   *  that is where a program says so, for everything inside it. `to` is
   *  whoever it has asked to answer for it, or itself. */
  ::Window findTarget(::Window* to, int* version) {
    const x11::XlibApi& x = x11::xlib();
    const x11::ErrorTrap trap(display_);
    const ::Window root = RootWindow(display_, DefaultScreen(display_));
    ::Window at = root;
    for (int depth = 0; depth < 32; ++depth) {
      int localX = 0, localY = 0;
      ::Window child = 0;
      if (!x.XTranslateCoordinates(display_, root, at, rootX_, rootY_, &localX, &localY, &child) || !child)
        break;
      at = child;
      if (takesDrops(at, to, version)) return at;
    }
    return takesDrops(root, to, version) ? root : 0; // the desktop's own icons
  }

  bool takesDrops(::Window window, ::Window* to, int* version) {
    unsigned long value = 0;
    *to = window;
    // A proxy is one only if it says the same of itself: the property outlives
    // the program that left it.
    if (readLong(window, atoms_.proxy, &value) && value) {
      unsigned long self = 0;
      if (readLong((::Window) value, atoms_.proxy, &self) && self == value) *to = (::Window) value;
    }
    if (!readLong(*to, atoms_.aware, &value) || value < 3) return false;
    *version = (int) value;
    return true;
  }

  bool readLong(::Window window, ::Atom property, unsigned long* out) {
    const x11::XlibApi& x = x11::xlib();
    ::Atom type = 0;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char* data = nullptr;
    const bool ok = x.XGetWindowProperty(display_, window, property, 0, 1, 0, 0 /*any*/, &type, &format, &count,
                                         &remaining, &data) == 0 &&
                    data && format == 32 && count >= 1;
    if (ok) *out = *(const unsigned long*) data;
    if (data) x.XFree(data);
    return ok;
  }

  void say(::Atom what, long l1, long l2, long l3, long l4) {
    if (!over_) return;
    ::XEvent e{};
    e.type = ClientMessage;
    e.xclient.display = display_;
    e.xclient.window = over_;
    e.xclient.message_type = what;
    e.xclient.format = 32;
    const long data[5] = {(long) window_, l1, l2, l3, l4};
    for (int i = 0; i < 5; ++i) e.xclient.data.l[i] = data[i];
    const x11::ErrorTrap trap(display_);
    x11::xlib().XSendEvent(display_, to_, 0, 0, &e);
  }

  void serve(const ::XSelectionRequestEvent& request) {
    const x11::XlibApi& x = x11::xlib();
    ::XEvent reply{};
    reply.type = SelectionNotify;
    reply.xselection.display = display_;
    reply.xselection.requestor = request.requestor;
    reply.xselection.selection = request.selection;
    reply.xselection.target = request.target;
    reply.xselection.time = request.time;
    reply.xselection.property = 0;
    const ::Atom property = request.property ? request.property : request.target; // from an old client
    const x11::ErrorTrap trap(display_);
    if (request.target == atoms_.targets) {
      std::vector<::Atom> offered{atoms_.targets};
      for (const auto& p : payload_) offered.push_back(p.first);
      x.XChangeProperty(display_, request.requestor, property, 4 /*XA_ATOM*/, 32, 0 /*PropModeReplace*/,
                        (const unsigned char*) offered.data(), (int) offered.size());
      reply.xselection.property = property;
    }
    for (const auto& p : payload_)
      if (p.first == request.target) {
        x.XChangeProperty(display_, request.requestor, property, p.first, 8, 0 /*PropModeReplace*/,
                          (const unsigned char*) p.second.data(), (int) p.second.size());
        reply.xselection.property = property;
        if (stage_ == Stage::Dropped) served_ = true;
      }
    x.XSendEvent(display_, request.requestor, 0, 0, &reply);
  }

  void setWanted(bool wanted) {
    if (wanted == wanted_) return;
    wanted_ = wanted;
    if (stage_ == Stage::Carried) showPointer(when_);
  }

  /** The press holds the pointer already. This holds it in its place, for the
   *  shape: a hand with something in it, or a no-entry sign. */
  void showPointer(::Time when) {
    const x11::XlibApi& x = x11::xlib();
    const Cursor cursor = x.XCreateFontCursor ? x.XCreateFontCursor(display_, wanted_ ? 60u /*XC_hand2*/ : 24u /*XC_circle*/) : 0;
    grabbed_ = x.XGrabPointer(display_, window_, 0, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                              GrabModeAsync, GrabModeAsync, 0, cursor, when) == GrabSuccess || grabbed_;
    if (cursor && x.XFreeCursor) x.XFreeCursor(display_, cursor);
  }
  void releasePointer() {
    if (grabbed_) x11::xlib().XUngrabPointer(display_, CurrentTime);
    grabbed_ = false;
  }

  ::Display* display_;
  ::Window window_;
  XdndAtoms atoms_;
  Payload payload_;
  Stage stage_ = Stage::Carried;
  Clock::time_point since_ = Clock::now();
  int rootX_ = 0, rootY_ = 0;
  ::Time when_ = 0;
  ::Window over_ = 0, to_ = 0;
  int version_ = 0;
  bool asked_ = false, moreToSay_ = false; // a Position without its Status, and one after it
  bool wanted_ = false, served_ = false, taken_ = false, grabbed_ = false;
};

/**
 * A component tree in an X window, with the same surface as the Win32 one.
 *
 * Identical API on purpose: NativeEditor holds one or the other and knows
 * nothing about which, so a difference between the platforms has to be written
 * deliberately rather than arrived at.
 */
class NativeWindowX11 {
public:
  ~NativeWindowX11() { close(); }

  NativeWindowX11() = default;
  NativeWindowX11(const NativeWindowX11&) = delete;
  NativeWindowX11& operator=(const NativeWindowX11&) = delete;

  /** Called about thirty times a second, once someone is pumping. See the note
   *  on processEvents(): X gives a plugin no clock of its own. */
  std::function<void()> onTick;

  /** The window became another size, whoever changed it, and is about to draw.
   *  The content's to lay itself out again: a host may size the view it was
   *  given without saying so to anyone, and an AU's always does. */
  std::function<void()> onResized;

  /**
   * Open as a POPUP: an override-redirect window at desktop coordinates,
   * above everything, holding the pointer until it is dismissed.
   *
   * override_redirect is the X term for "the window manager must not touch
   * this": no frame, no title bar, no placement policy, no tiling. It is what
   * every menu on every X desktop is, and without it a tiling window manager
   * puts the plugin's menu in its own tile.
   */
  bool openPopup(Component& content, int screenX, int screenY, int width, int height,
                 bool grabMouse = true, float scale = 0.0f) {
    isPopup_ = true;
    grabsMouse_ = grabMouse;
    // The scale of the editor that opened it, when it has one, as on Win32: a
    // host that set the editor's scale itself is not the desktop, and a menu
    // at the desktop's would not be the size of the control that opened it.
    popupScale_ = scale;
    const bool ok = open(nullptr, content, width, height, screenX, screenY);
    if (!ok) {
      isPopup_ = false;
      return false;
    }
    takeMouse();
    x11::xlib().XFlush(display_);
    return true;
  }

  /** Fires when the mouse goes down anywhere that is NOT this window. */
  std::function<void()> onDismissedOutside;

  // ── The clipboard, which on X11 is a protocol rather than a place ────────
  //
  // There is no clipboard on X11. There is a SELECTION: the application that
  // copied still OWNS the text and must answer requests for it, and when it
  // quits the clipboard goes with it. So copying means taking ownership and
  // agreeing to serve data later, and pasting means asking whoever owns it and
  // WAITING.
  //
  // A plugin that ignored this would appear to copy and then paste nothing.

  /** Take ownership of CLIPBOARD and keep the text to serve. */
  void setClipboardText(const std::string& utf8) {
    if (!isOpen()) return;
    clipboardText_ = utf8;
    const x11::XlibApi& x = x11::xlib();
    if (!x.XSetSelectionOwner) return;
    const x11::ErrorTrap trap(display_);
    x.XSetSelectionOwner(display_, xdnd_.clipboard, window_, CurrentTime);
    x.XFlush(display_);
  }

  /**
   * Ask the owner for the clipboard, and wait briefly for it.
   *
   * Synchronous, deliberately. Paste is a keystroke a person just made and the
   * answer has to be in the field before the next frame; making it
   * asynchronous would mean the character appearing some indeterminate time
   * later. The wait is bounded -- an owner that never answers must not hang the
   * host's UI thread, and some do not answer at all.
   */
  bool getClipboardText(std::string* out) {
    if (!out || !isOpen()) return false;
    out->clear();
    const x11::XlibApi& x = x11::xlib();
    if (!x.XGetSelectionOwner || !x.XConvertSelection) return false;
    const x11::ErrorTrap trap(display_);

    const ::Window owner = x.XGetSelectionOwner(display_, xdnd_.clipboard);
    if (owner == 0) return false;
    for (NativeWindowX11* ours : clipboardWindows()) {
      if (owner != ours->window_) continue;
      // We own it, here or in another editor. Asking would only time out: the
      // reply is made on this same thread, which is currently inside this call.
      *out = ours->clipboardText_;
      return !out->empty();
    }

    x.XConvertSelection(display_, xdnd_.clipboard, xdnd_.utf8String, xdnd_.clipboardProperty,
                        window_, CurrentTime);
    x.XFlush(display_);

    // Up to about 200 ms, which is long enough for any responsive application
    // and short enough that a dead one is not felt as a freeze.
    //
    // The answer and nothing else. Whatever comes meanwhile stays where it is
    // until this is over: a letter typed after Ctrl+V went in before the text,
    // and a key that closes the window closed it under this.
    ::XEvent event;
    for (int i = 0; i < 200; ++i) {
      if (x.XCheckIfEvent(display_, &event, &isClipboardReply, (::XPointer) this)) {
        if (event.xselection.property == xdnd_.clipboardProperty) readClipboardReply(out);
        break; // or it was refused, and there is nothing to wait for
      }
      usleep(1000);
    }
    return !out->empty();
  }

  bool isPopup() const { return isPopup_; }

  /** Where the pointer last was, in this window's coordinates. */
  Point lastMousePosition() const { return lastMouse_; }

  /**
   * Where this window's top-left corner is on the desktop.
   *
   * XGetWindowAttributes reports x/y relative to the PARENT, and a plugin
   * window is nested inside the host's -- so translating to the root is the
   * only way to get an answer a menu can be placed with. XTranslateCoordinates
   * does exactly that, in one round trip.
   */
  void desktopOrigin(int* x, int* y) const {
    *x = 0;
    *y = 0;
    if (!isOpen()) return;
    const x11::ErrorTrap trap(display_);
    const x11::XlibApi& x11api = x11::xlib();
    const int screen = x11api.XDefaultScreen(display_);
    ::Window child = 0;
    int rx = 0, ry = 0;
    if (x11api.XTranslateCoordinates(display_, window_, RootWindow(display_, screen), 0, 0, &rx,
                                     &ry, &child)) {
      *x = rx;
      *y = ry;
    }
  }

  /** Ask the server for every monitor again, before a menu or a tooltip is
   *  placed. On a connection of its own: neither has a window yet. */
  static void refreshDisplays() {
    const x11::XlibApi& x = x11::xlib();
    ::Display* const display = x.ok ? x.XOpenDisplay(nullptr) : nullptr;
    if (!display) return;
    refreshDisplays(display);
    x.XCloseDisplay(display);
  }

  /** The desktop, so a menu can be placed inside it. Zeroes when closed. */
  void screenSize(int* width, int* height) const {
    *width = 0;
    *height = 0;
    if (!display_) return;
    const x11::XlibApi& x = x11::xlib();
    const int screen = x.XDefaultScreen(display_);
    *width = x.XDisplayWidth(display_, screen);
    *height = x.XDisplayHeight(display_, screen);
  }

  /** Open inside a host's window.
   *
   *  `parent` carries an X window id THROUGH a pointer, which is how both
   *  CLAP and VST3 hand one over -- it is an integer, not an address, and
   *  casting it as if it were one is the classic way to get a window that
   *  never appears. Null makes a top-level window, which is what the tests
   *  use. */
  bool open(void* parent, Component& content, int width, int height) {
    return open(parent, content, width, height, 0, 0);
  }

  bool open(void* parent, Component& content, int width, int height, int screenX, int screenY) {
    const bool popup = isPopup_;
    close();
    isPopup_ = popup; // close() clears it; this call is the one that set it
    const x11::XlibApi& x = x11::xlib();
    if (!x.ok) return false;

    // Our OWN connection, not the host's. Xlib is not thread-safe per ::Display
    // and a plugin sharing the host's would be two event loops reading one
    // socket -- which fails as lost events rather than as a crash, months
    // later, in somebody else's DAW.
    display_ = x.XOpenDisplay(nullptr);
    // The size arrives in LOGICAL units, as everything above this file is, and
    // the server only speaks device pixels. Converted HERE, before the window is
    // created: a window created at the wrong size and corrected afterwards is a
    // visible jump on every editor that opens on a scaled desktop.
    if (display_) {
      openScale_ = isPopup_ && popupScale_ > 0.0f ? popupScale_ : desktopScale(display_);
      logicalWidth_ = (float) width;
      logicalHeight_ = (float) height;
      width = Backing::toDevice(logicalWidth_, openScale_);
      height = Backing::toDevice(logicalHeight_, openScale_);
    }
    if (!display_) return false;

    const int screen = x.XDefaultScreen(display_);
    visual_ = x.XDefaultVisual(display_, screen);
    depth_ = x.XDefaultDepth(display_, screen);
    // 15- and 16-bit visuals still exist on old remote-X setups and would need
    // a second pixel path. Refusing by name beats drawing confetti.
    if (depth_ != 24 && depth_ != 32) {
      closeDisplay();
      return false;
    }

    ::Window parentWindow = parent ? (::Window) (uintptr_t) parent : rootOf(screen);

    ::XSetWindowAttributes attrs{};
    // SelectionRequest and SelectionNotify arrive regardless of the event mask
    // -- they are addressed to the window rather than selected for -- which is
    // why the clipboard needs no bit here.
    // FocusChange, so an input method's context can be focused only while the
    // window has the keyboard (see syncInputMethod).
    attrs.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                       LeaveWindowMask | EnterWindowMask | StructureNotifyMask | KeyPressMask |
                       FocusChangeMask;
    baseEventMask_ = attrs.event_mask;
    // No background pixel: every pixel comes from the bitmap, and letting the
    // server paint one first is a flash of flat colour on every resize -- the
    // same reason the Win32 class has no background brush.
    attrs.background_pixmap = x11::kNoneResource;
    attrs.bit_gravity = NorthWestGravity;
    // "The window manager must not touch this": no frame, no title bar, no
    // placement policy. Every menu on every X desktop is one of these, and
    // without it a tiling window manager puts a plugin's menu in its own tile.
    attrs.override_redirect = isPopup_ ? 1 : 0;

    // Said, or both are the parent's -- and a parent of another depth, as a
    // host's see-through window is, has none this window could use: the server
    // refused it, and there was no editor.
    attrs.border_pixel = 0;
    attrs.colormap = x.XDefaultColormap(display_, screen);

    // Asked of the server before it is believed: the host's window may be gone.
    bool made = false;
    {
      x11::ErrorTrap trap(display_);
      window_ = x.XCreateWindow(display_, parentWindow, isPopup_ ? screenX : 0,
                                isPopup_ ? screenY : 0, (unsigned) width, (unsigned) height, 0,
                                depth_, InputOutput, visual_,
                                CWEventMask | CWBackPixmap | CWBorderPixel | CWColormap | CWBitGravity | CWOverrideRedirect,
                                &attrs);
      gc_ = window_ ? x.XCreateGC(display_, window_, 0, nullptr) : nullptr;
      made = window_ && gc_ && !trap.failed();
      if (!made) {
        if (gc_) x.XFreeGC(display_, gc_);
        if (window_) x.XDestroyWindow(display_, window_);
        gc_ = nullptr;
        window_ = 0;
      }
    }
    if (!made) {
      closeDisplay();
      return false;
    }

    content_ = &content;
    session_ = std::make_shared<WindowSession>(content);
    router_ = &session_->router;
    backing_.setContent(content_);
    textDrop_ = std::make_shared<TextDragDispatcher>(content);
    // The desktop's scale before the first size, so the tree is laid out once
    // at the right one rather than at 100% and again a frame later.
    // The same scale the size was converted with a moment ago, so the two
    // cannot disagree.
    backing_.setScale(openScale_);
    backing_.setDeviceSize(width, height);
    detail::peerOpened(handle(), backing_);

    // Tell the desktop this window takes drops. Version 5 is what every
    // current implementation speaks; without this property no source will
    // even send us an XdndEnter.
    xdnd_.intern(display_);
    {
      const unsigned long version = 5;
      x.XChangeProperty(display_, window_, xdnd_.aware, 4 /*XA_ATOM*/, 32, 0 /*PropModeReplace*/,
                        (const unsigned char*) &version, 1);
    }

    {
      const x11::ErrorTrap trap(display_);
      x.XMapWindow(display_, window_);
    }

    // The Clipboard front-end has no way to reach a selection on its own: a
    // selection belongs to a WINDOW. So the open window installs itself, and
    // TextEditor's copy and paste reach the desktop rather than an in-process
    // string.
    //
    // Not a popup. A menu or a tooltip installed itself too, and its close()
    // then uninstalled the clipboard for the editor it had opened over: copy
    // and paste in the plugin went dead after the first tooltip. A text field
    // inside a popup is served by the editor's window, which outlives it.
    refreshDisplays(display_);
    if (!isPopup_) {
      clipboardWindows().push_back(this);
      activeForClipboard() = this;
      *Clipboard::setter() = [](const std::string& text) {
        if (NativeWindowX11* peer = activeForClipboard()) peer->setClipboardText(text);
      };
      *Clipboard::getter() = [](std::string* out) {
        NativeWindowX11* peer = activeForClipboard();
        return peer != nullptr && peer->getClipboardText(out);
      };
    }

    content_->repaint();
    render();
    return true;
  }

  void close() {
    const x11::XlibApi& x = x11::xlib();
    if (session_) session_->open = false;
    // A drag out of here ends with the window that serves it.
    std::function<void(bool)> dragFinished;
    bool dragTaken = false;
    if (dragOut_) {
      if (window_) dragOut_->cancel();
      dragTaken = dragOut_->wasTaken();
      dragOut_.reset();
      dragFinished = std::move(dragOutFinished_);
      dragOutFinished_ = nullptr;
    }
    // Handed on BEFORE the window goes, while it can still be asked whether it
    // owns the selection, and so the next copy never reaches a peer whose
    // display has been closed.
    releaseClipboard();
    // The input context and method before the window and the display they
    // belong to -- and the instantiate callback unregistered, or Xlib would
    // call into a peer that is gone the next time a server starts.
    if (display_) {
      giveKeyboardBack();
      // Another program's window embedded in this one would go with it.
      if (window_) detail::peerClosing(handle());
      // The host may have destroyed its window first, and ours went with it.
      // Most of what follows is then about things that are gone.
      {
        const x11::ErrorTrap trap(display_);
        closeInputMethod();
        forgetDrag(); // and not endDrag(): the tree it would tell may be gone
        if (image_) {
          // XDestroyImage would free the pixel buffer with it, and that buffer is
          // scratch_, which this object owns. Detach first.
          image_->data = nullptr;
          x.XFree(image_);
          image_ = nullptr;
        }
        if (gc_) {
          x.XFreeGC(display_, gc_);
          gc_ = nullptr;
        }
        if (window_) {
          // Released BEFORE the window goes. A grab outliving its window leaves
          // the whole desktop unable to click on anything until the connection
          // is dropped -- which is the single worst thing a plugin can do to a
          // person's session.
          if (isPopup_ && grabsMouse_) x.XUngrabPointer(display_, CurrentTime);
          x.XDestroyWindow(display_, window_);
          window_ = 0;
        }
      }
      closeDisplay();
    }
    // Whoever is delivering something holds a share of it until they are back.
    session_.reset();
    router_ = nullptr;
    content_ = nullptr;
    // The backing store too. It holds the same pointer and OUTLIVES the window
    // -- a peer is a member of NativeEditor and is reused across every open --
    // so leaving it set means the next paint reaches a component the editor has
    // already destroyed. On Win32 that was not theoretical: CreateWindowExW
    // dispatches WM_SIZE synchronously, so the second open() of a reused editor
    // painted through the first one's freed viewport before it had returned.
    backing_.setContent(nullptr);
    textDrop_.reset();
    // And its pixels, with the BGRA copy the XImage wrapped (detached above).
    // This object outlives the window, so what it holds now it holds until
    // the plugin is unloaded; the next open() allocates both again.
    backing_.release();
    std::vector<uint8_t>().swap(scratch_);
    isPopup_ = false;
    // And what belonged to that window rather than to this object. A new one has
    // the server's arrow, whatever the last one was showing.
    hasMouse_ = false;
    currentCursor_ = MouseCursor::Default;
    lastMouse_ = Point();
    lastClickTime_ = 0;
    if (dragFinished) dragFinished(dragTaken); // the last thing: it is the application's
  }

  /** The window that currently serves the clipboard. One per process is right:
   *  a host with two editors open has two windows, and either can serve. */
  static NativeWindowX11*& activeForClipboard() {
    static NativeWindowX11* active = nullptr;
    return active;
  }

  /** Every open window that can serve it, newest last: closing one of two
   *  editors used to leave the other with no clipboard at all. */
  static std::vector<NativeWindowX11*>& clipboardWindows() {
    static std::vector<NativeWindowX11*> open;
    return open;
  }

  /** Out of the list, and if this window was serving, hand the clipboard to
   *  the newest one left -- with the text, when this window owned the
   *  selection: on X11 a selection dies with its owner, and closing one
   *  editor would otherwise empty the clipboard the user had just copied to
   *  from it. */
  void releaseClipboard() {
    std::vector<NativeWindowX11*>& open = clipboardWindows();
    for (size_t i = 0; i < open.size(); ++i)
      if (open[i] == this) {
        open.erase(open.begin() + (std::ptrdiff_t) i);
        break;
      }
    // What was copied here is still what the user copied, whichever window is
    // the active one by now.
    const x11::XlibApi& x = x11::xlib();
    const bool owned = display_ && window_ && x.XGetSelectionOwner &&
                       x.XGetSelectionOwner(display_, xdnd_.clipboard) == window_;
    if (activeForClipboard() == this) activeForClipboard() = open.empty() ? nullptr : open.back();
    NativeWindowX11* heir = activeForClipboard();
    if (!heir) {
      *Clipboard::setter() = nullptr;
      *Clipboard::getter() = nullptr;
      return;
    }
    if (owned) heir->setClipboardText(clipboardText_);
  }

  void* handle() const { return (void*) (uintptr_t) window_; }
  bool isOpen() const { return window_ != 0 && display_ != nullptr; }
  Bitmap& bitmap() { return backing_.bitmap(); }

  /** A host that implements the scale extension overrides whatever the desktop
   *  said: it may be compositing our view into a surface it scales itself, and
   *  its answer is about the view where ours is only about the screen. */
  void setScale(float scale) {
    backing_.setScale(scale);
    render();
  }

  float scale() const { return backing_.scale(); }
  float logicalWidth() const { return backing_.logicalWidth(); }
  float logicalHeight() const { return backing_.logicalHeight(); }

  /** LOGICAL units, converted at the current scale. */
  void setLogicalSize(float width, float height) {
    logicalWidth_ = width;
    logicalHeight_ = height;
    setSize(Backing::toDevice(width, backing_.scale()),
            Backing::toDevice(height, backing_.scale()));
  }
  MouseRouter* router() { return router_; }

  /**
   * The X socket.
   *
   * A plugin on X11 has no clock and no message loop of its own: the host owns
   * both. CLAP says so explicitly and offers clap_host_posix_fd_support for
   * exactly this -- hand it this descriptor and the host calls back when
   * something arrives. Without it a plugin can only be pumped by a timer, which
   * works but adds up to 33 ms of lag to every click.
   */
  int connectionFd() const {
    if (!display_) return -1;
    return x11::xlib().XConnectionNumber(display_);
  }

  /** Where the last press or move was on the desktop, device pixels. An event
   *  says where it was in the window as the window was THEN: added to where
   *  the window is now, a drag that moves the window runs away from the hand. */
  Point pointerOnDesktop() const { return pointerOnDesktop_; }

  void setVisible(bool shouldBeVisible) {
    if (!isOpen()) return;
    {
      const x11::ErrorTrap trap(display_);
      const x11::XlibApi& x = x11::xlib();
      if (shouldBeVisible) x.XMapWindow(display_, window_);
      else x.XUnmapWindow(display_, window_);
      x.XFlush(display_);
    }
    // A button held as it goes comes up unheard, so the press is over now.
    const std::shared_ptr<WindowSession> session = session_; // the answer may be to close
    if (!shouldBeVisible && session && session->open && content_) session->router.endPressWithin(content_);
  }

  void setSize(int width, int height) {
    if (!isOpen() || width <= 0 || height <= 0) return;
    {
      const x11::ErrorTrap trap(display_);
      x11::xlib().XResizeWindow(display_, window_, (unsigned) width, (unsigned) height);
    }
    resized(width, height);
  }

  /**
   * Drain whatever the server has sent, then tick.
   *
   * Called from the host's fd callback, or from a timer where there is no fd
   * support. Never blocks: XPending is checked first, and XNextEvent is only
   * called when it says there is something -- a plugin that blocked here would
   * freeze the host's UI thread, which is the thread it is being called on.
   */
  void processEvents() {
    const std::shared_ptr<WindowSession> session = session_;
    if (!readEvents(session)) return;
    // A copy: one that destroys the window destroys onTick with it.
    if (const std::function<void()> tick = onTick) tick();
    if (!session->open) return;
    afterEvents(session);
  }

  /** processEvents() without onTick, for a host that calls about input as it
   *  comes and has a timer for the time. onTick counts its calls as a thirtieth
   *  of a second each, so one per mouse movement was a clock that ran fast
   *  under the mouse. */
  void processInput() {
    const std::shared_ptr<WindowSession> session = session_;
    if (readEvents(session)) afterEvents(session);
  }

  /** The input method, in words: the style negotiated and with what, or why
   *  there is none. Empty until a text field first takes the focus -- the
   *  input method is opened then and not before. */
  const std::string& inputMethodStatus() const { return imeStatus_; }

  /** Whether an input context is open: keys go through the input method. */
  bool inputMethodActive() const { return ic_ != nullptr; }

  /** The XIMPreedit* bit of the style in use, 0 with none. */
  unsigned long inputMethodPreeditStyle() const { return (unsigned long) (imStyle_ & 0xffu); }

  /** Where the input method was last told the caret is (XNSpotLocation), in
   *  device pixels of this window; false before it has been told. */
  bool inputMethodSpot(int* x, int* y) const {
    if (!spotSent_ || !x || !y) return false;
    *x = spot_.x;
    *y = spot_.y;
    return true;
  }

  /** Repaint if anything asked to be. */
  bool renderIfDirty() {
    if (!isOpen() || !content_ || !content_->isDirty()) return false;
    render();
    return true;
  }

private:
  /**
   * What one logical pixel is worth on this desktop.
   *
   * Xft.dpi first, because it is what the USER chose: a desktop environment
   * writes it into the resource database when somebody moves the scaling
   * slider, and every toolkit on the machine reads it. Whatever the monitor's
   * EDID says about its physical size is not that -- a 27-inch 4K screen at
   * arm's length and a 15-inch 4K laptop have nearly the same dot pitch and
   * want completely different scales.
   *
   * The physical fallback is deliberately COARSE, rounded to a quarter and
   * capped: computing 163/96 = 1.7 from a laptop panel and applying it exactly
   * gives an interface at a scale nothing else on the desktop is using. And
   * many servers report a made-up 1000x1000 mm, which comes out at 96 -- the
   * right answer, arrived at by accident, and the reason not to trust it
   * further than the nearest quarter.
   */
  static float desktopScale(::Display* display) {
    const x11::XlibApi& x = x11::xlib();
    if (!display) return 1.0f;

    if (x.XResourceManagerString) {
      if (const char* db = x.XResourceManagerString(display)) {
        // Hand-scanned rather than through Xrm: the database is a handful of
        // lines of "key:\tvalue", and pulling in XrmGetResource means four more
        // symbols and an XrmValue for one number.
        const char* key = "Xft.dpi:";
        for (const char* at = db; (at = std::strstr(at, key)) != nullptr; at += 8) {
          if (at != db && at[-1] != '\n') continue; // "...Xft.dpi:" inside another key
          const char* v = at + 8;
          while (*v == ' ' || *v == '\t') ++v;
          const double dpi = std::atof(v);
          if (dpi >= 48.0 && dpi <= 768.0) return (float) (dpi / 96.0);
          break;
        }
      }
    }

    if (!x.XDisplayWidth) return 1.0f;
    const int screen = x.XDefaultScreen ? x.XDefaultScreen(display) : 0;
    const int pixels = x.XDisplayWidth(display, screen);
    const int mm = x.XDisplayWidthMM ? x.XDisplayWidthMM(display, screen) : 0;
    if (pixels <= 0 || mm <= 0) return 1.0f;
    const double dpi = (double) pixels * 25.4 / (double) mm;
    const double raw = dpi / 96.0;
    // To the nearest quarter, and never below 1: an interface smaller than its
    // logical size is a bug in every case, where a slightly large one is a
    // preference.
    const double quarters = (double) (int) (raw * 4.0 + 0.5) / 4.0;
    return (float) (quarters < 1.0 ? 1.0 : (quarters > 4.0 ? 4.0 : quarters));
  }

  /**
   * Ask the server for every monitor, through Xinerama.
   *
   * Xinerama rather than XRandR: the query is one call returning an array of
   * rectangles, where XRandR needs a resource walk over CRTCs and outputs to
   * arrive at the same answer. Every server that has XRandR also answers
   * Xinerama, because desktop environments have relied on it for twenty years.
   *
   * dlopened separately, like everything else here -- libXinerama is a distinct
   * shared object and linking it would stop a plugin loading on a machine
   * without it, for a feature that degrades perfectly well to one screen.
   *
   * X has no concept of a work area, so bounds and workArea are the same. A
   * panel on X is a window like any other and the SDK cannot ask where it is
   * without a second protocol.
   */
  static void refreshDisplays(::Display* display) {
    struct ScreenInfo {
      int screen_number; // as a short, every screen came out no pixels wide
      short x_org, y_org;
      short width, height;
    };
    using QueryFn = ScreenInfo* (*) (::Display*, int*);
    using ActiveFn = Bool (*)(::Display*);

    static void* library = nullptr;
    static QueryFn query = nullptr;
    static ActiveFn active = nullptr;
    static bool tried = false;
    if (!tried) {
      tried = true;
      library = dlopen("libXinerama.so.1", RTLD_LAZY);
      if (!library) library = dlopen("libXinerama.so", RTLD_LAZY);
      if (library) {
        void* q = dlsym(library, "XineramaQueryScreens");
        void* a = dlsym(library, "XineramaIsActive");
        std::memcpy(&query, &q, sizeof(q));
        std::memcpy(&active, &a, sizeof(a));
      }
    }

    std::vector<Display> found;
    if (query && (!active || active(display))) {
      int count = 0;
      ScreenInfo* screens = query(display, &count);
      if (screens) {
        for (int i = 0; i < count; ++i) {
          Display d;
          d.bounds = Rect((float) screens[i].x_org, (float) screens[i].y_org,
                          (float) screens[i].width, (float) screens[i].height);
          d.workArea = d.bounds;
          // Xinerama does not say which is primary. Screen 0 is the
          // conventional answer and is what every toolkit assumes.
          d.isMain = i == 0;
          found.push_back(d);
        }
        x11::xlib().XFree(screens);
      }
    }

    if (found.empty()) {
      // No Xinerama, or a server with one screen. The X screen's own size is
      // the honest answer.
      const x11::XlibApi& x = x11::xlib();
      const int screen = x.XDefaultScreen(display);
      const int w = x.XDisplayWidth(display, screen), h = x.XDisplayHeight(display, screen);
      if (w > 0 && h > 0) {
        Display d;
        d.bounds = Rect(0.0f, 0.0f, (float) w, (float) h);
        d.workArea = d.bounds;
        d.isMain = true;
        found.push_back(d);
      }
    }
    // X has one scale for the desktop, the one this peer's windows take
    // (desktopScale): every screen gets it. It was never set, so scaleAt()
    // said 1 on a desktop at 200%.
    const float scale = desktopScale(display);
    for (Display& d : found) d.scale = scale;
    if (!found.empty()) Displays::set(std::move(found));
  }

  ::Window rootOf(int screen) const {
    // DefaultRootWindow is a macro over the Display struct, which is fine: it
    // reads a field, it does not call into the library.
    return RootWindow(display_, screen);
  }

  void closeDisplay() {
    if (!display_) return;
    x11::xlib().XCloseDisplay(display_);
    display_ = nullptr;
  }

  /** DEVICE pixels: ConfigureNotify reports the server's own, which are
   *  always device. The logical size is derived from the scale. */
  void resized(int width, int height) {
    if (!content_ || width <= 0 || height <= 0) return;
    if (backing_.deviceWidth() == width && backing_.deviceHeight() == height) return;
    backing_.setDeviceSize(width, height);
    // The XImage wraps the old buffer, which the resize has just replaced.
    dropImage();
    // A copy: one that closes the window may take onResized with it.
    if (const std::function<void()> laidOut = onResized) laidOut();
    render();
  }

  void dropImage() {
    if (!image_) return;
    image_->data = nullptr; // scratch_ is ours; see close()
    x11::xlib().XFree(image_);
    image_ = nullptr;
  }

  /** See the note on the Win32 peer's render(): the ground under the damaged
   *  area has to be cleared before the tree paints over it, or the previous
   *  frame shows through anything transparent. */
  void render() {
    if (!isOpen() || !content_) return;
    // One XPutImage per changed rectangle. Each is a request on the wire, and
    // sending three small ones beats sending one covering the whole window --
    // which is what a union used to produce.
    for (const PixelRect& r : backing_.render()) blit(r);
  }

  /** `area` is the part of the bitmap to send. */
  void blit(const PixelRect& area) {
    const x11::XlibApi& x = x11::xlib();
    const Bitmap& bm = backing_.bitmap();
    const int w = bm.width(), h = bm.height();
    if (w <= 0 || h <= 0) return;
    if (!isOpen()) return; // gone with the host's
    const x11::ErrorTrap trap(display_);

    // Already device pixels and already clipped by the backing store, but
    // intersected again: blit is also called from Expose, where the rectangle
    // is the server's and nothing here has vetted it.
    PixelRect region = area.intersection(bm.bounds());
    if (region.isEmpty()) return;

    // RGBA to BGRA, the same swap the Win32 blit does and for the same reason:
    // the rasteriser's byte order is chosen once, for the rasteriser, and each
    // platform pays for its own convention at the edge.
    //
    // Only the rectangle, which is all that is sent: this runs once for each
    // that changed, and with the whole window swapped every time, eight meters
    // cost three full repaints. The rest of the scratch buffer is old, and is
    // written before any of it is sent.
    scratch_.resize((size_t) w * (size_t) h * 4u);
    uint8_t* dst = scratch_.data();
    for (int row = region.y; row < region.y + region.h; ++row) {
      const size_t offset = ((size_t) row * (size_t) w + (size_t) region.x) * 4u;
      const uint8_t* from = bm.data() + offset;
      uint8_t* to = dst + offset;
      for (size_t i = 0, n = (size_t) region.w; i < n; ++i) {
        to[i * 4 + 0] = from[i * 4 + 2];
        to[i * 4 + 1] = from[i * 4 + 1];
        to[i * 4 + 2] = from[i * 4 + 0];
        to[i * 4 + 3] = from[i * 4 + 3];
      }
    }

    if (!image_ || image_->width != w || image_->height != h) {
      dropImage();
      image_ = x.XCreateImage(display_, visual_, (unsigned) depth_, ZPixmap, 0, (char*) dst,
                              (unsigned) w, (unsigned) h, 32, 0);
      if (!image_) return;
      // Stated rather than inherited. XCreateImage takes the byte order from
      // the DISPLAY, which for a remote X server on a big-endian machine is not
      // ours -- and the failure is a picture with red and blue swapped that
      // nobody can reproduce locally.
      image_->byte_order = LSBFirst;
    }
    image_->data = (char*) dst;
    // Source and destination are the same coordinates -- the scratch buffer is
    // the whole bitmap, and only the named rectangle is sent.
    x.XPutImage(display_, window_, gc_, image_, region.x, region.y, region.x, region.y,
                (unsigned) region.w, (unsigned) region.h);
    x.XFlush(display_);
  }

  /** A keysym, or None for anything that will arrive as text.
   *
   *  The values are from keysymdef.h and are stable ABI -- they have not
   *  changed since X11R6. Written out rather than included, because pulling in
   *  that header for these constants would add another file to the list a
   *  build has to have. */
  static int namedKey(::KeySym sym) {
    // XK_F1 (0xffbe) to XK_F12 (0xffc9), consecutive in keysymdef.h.
    if (sym >= 0xffbe && sym <= 0xffc9) return KeyPress::F1 + (int) (sym - 0xffbe);
    switch (sym) {
      case 0xff08: return KeyPress::Backspace; // XK_BackSpace
      case 0xff09: return KeyPress::Tab;       // XK_Tab
      case 0xfe20: return KeyPress::Tab;       // XK_ISO_Left_Tab, which is Shift+Tab
      case 0xff0d: return KeyPress::Return;    // XK_Return
      case 0xff8d: return KeyPress::Return;    // XK_KP_Enter
      case 0xff1b: return KeyPress::Escape;    // XK_Escape
      case 0xffff: return KeyPress::Delete;    // XK_Delete
      case 0xff51: return KeyPress::Left;      // XK_Left
      case 0xff53: return KeyPress::Right;     // XK_Right
      case 0xff52: return KeyPress::Up;        // XK_Up
      case 0xff54: return KeyPress::Down;      // XK_Down
      case 0xff50: return KeyPress::Home;      // XK_Home
      case 0xff57: return KeyPress::End;       // XK_End
      case 0xff55: return KeyPress::PageUp;    // XK_Page_Up
      case 0xff56: return KeyPress::PageDown;  // XK_Page_Down
      // The keypad with Num Lock off: keysyms of its own for the same keys.
      case 0xff95: return KeyPress::Home;      // XK_KP_Home
      case 0xff96: return KeyPress::Left;      // XK_KP_Left
      case 0xff97: return KeyPress::Up;        // XK_KP_Up
      case 0xff98: return KeyPress::Right;     // XK_KP_Right
      case 0xff99: return KeyPress::Down;      // XK_KP_Down
      case 0xff9a: return KeyPress::PageUp;    // XK_KP_Page_Up
      case 0xff9b: return KeyPress::PageDown;  // XK_KP_Page_Down
      case 0xff9c: return KeyPress::End;       // XK_KP_End
      case 0xff9f: return KeyPress::Delete;    // XK_KP_Delete
      default: return KeyPress::None;
    }
  }

  /** XLookupString returns UTF-8 in a modern locale and Latin-1 in the C
   *  locale, and a plugin has no say in which one the host set. Decoding as
   *  UTF-8 and falling back to the single byte covers both: a valid multi-byte
   *  sequence cannot occur by accident in Latin-1 text. */
  static uint32_t firstCodePoint(const char* buffer, int length) {
    const unsigned char c = (unsigned char) buffer[0];
    if (c < 0x80) return c;
    int extra = 0;
    uint32_t cp = 0;
    if (c >= 0xf0) { cp = c & 0x07u; extra = 3; }
    else if (c >= 0xe0) { cp = c & 0x0fu; extra = 2; }
    else if (c >= 0xc0) { cp = c & 0x1fu; extra = 1; }
    else return c; // a continuation byte on its own: Latin-1
    if (length <= extra) return c;
    for (int i = 0; i < extra; ++i) {
      const unsigned char cont = (unsigned char) buffer[i + 1];
      if ((cont & 0xc0u) != 0x80u) return c; // not UTF-8 after all
      cp = (cp << 6) | (cont & 0x3fu);
    }
    return cp;
  }

  /**
   * One step of the XDND handshake.
   *
   * Enter says a drag has arrived and lists what it offers. Position asks, over
   * and over as the pointer moves, "will you take it HERE" -- and every one
   * must be answered with a Status or the source stalls. Drop says the user let
   * go. Leave says they went elsewhere.
   *
   * The names are not in any of these. They are fetched on the first Position
   * and that Status waits for them, because a target asked about files it
   * cannot see says no if it is looking for a .wav, and a source told no never
   * sends the Drop.
   */
  void handleXdnd(const ::XClientMessageEvent& msg) {
    if (msg.message_type == xdnd_.enter) {
      endDrag(); // one whose end never came
      dragSource_ = (::Window) msg.data.l[0];
      std::vector<::Atom> types;
      for (int i = 2; i <= 4; ++i) types.push_back((::Atom) msg.data.l[i]);
      // Bit 0 of data.l[1] says there are more than three, all of them in a
      // property of the source's.
      if ((msg.data.l[1] & 1) != 0) readDragTypes(&types);
      const auto offered = [&](::Atom type) {
        return type && std::find(types.begin(), types.end(), type) != types.end();
      };
      dragHasUriList_ = offered(xdnd_.uriList);
      for (const ::Atom type : {xdnd_.utf8String, xdnd_.plainTextUtf8, xdnd_.plainText})
        if (!dragTextType_ && offered(type)) dragTextType_ = type;
      watchSource(StructureNotifyMask); // to hear of it dying mid-drag
      return;
    }

    // Everything else belongs to a drag that has begun, and to its source.
    if (!dragSource_ || (::Window) msg.data.l[0] != dragSource_) return;

    if (msg.message_type == xdnd_.position) {
      // Coordinates are ROOT-relative and the window is somewhere inside the
      // host's, so they have to be translated. Using them unconverted lights
      // the wrong component, or none.
      int originX = 0, originY = 0;
      desktopOrigin(&originX, &originY);
      const int rootX = (int) ((unsigned long) msg.data.l[2] >> 16);
      const int rootY = (int) ((unsigned long) msg.data.l[2] & 0xffff);
      dragPoint_ = pointOf(rootX - originX, rootY - originY);

      if (!dragIsReadable() || dragList_ == DragList::Here) answerHover();
      else if (dragList_ == DragList::NotAsked) askForDragged((::Time) msg.data.l[3]);
      return; // or asked already, and answered when it arrives
    }

    if (msg.message_type == xdnd_.leave) {
      endDrag();
      return;
    }

    if (msg.message_type == xdnd_.drop) {
      if (!dragIsReadable() || dragList_ == DragList::Here) {
        deliverDrop();
        return;
      }
      dropWaiting_ = true;
      if (dragList_ == DragList::NotAsked) askForDragged((::Time) msg.data.l[2]);
    }
  }

  bool dragIsReadable() const { return dragHasUriList_ || dragTextType_ != 0; }

  /** All the types of a source that has more than it could say in Enter. */
  void readDragTypes(std::vector<::Atom>* types) {
    const x11::XlibApi& x = x11::xlib();
    ::Atom type = 0;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char* data = nullptr;
    const x11::ErrorTrap trap(display_);
    if (x.XGetWindowProperty(display_, dragSource_, xdnd_.typeList, 0, 1024, 0, 4 /*XA_ATOM*/, &type, &format, &count,
                             &remaining, &data) == 0 &&
        data && format == 32 && count > 0) {
      const ::Atom* all = (const ::Atom*) data;
      types->assign(all, all + count);
    } else {
      types->push_back(xdnd_.uriList); // asked for, and refused if it is not so
    }
    if (data) x.XFree(data);
  }

  /** Asks the source for the names, or for the text of a drag that has none.
   *  They arrive later, as a SelectionNotify: XDND puts the payload in a
   *  selection rather than in a message, because a list of paths does not fit
   *  in twenty bytes. */
  void askForDragged(::Time when) {
    const x11::XlibApi& x = x11::xlib();
    dragList_ = DragList::Asked;
    dragAskedAt_ = when;
    x.XConvertSelection(display_, xdnd_.selection, dragHasUriList_ ? xdnd_.uriList : dragTextType_, xdnd_.property,
                        window_, when);
    x.XFlush(display_);
  }

  void answerHover() {
    const std::shared_ptr<WindowSession> session = session_;
    if (!session) return;
    const std::vector<std::string> files = dragFiles_;
    const std::string text = dragText_;
    const std::shared_ptr<TextDragDispatcher> drop = textDrop_;
    const bool accept = !files.empty() ? session->router.fileDragMove(files, dragPoint_)
                                       : !text.empty() && drop && drop->dragMove(text, dragPoint_);
    if (!session->open) return;
    renderIfDirty();

    ::XEvent reply{};
    reply.type = ClientMessage;
    reply.xclient.display = display_;
    reply.xclient.window = dragSource_;
    reply.xclient.message_type = xdnd_.status;
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = (long) window_;
    reply.xclient.data.l[1] = accept ? 1 : 0;
    // A zero rectangle means "ask me again on every move", which is what a
    // component tree needs: the target changes as the pointer crosses from
    // one component to the next, and a source told otherwise stops asking.
    reply.xclient.data.l[2] = 0;
    reply.xclient.data.l[3] = 0;
    reply.xclient.data.l[4] = accept ? (long) xdnd_.actionCopy : 0;
    const x11::ErrorTrap trap(display_);
    x11::xlib().XSendEvent(display_, dragSource_, 0, 0, &reply);
  }

  /** external_drag.h's way in, from the press or the drag being handled. */
  static bool dragOutOf(void* window, const std::vector<std::string>& files, const std::string& text,
                        std::function<void(bool)> finished) {
    return ((NativeWindowX11*) window)->startDragOut(files, text, std::move(finished));
  }

  bool startDragOut(const std::vector<std::string>& files, const std::string& text,
                    std::function<void(bool)> finished) {
    const std::shared_ptr<WindowSession> session = session_;
    if (!isOpen() || !session || dragOut_) return false; // or the last one is still being read
    X11DragSource::Payload payload;
    if (!files.empty()) payload.push_back({xdnd_.uriList, detail::uriListFromFilePaths(files)});
    else payload = {{xdnd_.utf8String, text}, {xdnd_.plainTextUtf8, text}, {xdnd_.plainText, text}};
    std::unique_ptr<X11DragSource> source(new X11DragSource(display_, window_, xdnd_, std::move(payload)));
    if (!source->begin(dragOutTime_)) return false;
    dragOut_ = std::move(source);
    dragOutFinished_ = std::move(finished);
    // From here the pointer is the drag's, and the component would wait for
    // the button to come up. One inside the window is over, and not dropped.
    session->router.cancelDrag();
    session->router.mouseUp({-1.0f, -1.0f}, false, false, false);
    return true;
  }

  void finishDragOut() {
    const bool taken = dragOut_->wasTaken();
    const std::function<void(bool)> finished = std::move(dragOutFinished_);
    dragOut_.reset();
    dragOutFinished_ = nullptr;
    const std::shared_ptr<WindowSession> session = session_;
    if (finished) finished(taken);
    if (session) settled(this, session);
  }

  void watchSource(long events) {
    if (!dragSource_ || dragSource_ == window_) return; // our own mask is not to be replaced
    const x11::ErrorTrap trap(display_);
    x11::xlib().XSelectInput(display_, dragSource_, events);
  }

  /** Forgets the drag, however it ended. */
  void endDrag() {
    if (!dragSource_) return;
    watchSource(0);
    forgetDrag();
    const std::shared_ptr<WindowSession> session = session_;
    if (!session) return;
    const std::shared_ptr<TextDragDispatcher> drop = textDrop_;
    session->router.fileDragExit();
    if (session->open && drop) drop->dragExit();
    settled(this, session);
  }

  void forgetDrag() {
    dragSource_ = 0;
    dragHasUriList_ = dropWaiting_ = false;
    dragList_ = DragList::NotAsked;
    dragFiles_.clear();
    dragText_.clear();
    dragTextType_ = 0;
  }

  static Bool isClipboardReply(::Display*, ::XEvent* event, ::XPointer self) {
    return event->type == SelectionNotify &&
           event->xselection.selection == ((NativeWindowX11*) self)->xdnd_.clipboard;
  }

  enum class Piece { None, Text, More };

  /** What is on the clipboard's property, added to `out`, and the property
   *  deleted -- which is how its owner knows that it was read. More when it is
   *  only word that there is a great deal, to come in pieces. */
  Piece readClipboardPiece(std::string* out) {
    const x11::XlibApi& x = x11::xlib();
    long at = 0; // in longs, whatever the format
    for (;;) {
      ::Atom type = 0;
      int format = 0;
      unsigned long count = 0, remaining = 0;
      unsigned char* data = nullptr;
      if (x.XGetWindowProperty(display_, window_, xdnd_.clipboardProperty, at, 65536, 1 /*delete*/,
                               0 /*any*/, &type, &format, &count, &remaining, &data) != 0)
        return Piece::None;
      if (data && format == 8) out->append((const char*) data, (size_t) count);
      if (data) x.XFree(data);
      if (type == 0) return Piece::None;
      if (type == xdnd_.incremental) return Piece::More;
      if (format != 8 || remaining == 0) return Piece::Text; // deleted only once all of it is read
      at += 65536;
    }
  }

  /** The answer, all of it: an owner with a great deal of text puts down a
   *  piece each time the last has been taken, and an empty one at the end. One
   *  that stops half way has given nothing. */
  void readClipboardReply(std::string* out) {
    constexpr size_t kMost = 64u << 20;
    Piece piece = readClipboardPiece(out);
    if (piece == Piece::More) {
      out->clear();
      x11::xlib().XFlush(display_);
      bool whole = false;
      for (int waited = 0; waited < 200 && out->size() < kMost;) {
        const size_t before = out->size();
        piece = readClipboardPiece(out);
        if (piece == Piece::None) {
          usleep(1000);
          ++waited;
          continue;
        }
        whole = out->size() == before;
        if (whole) break;
        waited = 0;
      }
      if (!whole) out->clear();
    }
    while (!out->empty() && out->back() == '\0') out->pop_back(); // some count the terminator in
    *out = pathio::wellFormedUtf8(*out);
  }

  /** The names have come, or the text, or word that there is none. */
  void draggedArrived(bool any) {
    if (dragList_ != DragList::Asked) return; // for a drag that has since left
    dragList_ = DragList::Here;
    dragFiles_.clear();

    const x11::XlibApi& x = x11::xlib();
    ::Atom type = 0;
    int format = 0;
    unsigned long count = 0, remaining = 0;
    unsigned char* data = nullptr;
    // 262144 longs is a megabyte, more than any real drop and small enough to
    // ask for in one go. What is not of bytes is a source's word that it would
    // rather send it in pieces.
    if (any &&
        x.XGetWindowProperty(display_, window_, xdnd_.property, 0, 262144, 1 /*delete*/, 0 /*any*/,
                             &type, &format, &count, &remaining, &data) == 0 &&
        data) {
      if (format == 8 && dragHasUriList_) {
        dragFiles_ = parseUriList((const char*) data, (size_t) count);
      } else if (format == 8 && remaining == 0) {
        while (count > 0 && data[count - 1] == 0) --count; // some count the terminator in
        dragText_ = pathio::wellFormedUtf8(std::string((const char*) data, (size_t) count));
      }
      x.XFree(data);
    }
    // A list with no file of ours in it, a link for one, is taken as its text.
    if (dragHasUriList_ && dragFiles_.empty() && dragTextType_) {
      dragHasUriList_ = false;
      askForDragged(dragAskedAt_);
      return;
    }

    if (dropWaiting_) deliverDrop();
    else answerHover();
  }

  void deliverDrop() {
    const std::vector<std::string> files = std::move(dragFiles_);
    const std::string text = std::move(dragText_);
    const std::shared_ptr<TextDragDispatcher> drop = textDrop_;
    bool accepted = false;
    const std::shared_ptr<WindowSession> session = session_;
    if (!files.empty() && session) {
      const Point at = dragPoint_;
      session->router.fileDragMove(files, at); // so a drop that never hovered is still entered
      accepted = session->router.filesDropped(files, at);
      if (!session->open) return;
    } else if (!text.empty() && session && drop) {
      accepted = drop->drop(text, dragPoint_);
      if (!session->open) return;
    }
    sendFinished(accepted);
    endDrag();
  }

  /** The source is BLOCKED until this arrives. A peer that dropped the reply
   *  leaves the file manager showing a drag that never finishes. */
  void sendFinished(bool accepted) {
    if (!dragSource_ || !isOpen()) return;
    ::XEvent reply{};
    reply.type = ClientMessage;
    reply.xclient.display = display_;
    reply.xclient.window = dragSource_;
    reply.xclient.message_type = xdnd_.finished;
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = (long) window_;
    reply.xclient.data.l[1] = accepted ? 1 : 0;
    reply.xclient.data.l[2] = accepted ? (long) xdnd_.actionCopy : 0;
    const x11::ErrorTrap trap(display_);
    x11::xlib().XSendEvent(display_, dragSource_, 0, 0, &reply);
  }

  /** The files in a drag: see uri_list.h. */
  static std::vector<std::string> parseUriList(const char* data, size_t length) {
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) != 0) host[0] = 0;
    return detail::filePathsFromUriList(data, length, host);
  }

public:
  /** The URI parser, for the test that drives it.
   *
   *  Public rather than reached through a friend declaration, because it is a
   *  pure function of a string: nothing about it needs a window, a display or
   *  an instance, and hiding a pure function behind a friend is a way of making
   *  it harder to check than it is to write. */
  static std::vector<std::string> parseUriListForTest(const char* data, size_t length) {
    return parseUriList(data, length);
  }

private:
  /**
   * Tell the server what the pointer should look like over this window.
   *
   * Only when it CHANGES. XDefineCursor is a round trip to the server, and
   * making one on every motion event -- which arrive as fast as the pointer
   * moves -- would put a request on the wire for every pixel of a drag.
   *
   * The cursors are created once each and cached, because XCreateFontCursor is
   * another round trip and there are seven of them.
   */
  void applyCursor() {
    if (!router_ || !isOpen()) return;
    const MouseCursor wanted = router_->cursorForPointer();
    if (wanted == currentCursor_) return;
    currentCursor_ = wanted;

    const x11::XlibApi& x = x11::xlib();
    if (!x.XCreateFontCursor || !x.XDefineCursor) return;
    const x11::ErrorTrap trap(display_);
    // From the standard X cursor font, which every server has and which the
    // user's theme restyles. A plugin drawing its own would be the one thing on
    // the desktop that looked wrong.
    unsigned int shape = 68; // XC_left_ptr
    switch (wanted) {
      case MouseCursor::Pointing: shape = 60; break;        // XC_hand2
      case MouseCursor::DragVertical: shape = 116; break;   // XC_sb_v_double_arrow
      case MouseCursor::DragHorizontal: shape = 108; break; // XC_sb_h_double_arrow
      case MouseCursor::ResizeCorner: shape = 14; break;    // XC_bottom_right_corner
      case MouseCursor::ResizeLeftRight: shape = 108; break; // XC_sb_h_double_arrow
      case MouseCursor::ResizeUpDown: shape = 116; break;    // XC_sb_v_double_arrow
      case MouseCursor::Text: shape = 152; break;           // XC_xterm
      case MouseCursor::Wait: shape = 150; break;           // XC_watch
      default: break;
    }
    const Cursor cursor = x.XCreateFontCursor(display_, shape);
    if (!cursor) return;
    x.XDefineCursor(display_, window_, cursor);
    // Freed straight away: XDefineCursor takes its own reference, so the
    // window keeps it and this handle is ours to drop. Holding all seven would
    // leak one per window per shape across a session.
    if (x.XFreeCursor) x.XFreeCursor(display_, cursor);
    x.XFlush(display_);
  }

  /**
   * A pointer position from the server, in the tree's own units.
   *
   * X reports DEVICE pixels, always. At 200% an unconverted position is twice
   * the coordinate the control was drawn at, so every click lands on whatever
   * is a screenful down and to the right -- which does not read as a coordinate
   * bug, it reads as "the plugin ignores my mouse".
   */
  Point pointOf(int x, int y) const { return backing_.toLogical(x, y); }

  /**
   * The character a keysym stands for, for a MODIFIER combination.
   *
   * X keysyms for ASCII are the ASCII values, so this is mostly a range check.
   * Lowercased for letters, so a shortcut table compares one character and
   * reads shiftDown separately -- the same rule the Win32 peer follows, so a
   * table written once behaves the same on both.
   */
  static uint32_t characterForKeysym(unsigned long keysym) {
    // The keypad's digits and signs are keys of their own, in ASCII's order.
    if ((keysym >= 0xffaa && keysym <= 0xffb9) || keysym == 0xffbd) keysym -= 0xff80;
    if (keysym < 0x20 || keysym > 0x7e) return 0;
    if (keysym >= 'A' && keysym <= 'Z') return (uint32_t) (keysym - 'A' + 'a');
    return (uint32_t) keysym;
  }

  /**
   * The same, on a keyboard whose letters are not ours: Ctrl and the key that
   * says C on an American keyboard is Copy in Russia and in Greece too.
   *
   * With an English layout beside that one, Xlib has answered from it already.
   * Without, it is where the key is. Those numbers are the kernel's plus eight, on
   * every server with a keyboard of its own.
   */
  static uint32_t characterForShortcut(unsigned keycode, unsigned long keysym) {
    if (const uint32_t own = characterForKeysym(keysym)) return own;
    if (keysym < 0x100 || (keysym >= 0xfd00 && keysym <= 0xffff)) return 0; // Latin, or no letter at all
    static const struct { unsigned first; const char* keys; } rows[] = {
        {24, "qwertyuiop"}, {38, "asdfghjkl"}, {52, "zxcvbnm"}};
    for (const auto& row : rows)
      if (keycode >= row.first && keycode < row.first + std::strlen(row.keys))
        return (uint32_t) (unsigned char) row.keys[keycode - row.first];
    return 0;
  }
  static bool shiftHeld(unsigned state) { return (state & ShiftMask) != 0; }
  static bool ctrlHeld(unsigned state) { return (state & ControlMask) != 0; }
  static bool altHeld(unsigned state) { return (state & Mod1Mask) != 0; }

  /**
   * Have the mouse, for a menu.
   *
   * An ACTIVE grab, so a press outside the window still arrives here. That is
   * the whole mechanism: without it the click goes to whatever is behind, the
   * menu stays open, and two things respond to one gesture. A tooltip has none:
   * it would stop the user reaching the very control it is describing.
   *
   * owner_events false: report every event to this window in ITS coordinates,
   * which for a click outside are negative or past the edge -- exactly what
   * tells the menu it was dismissed.
   *
   * Asked for until it is given. A button that is down is a grab of its own, by
   * the window under it, and there is only ever one: a menu that opens on a
   * right click is refused this until the button comes up.
   */
  void takeMouse() {
    if (!isPopup_ || !grabsMouse_ || hasMouse_ || !isOpen()) return;
    const x11::ErrorTrap trap(display_);
    hasMouse_ = x11::xlib().XGrabPointer(
                    display_, window_, 0, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                    GrabModeAsync, GrabModeAsync, 0, 0, CurrentTime) == GrabSuccess;
  }

  /** Read whatever has arrived. False when there is no window to go on with:
   *  there was none, or one of them closed it. */
  bool readEvents(const std::shared_ptr<WindowSession>& session) {
    // Read even when the window is gone, by the host's hand: an unread socket
    // stays ready, and a host watching one would call back as fast as it could.
    if (!display_ || !session) return false;
    takeMouse();
    if (dragOut_) {
      dragOut_->tick();
      if (dragOut_->isOver()) finishDragOut();
      if (!session->open) return false;
    }
    const x11::XlibApi& x = x11::xlib();
    ::XEvent event;
    while (x.XPending(display_) > 0) {
      x.XNextEvent(display_, &event);
      if (x11::overtaken(display_, event)) continue;
      handleEvent(event);
      if (!session->open) return false; // whatever it was closed the window
    }
    return isOpen();
  }

  void afterEvents(const std::shared_ptr<WindowSession>& session) {
    // X11 has no display link: VBlankAttachments here run from a timer at the
    // monitor's rate, checked on every pump (vblank.h says what that costs).
    VBlankAttachment::pumpTimerFallback();
    if (!session->open) return;
    settled(this, session);
    syncInputMethod();
  }

  static void settled(NativeWindowX11* self, const std::shared_ptr<WindowSession>& session) {
    if (session->open) self->renderIfDirty();
    if (session->open) self->syncKeyboardFocus();
  }

  /**
   * Have the keyboard while a text field is typed into, and only then.
   *
   * A window inside a host's is not given it by a click: the desktop gives it to
   * whole programs, and every key goes to the host. A click in a text field
   * brought a caret and no letters. Taken for more than that it would be the
   * host's shortcuts that stopped, so it goes back when the caret does.
   *
   * Taken once, and not again behind the back of a user who has gone to the
   * host with the caret still here -- until they press in this window, which is
   * `pressed`: a field clicked a second time had its caret and no letters.
   */
  void syncKeyboardFocus(bool pressed = false) {
    if (!isOpen() || isPopup_ || !router_) return;
    const TextInputTarget* target = focusedTextInputTarget(router_);
    if (!target || target->isInputReadOnly()) {
      giveKeyboardBack();
      return;
    }
    if (tookKeyboard_ && !pressed) return;
    const x11::XlibApi& x = x11::xlib();
    ::Window had = 0;
    int revert = 0;
    const x11::ErrorTrap trap(display_); // not on screen yet is an error here
    x.XGetInputFocus(display_, &had, &revert);
    if (had == window_) return; // still here, or a window of our own, which the desktop gave it to
    keyboardFrom_ = had;
    tookKeyboard_ = true;
    x.XSetInputFocus(display_, window_, RevertToParent, CurrentTime);
  }

  void giveKeyboardBack() {
    if (!tookKeyboard_) return;
    tookKeyboard_ = false;
    const ::Window to = keyboardFrom_;
    keyboardFrom_ = 0;
    if (!isOpen()) return;
    const x11::XlibApi& x = x11::xlib();
    const x11::ErrorTrap trap(display_);
    ::Window has = 0;
    int revert = 0;
    x.XGetInputFocus(display_, &has, &revert);
    if (has == window_) x.XSetInputFocus(display_, to ? to : PointerRoot, RevertToParent, CurrentTime);
  }

  /** A press beside a menu that has the mouse, which either button closes. */
  bool outsideMenu(const ::XButtonEvent& press) const {
    if (!isPopup_ || !grabsMouse_) return false;
    const Rect bounds = content_ ? content_->bounds() : Rect();
    return !bounds.contains(pointOf(press.x, press.y));
  }

  void handleEvent(const ::XEvent& event) {
    // The input method sees EVERY event first -- its own protocol messages
    // arrive on this connection too -- and an event it filters is its own.
    if (ic_ && filterForInputMethod(event)) return;
    // Held until this event is dealt with: see WindowSession.
    const std::shared_ptr<WindowSession> session = session_;
    if (!session) return;
    MouseRouter& router = session->router;
    if (dragOut_ && dragOut_->handle(event)) {
      if (dragOut_->isOver()) finishDragOut();
      return;
    }
    switch (event.type) {
      case Expose:
        // Only on the LAST of a burst: the server sends one per exposed
        // rectangle, and blitting the whole window for each is the same picture
        // drawn five times.
        if (event.xexpose.count == 0)
          blit(backing_.bitmap().bounds());
        return;

      case DestroyNotify:
        // The drag's source, which is watched for this: nobody is left to say
        // that it left.
        if (dragSource_ && event.xdestroywindow.window == dragSource_) endDrag();
        // Ours goes when the host destroys the window it is in before telling
        // us to close. From here isOpen() is false and everything that draws or
        // resizes does nothing; close() tidies up the rest.
        else if (event.xdestroywindow.window == window_) {
          // Said now, while it still has its id: the next window the server
          // makes can have the same one.
          detail::peerClosing(handle());
          window_ = 0;
          forgetDrag();
        }
        return;

      case ConfigureNotify:
        // Ours only. Watching a drag's source brings its size here too.
        if (event.xconfigure.window != window_) return;
        resized(event.xconfigure.width, event.xconfigure.height);
        return;

      case ButtonPress: {
        pointerOnDesktop_ = Point((float) event.xbutton.x_root, (float) event.xbutton.y_root);
        const ::XButtonEvent& b = event.xbutton;
        lastMouse_ = pointOf(b.x, b.y); // a press may come before any move
        if (b.button == Button4 || b.button == Button5) {
          // X delivers a wheel as a button press. Button4 is up.
          router.mouseWheel(pointOf(b.x, b.y), b.button == Button4 ? 1.0f : -1.0f,
                              shiftHeld(b.state), ctrlHeld(b.state), altHeld(b.state));
          settled(this, session);
          return;
        }
        if (b.button == Button3) {
          // The right button. No grab and no drag state -- see
          // Component::contextMenu for why it is a separate path.
          if (outsideMenu(b)) {
            if (const std::function<void()> dismissed = onDismissedOutside) dismissed();
            return;
          }
          router.mouseDown(pointOf(b.x, b.y), 1, shiftHeld(b.state), ctrlHeld(b.state),
                             altHeld(b.state), /*rightButton=*/true);
          settled(this, session);
          return;
        }
        if (b.button != Button1) return;
        // With the grab held, a press ANYWHERE arrives here in this window's
        // coordinates -- outside means negative or past the edge.
        if (outsideMenu(b)) {
          if (const std::function<void()> dismissed = onDismissedOutside) dismissed();
          return;
        }
        // X has no double-click: the server reports two presses and every
        // toolkit decides for itself. 400 ms and 4 pixels are what GTK and Qt
        // both use, and a knob that would not reset to its default on a double
        // click is a control users quietly stop trusting.
        // Counted on past two: a third is a whole line.
        const bool isAgain = lastClickTime_ != 0 && b.time > lastClickTime_ &&
                             (b.time - lastClickTime_) <= 400 &&
                             std::abs(b.x - lastClickX_) <= 4 && std::abs(b.y - lastClickY_) <= 4;
        clicks_ = isAgain ? clicks_ + 1 : 1;
        lastClickTime_ = b.time;
        lastClickX_ = b.x;
        lastClickY_ = b.y;
        dragOutTime_ = b.time;
        const detail::ScopedX11Mouse handling({this, &NativeWindowX11::dragOutOf});
        // No explicit grab. X gives the pressed window an implicit passive
        // grab until the button is released, so a drag that leaves the window
        // still arrives -- which is exactly what SetCapture buys on Windows.
        router.mouseDown(pointOf(b.x, b.y), clicks_, shiftHeld(b.state),
                           ctrlHeld(b.state), altHeld(b.state));
        if (session->open) syncKeyboardFocus(/*pressed=*/true);
        settled(this, session);
        return;
      }

      case ButtonRelease: {
        const ::XButtonEvent& b = event.xbutton;
        if (b.button != Button1) return;
        router.mouseUp(pointOf(b.x, b.y), shiftHeld(b.state), ctrlHeld(b.state),
                         altHeld(b.state));
        settled(this, session);
        return;
      }

      case MotionNotify: {
        const ::XMotionEvent& m = event.xmotion;
        pointerOnDesktop_ = Point((float) m.x_root, (float) m.y_root);
        lastMouse_ = pointOf(m.x, m.y);
        dragOutTime_ = m.time;
        const detail::ScopedX11Mouse handling(
            (m.state & Button1Mask) != 0 ? detail::X11Mouse{this, &NativeWindowX11::dragOutOf} : detail::X11Mouse());
        router.mouseMove(pointOf(m.x, m.y), shiftHeld(m.state), ctrlHeld(m.state),
                           altHeld(m.state));
        if (session->open) applyCursor();
        settled(this, session);
        return;
      }

      // ── Keyboard ───────────────────────────────────────────────────────
      //
      // XLookupString gives BOTH halves at once: the keysym, which names the
      // key regardless of layout, and the bytes it produced, which is what the
      // layout actually made of it. Windows needs two messages for the same
      // information and macOS needs two properties of one event; X is the tidy
      // one here.
      case x11::kKeyPressEvent: {
        ::XKeyEvent copy = event.xkey; // XLookupString takes a non-const pointer
        char buffer[32] = {0};
        ::KeySym keysym = 0;
        int n = 0;
        if (ic_) {
          // Through the input context: the text is whatever the input method
          // made of the key -- a whole committed word, sometimes -- and is
          // UTF-8 whatever the locale.
          std::string text;
          if (!lookupWithInputMethod(copy, &keysym, &text)) return;
          if (deliverCommittedText(text, copy.state)) return;
          n = (int) (std::min)(text.size(), sizeof(buffer) - 1);
          std::memcpy(buffer, text.data(), (size_t) n);
        } else {
          n = x11::xlib().XLookupString(&copy, buffer, (int) sizeof(buffer) - 1, &keysym, nullptr);
        }
        KeyPress key;
        key.keyCode = namedKey(keysym);
        key.shiftDown = shiftHeld(copy.state);
        key.ctrlDown = ctrlHeld(copy.state);
        key.altDown = altHeld(copy.state);
        if (dragOut_ && dragOut_->isCarried() && key.keyCode == KeyPress::Escape) {
          dragOut_->cancel();
          finishDragOut();
          return;
        }
        // Only when it is NOT a named key. Return produces "\r" and Backspace
        // produces "\b" here, and letting those through as characters would
        // type a control code into a field that already handled the key.
        if (key.keyCode == KeyPress::None) {
          if (key.ctrlDown || key.altDown) {
            // ── A modifier combination ──
            //
            // XLookupString applies Ctrl, so Ctrl+A comes back as 0x01 rather
            // than 'a' -- exactly as WM_CHAR does on Windows, and with exactly
            // the same consequence: every shortcut dead, because TextEditor
            // compares against 'a' and nothing ever delivered it.
            //
            // The KEYSYM is the right source here. Ctrl does not change it, so
            // it still names the key the user pressed with their layout
            // applied, which taking the raw keycode would throw away.
            key.character = characterForShortcut(copy.keycode, keysym);
          } else if (n > 0) {
            // No modifier: the TEXT is the only correct source. It has seen
            // dead keys, compose sequences and the input method, none of which
            // a keysym knows about.
            key.character = firstCodePoint(buffer, n);
          }
        }
        if (key.keyCode != KeyPress::None || key.character != 0) {
          const ::XKeyEvent* outer = x11::currentKeyEvent();
          x11::currentKeyEvent() = &event.xkey;
          router.keyPressed(key);
          x11::currentKeyEvent() = outer;
          settled(this, session);
        }
        return;
      }

      // The window gained or lost the keyboard. NotifyPointer is the server
      // telling the window under the pointer about somebody ELSE's focus,
      // and is not this window's.
      case FocusIn:
      case FocusOut:
        if (event.xfocus.detail != NotifyPointer) {
          xFocused_ = event.type == FocusIn;
          syncInputMethod();
        }
        return;

      case ClientMessage:
        handleXdnd(event.xclient);
        return;

      // Somebody wants what we copied. Answering is the whole obligation of
      // owning a selection; a window that ignores this is one whose clipboard
      // silently does nothing in every other application.
      case SelectionRequest: {
        const ::XSelectionRequestEvent& request = event.xselectionrequest;
        const x11::XlibApi& x = x11::xlib();
        ::XEvent reply{};
        reply.type = SelectionNotify;
        reply.xselection.display = display_;
        reply.xselection.requestor = request.requestor;
        reply.xselection.selection = request.selection;
        reply.xselection.target = request.target;
        reply.xselection.time = request.time;
        reply.xselection.property = 0; // refused, unless the branches below say otherwise

        const x11::ErrorTrap trap(display_); // whoever asked may have quit since

        // The clipboard's, that is: a drag's is served by the drag, and is
        // refused once there is none.
        if (request.selection != xdnd_.clipboard) {
        } else if (request.target == xdnd_.targets) {
          // "What formats do you have?" -- answered with a list of atoms.
          const ::Atom offered[2] = {xdnd_.targets, xdnd_.utf8String};
          x.XChangeProperty(display_, request.requestor, request.property, 4 /*XA_ATOM*/, 32,
                            0 /*PropModeReplace*/, (const unsigned char*) offered, 2);
          reply.xselection.property = request.property;
        } else if (request.target == xdnd_.utf8String && !clipboardText_.empty()) {
          x.XChangeProperty(display_, request.requestor, request.property, xdnd_.utf8String, 8,
                            0 /*PropModeReplace*/,
                            (const unsigned char*) clipboardText_.data(),
                            (int) clipboardText_.size());
          reply.xselection.property = request.property;
        }
        x.XSendEvent(display_, request.requestor, 0, 0, &reply);
        return;
      }

      case SelectionNotify:
        // The names in a drag, told by which SELECTION the reply is about. Not
        // by the property, which is empty when the answer is no. One about the
        // clipboard is an answer nobody waited for any longer.
        if (event.xselection.selection == xdnd_.selection)
          draggedArrived(event.xselection.property != 0);
        return;

      case LeaveNotify:
        // Not while a button is down: X sends a Leave when the implicit grab
        // starts, and taking it at face value ends the hover on every press.
        if ((event.xcrossing.state & Button1Mask) == 0) {
          router.mouseExitWindow();
          settled(this, session);
        }
        return;

      default:
        return;
    }
  }

  // ── The input method ─────────────────────────────────────────────────────

  /** Said once per process on stderr, and always in inputMethodStatus(). */
  void reportInputMethod(const std::string& status, bool failure) {
    imeStatus_ = status;
    static bool said = false;
    if (failure && !said) {
      said = true;
      std::fprintf(stderr, "[sonore] X11 input method: %s\n", status.c_str());
    }
  }

  static std::string localeDescription() {
    const char* ctype = std::setlocale(LC_CTYPE, nullptr);
    const char* codeset = nl_langinfo(CODESET);
    const char* modifiers = std::getenv("XMODIFIERS");
    std::string out = "locale ";
    out += ctype ? ctype : "(none)";
    out += " (";
    out += codeset ? codeset : "?";
    out += "), XMODIFIERS=";
    out += modifiers ? modifiers : "(unset)";
    return out;
  }

  static bool localeIsUtf8() {
    const char* codeset = nl_langinfo(CODESET);
    if (!codeset) return false;
    std::string c;
    for (const char* p = codeset; *p; ++p)
      if (*p != '-' && *p != '_') c.push_back((char) std::tolower((unsigned char) *p));
    return c == "utf8";
  }

  static const char* styleName(::XIMStyle style) {
    if (style & XIMPreeditCallbacks) return "on-the-spot (XIMPreeditCallbacks): the field draws the composition";
    if (style & XIMPreeditPosition) return "over-the-spot (XIMPreeditPosition): the input method draws it at the caret";
    if (style & XIMPreeditNothing) return "root-window (XIMPreeditNothing): the input method draws it in its own window";
    return "no preedit (XIMPreeditNone)";
  }

  /**
   * Open the input method and an input context, the first time a text field
   * has the focus. Every way this can fail is reported, and every one leaves
   * the peer typing as it did without an input method.
   */
  void openInputMethod() {
    imTried_ = true;
    const x11::XlibApi& x = x11::xlib();
    if (const char* off = std::getenv("SONORE_X11_NO_IME"))
      if (*off && !(off[0] == '0' && off[1] == 0)) {
        reportInputMethod("turned off by SONORE_X11_NO_IME", false);
        return;
      }
    if (!x.hasInputMethods()) {
      reportInputMethod("this libX11 lacks the XIM entry points; typing without an input method", true);
      return;
    }
    if (x.XSupportsLocale && !x.XSupportsLocale()) {
      reportInputMethod("Xlib does not support " + localeDescription() +
                            "; typing without an input method",
                        true);
      return;
    }
    // "" reads XMODIFIERS, which is how @im=ibus or @im=fcitx names the
    // server. Process-wide in Xlib, as GTK and Qt also set it.
    if (x.XSetLocaleModifiers) x.XSetLocaleModifiers("");
    im_ = x.XOpenIM(display_, nullptr, nullptr, nullptr);
    if (!im_) {
      std::string status = "XOpenIM found no input method for " + localeDescription();
      // Told when one starts: the user may log in before their input method
      // daemon is up, and an editor opened in that second should not be
      // without one for its whole life.
      if (x.XRegisterIMInstantiateCallback &&
          x.XRegisterIMInstantiateCallback(display_, nullptr, nullptr, nullptr, &imInstantiated,
                                           (::XPointer) this)) {
        imWaiting_ = true;
        status += "; waiting for one to start";
      }
      reportInputMethod(status, true);
      return;
    }
    // The server can die (or restart) under us. Xlib then calls this, and
    // the XIM and every XIC on it are gone -- not to be closed or destroyed.
    destroyCallback_.client_data = (::XPointer) this;
    destroyCallback_.callback = &imDestroyed;
    if (x.XSetIMValues) x.XSetIMValues(im_, XNDestroyCallback, &destroyCallback_, (void*) nullptr);

    ::XIMStyles* styles = nullptr;
    if (x.XGetIMValues(im_, XNQueryInputStyle, &styles, (void*) nullptr) != nullptr || !styles) {
      x.XCloseIM(im_);
      im_ = nullptr;
      reportInputMethod("the input method lists no input styles (" + localeDescription() + ")", true);
      return;
    }

    // The preference order, by preedit style; any status style the server
    // pairs with it that needs nothing from us (Nothing, None) will do.
    std::vector<::XIMStyle> order;
    if (const char* forced = std::getenv("SONORE_XIM_STYLE")) {
      if (std::strcmp(forced, "callbacks") == 0) order.push_back(XIMPreeditCallbacks);
      else if (std::strcmp(forced, "position") == 0) order.push_back(XIMPreeditPosition);
      else if (std::strcmp(forced, "nothing") == 0) order.push_back(XIMPreeditNothing);
    }
    const bool utf8 = localeIsUtf8();
    for (::XIMStyle s : {utf8 ? (::XIMStyle) XIMPreeditCallbacks : (::XIMStyle) XIMPreeditPosition,
                         utf8 ? (::XIMStyle) XIMPreeditPosition : (::XIMStyle) XIMPreeditCallbacks,
                         (::XIMStyle) XIMPreeditNothing, (::XIMStyle) XIMPreeditNone})
      order.push_back(s);

    std::string refused;
    for (::XIMStyle preedit : order) {
      for (unsigned short i = 0; i < styles->count_styles && !ic_; ++i) {
        const ::XIMStyle s = styles->supported_styles[i];
        const ::XIMStyle status = s & 0xff00u;
        if ((s & 0xffu) != preedit || (status != XIMStatusNothing && status != XIMStatusNone)) continue;
        if (!createInputContext(s)) {
          if (!refused.empty()) refused += ", ";
          refused += styleName(s);
        }
      }
      if (ic_) break;
    }
    x.XFree(styles);

    if (!ic_) {
      x.XCloseIM(im_);
      im_ = nullptr;
      reportInputMethod("the input method offered no style this peer can use" +
                            (refused.empty() ? std::string() : " (XCreateIC refused: " + refused + ")") +
                            "; " + localeDescription(),
                        true);
      return;
    }
    // The events the input method needs to see on this window -- usually
    // KeyRelease as well as KeyPress -- added to what the window selects.
    unsigned long filter = 0;
    if (x.XGetICValues(ic_, XNFilterEvents, &filter, (void*) nullptr) != nullptr) filter = 0;
    x.XSelectInput(display_, window_, baseEventMask_ | (long) filter);
    reportInputMethod(std::string("XIM ") + styleName(imStyle_) + "; " + localeDescription() +
                          (!utf8 && (imStyle_ & XIMPreeditCallbacks)
                               ? "; the locale is not UTF-8, so characters outside it are lost from the composition"
                               : ""),
                      !utf8 && (imStyle_ & XIMPreeditCallbacks));
  }

  bool createInputContext(::XIMStyle style) {
    const x11::XlibApi& x = x11::xlib();
    placeSpot();
    ::XVaNestedList preedit = nullptr;
    if (style & XIMPreeditCallbacks) {
      // The callbacks are handed over by ADDRESS and kept by the context, so
      // they live in this object rather than on the stack.
      preeditStart_.client_data = preeditDone_.client_data = (::XPointer) this;
      preeditDraw_.client_data = preeditCaret_.client_data = (::XPointer) this;
      // XIMProc is declared void(XIM, ...); the start callback returns an int
      // (the longest composition wanted) and the rest take the XIC. The XIM
      // specification defines them so, and Xlib calls them so. Cast through
      // void(*)(void), which GCC and clang accept as "any function", because
      // the mismatch is the specification's and not a mistake to warn about.
      preeditStart_.callback = reinterpret_cast<::XIMProc>(reinterpret_cast<void (*)(void)>(&preeditStartProc));
      preeditDone_.callback = reinterpret_cast<::XIMProc>(reinterpret_cast<void (*)(void)>(&preeditDoneProc));
      preeditDraw_.callback = reinterpret_cast<::XIMProc>(reinterpret_cast<void (*)(void)>(&preeditDrawProc));
      preeditCaret_.callback = reinterpret_cast<::XIMProc>(reinterpret_cast<void (*)(void)>(&preeditCaretProc));
      preedit = x.XVaCreateNestedList(0, XNSpotLocation, &spot_, XNPreeditStartCallback, &preeditStart_,
                                      XNPreeditDoneCallback, &preeditDone_, XNPreeditDrawCallback,
                                      &preeditDraw_, XNPreeditCaretCallback, &preeditCaret_,
                                      (void*) nullptr);
    } else if (style & XIMPreeditPosition) {
      preedit = x.XVaCreateNestedList(0, XNSpotLocation, &spot_, (void*) nullptr);
    }
    if (preedit) {
      ic_ = x.XCreateIC(im_, XNInputStyle, style, XNClientWindow, window_, XNFocusWindow, window_,
                        XNPreeditAttributes, preedit, (void*) nullptr);
      x.XFree(preedit);
    } else {
      ic_ = x.XCreateIC(im_, XNInputStyle, style, XNClientWindow, window_, XNFocusWindow, window_,
                        (void*) nullptr);
    }
    if (!ic_) return false;
    imStyle_ = style;
    icFocused_ = false;
    spotSent_ = (style & (XIMPreeditCallbacks | XIMPreeditPosition)) != 0;
    return true;
  }

  void closeInputMethod() {
    const x11::XlibApi& x = x11::xlib();
    if (imWaiting_ && display_ && x.XUnregisterIMInstantiateCallback)
      x.XUnregisterIMInstantiateCallback(display_, nullptr, nullptr, nullptr, &imInstantiated,
                                         (::XPointer) this);
    imWaiting_ = false;
    if (ic_) {
      if (icFocused_) x.XUnsetICFocus(ic_);
      x.XDestroyIC(ic_);
      ic_ = nullptr;
    }
    if (im_) {
      x.XCloseIM(im_);
      im_ = nullptr;
    }
    imTried_ = false;
    icFocused_ = false;
    xFocused_ = false;
    imStyle_ = 0;
    imeTarget_ = nullptr;
    preeditActive_ = false;
    preeditFeedback_.clear();
    spotSent_ = false;
    imeStatus_.clear();
  }

  /** Where the caret is, in device pixels of this window: its bottom-left,
   *  the baseline an over-the-spot composition is drawn on and the corner a
   *  candidate list hangs from. */
  bool caretSpot(::XPoint* out) const {
    Rect caret;
    if (!focusedCaretInRoot(router_, &caret) || !content_) return false;
    const float scale = backing_.scale();
    out->x = (short) std::lround((caret.x + content_->bounds().x) * scale);
    out->y = (short) std::lround((caret.y + caret.h + content_->bounds().y) * scale);
    return true;
  }

  void placeSpot() {
    ::XPoint p{0, 0};
    if (caretSpot(&p)) spot_ = p;
  }

  /** Tell the input method the caret moved -- only when it did: each is a
   *  round trip to the server. */
  void updateSpot() {
    if (!ic_ || !(imStyle_ & (XIMPreeditCallbacks | XIMPreeditPosition))) return;
    ::XPoint p{0, 0};
    if (!caretSpot(&p) || (spotSent_ && p.x == spot_.x && p.y == spot_.y)) return;
    const x11::ErrorTrap trap(display_);
    spot_ = p;
    const x11::XlibApi& x = x11::xlib();
    ::XVaNestedList preedit = x.XVaCreateNestedList(0, XNSpotLocation, &spot_, (void*) nullptr);
    if (!preedit) return;
    if (const char* failed = x.XSetICValues(ic_, XNPreeditAttributes, preedit, (void*) nullptr)) {
      if (!spotRefused_) {
        spotRefused_ = true;
        reportInputMethod(imeStatus_ + "; the input method refused " + failed +
                              ", so its window may not follow the caret",
                          true);
      }
    }
    x.XFree(preedit);
    spotSent_ = true;
  }

  /** Drop whatever the input method is composing. Its answer -- the text it
   *  had -- is not used: the field committed its own copy when it lost the
   *  focus or was clicked. Callbacks it makes meanwhile are ignored. */
  void resetInputContext() {
    const x11::XlibApi& x = x11::xlib();
    preeditActive_ = false;
    preeditFeedback_.clear();
    if (!ic_ || !x.Xutf8ResetIC) return;
    const x11::ErrorTrap trap(display_);
    resettingIc_ = true;
    if (char* left = x.Xutf8ResetIC(ic_)) x.XFree(left);
    resettingIc_ = false;
  }

  /**
   * Keep the input method in step with the editor: opened the first time a
   * text field has the focus, focused while one does and the window has the
   * keyboard, reset when the field changes or stops composing behind its
   * back, and told where the caret is.
   */
  void syncInputMethod() {
    if (!isOpen() || !router_) return;
    const x11::ErrorTrap trap(display_);
    TextInputTarget* target = focusedTextInputTarget(router_);
    const bool typing = target && !target->isInputReadOnly();
    if (typing && !ic_ && !im_ && !imTried_) openInputMethod();
    if (!ic_) {
      imeTarget_ = target;
      return;
    }
    if (target != imeTarget_) {
      if (imeTarget_ || preeditActive_) resetInputContext();
      imeTarget_ = target; // compared, never followed: it may be gone
    } else if (preeditActive_ && (!target || !target->composition().isActive())) {
      // The field committed the composition itself -- a click in it, a key
      // that reached it -- and the input method still thinks it is composing.
      resetInputContext();
    }
    const x11::XlibApi& x = x11::xlib();
    const bool wanted = typing && xFocused_;
    if (wanted != icFocused_) {
      if (wanted) x.XSetICFocus(ic_);
      else x.XUnsetICFocus(ic_);
      icFocused_ = wanted;
    }
    if (typing) updateSpot();
  }

  /** XFilterEvent, with the context focused first when a key arrives: a key
   *  arriving IS the window having the keyboard, whatever FocusIn said. */
  bool filterForInputMethod(const ::XEvent& event) {
    if (event.type == x11::kKeyPressEvent || event.type == x11::kKeyReleaseEvent) {
      xFocused_ = true;
      syncInputMethod();
      if (!ic_) return false;
    }
    ::XEvent copy = event;
    return x11::xlib().XFilterEvent(&copy, 0) != 0;
  }

  /** Xutf8LookupString, growing the buffer when it says it overflowed.
   *  False when the input method made nothing of the key. */
  bool lookupWithInputMethod(::XKeyEvent& key, ::KeySym* keysym, std::string* text) {
    const x11::XlibApi& x = x11::xlib();
    char buffer[64];
    Status status = 0;
    int n = x.Xutf8LookupString(ic_, &key, buffer, (int) sizeof(buffer), keysym, &status);
    if (status == XBufferOverflow && n > 0) {
      std::vector<char> big((size_t) n + 1);
      n = x.Xutf8LookupString(ic_, &key, big.data(), n, keysym, &status);
      if (n > 0) text->assign(big.data(), (size_t) n);
    } else if (n > 0) {
      text->assign(buffer, (size_t) n);
    }
    if (status == XLookupNone) return false;
    if (status == XLookupChars) *keysym = 0; // text only: no key to name
    if (status == XLookupKeySym) text->clear();
    return true;
  }

  /**
   * Committed text that cannot go through the one-character KeyPress path:
   * more than one character (a converted word), or any text while the field
   * shows a composition -- the commit REPLACES the composition, where a
   * KeyPress would make the field commit the composition and then type the
   * character after it, twice over. True when it was delivered here.
   */
  bool deliverCommittedText(const std::string& text, unsigned state) {
    if (text.empty() || ctrlHeld(state) || altHeld(state)) return false;
    const std::vector<uint32_t> chars = detail::textInputDecode(text);
    if (chars.empty() || chars[0] < 0x20 || chars[0] == 0x7f) return false;
    TextInputTarget* target = focusedTextInputTarget(router_);
    const bool composing = target && target->composition().isActive();
    if (chars.size() == 1 && !composing) return false;
    const std::shared_ptr<WindowSession> session = session_;
    if (!session) return false;
    if (target) {
      TextInputSession::insertText(*target, text, TextRange16{});
    } else {
      for (uint32_t c : chars) {
        KeyPress key;
        key.character = c;
        session->router.keyPressed(key);
        if (!session->open) return true;
      }
    }
    if (!session->open) return true;
    preeditActive_ = false;
    preeditFeedback_.clear();
    renderIfDirty();
    return true;
  }

  /** An XIMText's characters. Wide characters are UCS-4 on every Linux.
   *  Multibyte text is in the input method's locale: UTF-8 when it decodes
   *  as UTF-8, else through the C library in the current locale, a byte as
   *  Latin-1 when even that fails. */
  static std::vector<uint32_t> ximCharacters(const ::XIMText& text) {
    std::vector<uint32_t> out;
    if (text.encoding_is_wchar) {
      if (!text.string.wide_char) return out;
      for (unsigned short i = 0; i < text.length; ++i) {
        const uint32_t c = (uint32_t) text.string.wide_char[i];
        out.push_back(c <= 0x10FFFFu && !(c >= 0xD800u && c <= 0xDFFFu) ? c : 0xFFFDu);
      }
      return out;
    }
    const char* bytes = text.string.multi_byte;
    if (!bytes) return out;
    const std::string raw(bytes);
    const std::vector<uint32_t> asUtf8 = detail::textInputDecode(raw);
    bool clean = true;
    for (uint32_t c : asUtf8)
      if (c == 0xFFFDu) clean = false;
    if (clean) return asUtf8;
    std::mbstate_t state{};
    size_t i = 0;
    while (i < raw.size()) {
      wchar_t wc = 0;
      const size_t used = std::mbrtowc(&wc, raw.data() + i, raw.size() - i, &state);
      if (used == (size_t) -1 || used == (size_t) -2 || used == 0) {
        out.push_back((unsigned char) raw[i]);
        state = std::mbstate_t{};
        ++i;
        continue;
      }
      out.push_back((uint32_t) wc);
      i += used;
    }
    return out;
  }

  /** The clause being converted: the first run the input method marks as
   *  reversed or highlighted. */
  void applyClause(TextInputTarget& target) {
    size_t start = 0, end = 0;
    for (size_t i = 0; i < preeditFeedback_.size(); ++i)
      if (preeditFeedback_[i] & (XIMReverse | XIMHighlight)) {
        start = i;
        end = i + 1;
        while (end < preeditFeedback_.size() && (preeditFeedback_[end] & (XIMReverse | XIMHighlight))) ++end;
        break;
      }
    TextInputSession::setClause(target, start, end);
  }

  static NativeWindowX11* peerOf(::XPointer client) { return reinterpret_cast<NativeWindowX11*>(client); }

  /** The field the preedit callbacks write into -- none while a reset is
   *  replaying the input method's state into nobody. */
  TextInputTarget* preeditTarget() const {
    if (resettingIc_) return nullptr;
    TextInputTarget* target = focusedTextInputTarget(router_);
    return target && !target->isInputReadOnly() ? target : nullptr;
  }

  static int preeditStartProc(::XIC, ::XPointer client, ::XPointer) {
    NativeWindowX11* self = peerOf(client);
    if (TextInputTarget* target = self ? self->preeditTarget() : nullptr) {
      const std::shared_ptr<WindowSession> hold = self->session_; // as in preeditDrawProc
      TextInputSession::preeditStart(*target);
      if (hold && !hold->open) return -1;
      self->preeditActive_ = true;
      self->preeditFeedback_.clear();
      self->renderIfDirty();
    }
    return -1; // no limit on the composition's length
  }

  static void preeditDoneProc(::XIC, ::XPointer client, ::XPointer) {
    NativeWindowX11* self = peerOf(client);
    if (!self) return;
    self->preeditActive_ = false;
    self->preeditFeedback_.clear();
    if (TextInputTarget* target = self->preeditTarget()) {
      TextInputSession::preeditDone(*target);
      self->renderIfDirty();
    }
  }

  static void preeditDrawProc(::XIC, ::XPointer client, ::XPointer data) {
    NativeWindowX11* self = peerOf(client);
    const ::XIMPreeditDrawCallbackStruct* draw = reinterpret_cast<const ::XIMPreeditDrawCallbackStruct*>(data);
    TextInputTarget* target = self ? self->preeditTarget() : nullptr;
    if (!target || !draw) return;
    const size_t first = draw->chg_first > 0 ? (size_t) draw->chg_first : 0;
    const size_t length = draw->chg_length > 0 ? (size_t) draw->chg_length : 0;
    const size_t caret = draw->caret > 0 ? (size_t) draw->caret : 0;
    std::vector<unsigned long>& feedback = self->preeditFeedback_;
    const ::XIMText* text = draw->text;
    const bool hasCharacters =
        text && (text->encoding_is_wchar ? text->string.wide_char != nullptr : text->string.multi_byte != nullptr);
    if (text && !hasCharacters) {
      // Only the look of `length` characters changed, not the text.
      for (unsigned short i = 0; text->feedback && i < text->length; ++i)
        if (first + i < feedback.size()) feedback[first + i] = text->feedback[i];
      applyClauseAndCaret(self, *target, caret);
      return;
    }
    const std::vector<uint32_t> inserted = hasCharacters ? ximCharacters(*text) : std::vector<uint32_t>();
    // The same splice on the feedback, so it stays one entry per character.
    const size_t from = (std::min)(first, feedback.size());
    feedback.erase(feedback.begin() + (std::ptrdiff_t) from,
                   feedback.begin() + (std::ptrdiff_t) (std::min)(from + length, feedback.size()));
    std::vector<unsigned long> added(inserted.size(), 0ul);
    for (size_t i = 0; text && text->feedback && i < added.size() && i < text->length; ++i)
      added[i] = text->feedback[i];
    feedback.insert(feedback.begin() + (std::ptrdiff_t) from, added.begin(), added.end());
    // Typed over a selection, it is reported as an edit, whose handler may
    // close the window or delete the field: asked again which there is.
    const std::shared_ptr<WindowSession> hold = self->session_;
    TextInputSession::preeditDraw(*target, first, length, hasCharacters ? &inserted : nullptr, caret);
    if (hold && !hold->open) return;
    target = self->preeditTarget();
    self->preeditActive_ = target && target->composition().isActive();
    if (target) applyClauseAndCaret(self, *target, caret);
    else self->renderIfDirty();
  }

  static void applyClauseAndCaret(NativeWindowX11* self, TextInputTarget& target, size_t caret) {
    if (target.composition().isActive()) {
      self->applyClause(target);
      TextInputSession::preeditCaret(target, TextInputSession::CaretMove::Absolute, caret);
    }
    self->renderIfDirty();
  }

  static void preeditCaretProc(::XIC, ::XPointer client, ::XPointer data) {
    NativeWindowX11* self = peerOf(client);
    ::XIMPreeditCaretCallbackStruct* move = reinterpret_cast<::XIMPreeditCaretCallbackStruct*>(data);
    TextInputTarget* target = self ? self->preeditTarget() : nullptr;
    if (!target || !move) return;
    move->position = (int) TextInputSession::preeditCaret(
        *target, (TextInputSession::CaretMove) move->direction,
        move->position > 0 ? (size_t) move->position : 0);
    self->renderIfDirty();
  }

  /** XNDestroyCallback: the server is gone, and with it the XIM and the XIC
   *  -- Xlib has freed them, so they are forgotten, not closed. */
  static void imDestroyed(::XIM, ::XPointer client, ::XPointer) {
    NativeWindowX11* self = peerOf(client);
    if (!self) return;
    self->ic_ = nullptr;
    self->im_ = nullptr;
    self->icFocused_ = false;
    self->preeditActive_ = false;
    self->preeditFeedback_.clear();
    const std::shared_ptr<WindowSession> hold = self->session_; // the commit may close the window
    if (TextInputTarget* target = focusedTextInputTarget(self->router_)) target->commitComposition();
    if (hold && !hold->open) return;
    const x11::XlibApi& x = x11::xlib();
    std::string status = "the input method server went away";
    if (x.XRegisterIMInstantiateCallback &&
        x.XRegisterIMInstantiateCallback(self->display_, nullptr, nullptr, nullptr, &imInstantiated,
                                         (::XPointer) self)) {
      self->imWaiting_ = true;
      status += "; waiting for it to return";
    }
    self->reportInputMethod(status, true);
  }

  /** An input method server started: try again. */
  static void imInstantiated(::Display*, ::XPointer client, ::XPointer) {
    NativeWindowX11* self = peerOf(client);
    if (!self) return;
    const x11::XlibApi& x = x11::xlib();
    if (self->imWaiting_ && x.XUnregisterIMInstantiateCallback)
      x.XUnregisterIMInstantiateCallback(self->display_, nullptr, nullptr, nullptr, &imInstantiated,
                                         (::XPointer) self);
    self->imWaiting_ = false;
    self->imTried_ = false;
    self->syncInputMethod();
  }

  ::Display* display_ = nullptr;
  ::Window window_ = 0;
  ::Visual* visual_ = nullptr;
  ::GC gc_ = nullptr;
  ::XImage* image_ = nullptr;
  int depth_ = 0;

  Component* content_ = nullptr;
  std::shared_ptr<WindowSession> session_;
  MouseRouter* router_ = nullptr; // the session's, while there is one
  Backing backing_;
  /** What the caller asked for, kept so a scale change can re-derive the device
   *  size without drifting by a rounding each time. */
  float logicalWidth_ = 0.0f, logicalHeight_ = 0.0f;
  float openScale_ = 1.0f;
  std::vector<uint8_t> scratch_;

  bool isPopup_ = false;
  bool grabsMouse_ = true;
  MouseCursor currentCursor_ = MouseCursor::Default;
  std::string clipboardText_;   // what we serve, while we own the selection
  float popupScale_ = 0.0f;     // the opening editor's, for a popup; 0 = the desktop's
  bool tookKeyboard_ = false;   // from whoever had it, while a field is typed into
  ::Window keyboardFrom_ = 0;
  bool hasMouse_ = false;       // the grab, once it has been given
  Point lastMouse_;
  XdndAtoms xdnd_;
  ::Window dragSource_ = 0;
  Point dragPoint_;
  bool dragHasUriList_ = false;
  /** The names being dragged, fetched once per drag. */
  enum class DragList { NotAsked, Asked, Here };
  DragList dragList_ = DragList::NotAsked;
  std::vector<std::string> dragFiles_;
  ::Atom dragTextType_ = 0; // the best of what it has as text
  std::string dragText_;
  ::Time dragAskedAt_ = 0;
  std::shared_ptr<TextDragDispatcher> textDrop_; // held while it delivers
  bool dropWaiting_ = false; // let go before the names came
  std::unique_ptr<X11DragSource> dragOut_; // one that began here
  std::function<void(bool)> dragOutFinished_;
  ::Time dragOutTime_ = 0; // of the press or move it would go on from
  ::Time lastClickTime_ = 0;
  int lastClickX_ = 0, lastClickY_ = 0;
  int clicks_ = 0; // in a row

  // The input method. See the header comment and syncInputMethod().
  long baseEventMask_ = 0;
  ::XIM im_ = nullptr;
  ::XIC ic_ = nullptr;
  ::XIMStyle imStyle_ = 0;
  bool imTried_ = false;      // opened, or failed and said why
  bool imWaiting_ = false;    // an instantiate callback is registered
  Point pointerOnDesktop_;
  bool xFocused_ = false;     // the window has the keyboard
  bool icFocused_ = false;    // XSetICFocus is in force
  bool preeditActive_ = false;
  bool resettingIc_ = false;
  bool spotSent_ = false, spotRefused_ = false;
  ::XPoint spot_{0, 0};
  std::string imeStatus_;
  const TextInputTarget* imeTarget_ = nullptr; // compared, never followed
  std::vector<unsigned long> preeditFeedback_; // one per composed character
  // Handed to Xlib by address and kept by it: members, not locals.
  ::XIMCallback destroyCallback_{}, preeditStart_{}, preeditDone_{}, preeditDraw_{}, preeditCaret_{};
};

static_assert((int) XIMForwardChar == (int) TextInputSession::CaretMove::ForwardChar &&
                  (int) XIMLineEnd == (int) TextInputSession::CaretMove::LineEnd &&
                  (int) XIMAbsolutePosition == (int) TextInputSession::CaretMove::Absolute &&
                  (int) XIMDontChange == (int) TextInputSession::CaretMove::DontChange,
              "TextInputSession::CaretMove must follow XIMCaretDirection's order");

} // namespace gfx
} // namespace sonore

// -- Putting X11's macros away ---------------------------------------------
//
// Xlib is from 1985 and defines single-word macros that a C++ code base cannot
// help colliding with: None, Status, Bool, Success, Always, Complex. This SDK
// already has an EditorBackend::None, and `#define None 0L` turns it into
// `EditorBackend::0L` -- an error the compiler reports inside X.h, hundreds of
// lines away from anything that mentions it.
//
// Undefined here, at the bottom, after this file has finished using them. Every
// inline body above was already parsed, so the macros did their job; everything
// that includes this header is then compiling ordinary C++.
//
// Not moved into a wrapper .cpp instead, because this SDK is header-only and a
// plugin that had to link one would no longer be a single translation unit.
// None is already gone -- it had to be undefined at the TOP, before
// component.h declares a KeyPress with a None of its own. Listed here only so
// this block still reads as the full set of what X11 defined.
#undef Status
#undef Bool
#undef Success
#undef Always
#undef Complex

#endif // SONORE_X11_HEADERS
