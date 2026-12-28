// SPDX-License-Identifier: Apache-2.0
// TopLevelWindow, ResizableWindow and DocumentWindow on X11, with a window
// manager: without one nothing is decorated, maximised, focused or refused,
// and that is where a frame's mistakes show.
//
// The window manager is this file's -- a process that reparents windows into
// a border and does what EWMH and ICCCM ask -- unless the display has one
// already, which is then used instead: run it under any to try that one.
//
// Each case is a process of its own, since Xlib's answer to an X error nobody
// handles is exit(). It skips where there is no display.
#include <sonore/gfx/document_window.h>
#include <sonore/gfx/widgets.h>
#include <sonore/message_manager.h>

#include <cstdio>

#if !defined(SONORE_X11_HEADERS)
int main() {
  std::printf("---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <X11/Xlib.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace sonore;
using namespace sonore::gfx;

static int g_failures = 0;
static void check(bool ok, const char* what) {
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout);
}

static void pump(int ms = 200) { MessageManager::getInstance()->runDispatchLoopUntil(ms); }
static bool pumpUntil(const std::function<bool()>& done, int ms = 3000) {
  const auto start = std::chrono::steady_clock::now();
  while (!done()) {
    if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(ms)) return false;
    pump(10);
  }
  return true;
}

// ── A window manager ─────────────────────────────────────────────────────────

namespace wm {

constexpr int kBorder = 4, kTitle = 22;
static bool g_refused = false;
static int onError(::Display*, XErrorEvent* e) {
  if (e->error_code == BadAccess) g_refused = true;
  return 0; // a window that went first
}

struct Manager {
  struct Managed {
    ::Window frame = 0;
    int left = 0, top = 0; // the client in the frame
    ::XRectangle normal{};
    bool full = false, wide = false, iconic = false;
  };
  ::Display* d;
  ::Window root;
  std::map<::Window, Managed> all;

  ::Atom atom(const char* n) const { return XInternAtom(d, n, False); }
  std::vector<long> longs(::Window w, ::Atom name) const {
    ::Atom type;
    int format = 0;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    std::vector<long> out;
    if (XGetWindowProperty(d, w, name, 0, 1024, False, AnyPropertyType, &type, &format, &n, &left, &data) == 0 &&
        data && format == 32)
      out.assign((long*) data, (long*) data + n);
    if (data) XFree(data);
    return out;
  }
  void set(::Window w, const char* name, ::Atom type, const std::vector<long>& v) const {
    XChangeProperty(d, w, atom(name), type, 32, PropModeReplace, (const unsigned char*) v.data(), (int) v.size());
  }
  bool has(::Window w, const char* state) const {
    for (long a : longs(w, atom("_NET_WM_STATE")))
      if ((::Atom) a == atom(state)) return true;
    return false;
  }
  void state(::Window w, const char* name, bool on) const {
    std::vector<long> v;
    for (long a : longs(w, atom("_NET_WM_STATE")))
      if ((::Atom) a != atom(name)) v.push_back(a);
    if (on) v.push_back((long) atom(name));
    set(w, "_NET_WM_STATE", 4, v);
  }
  int screenW() const { return DisplayWidth(d, DefaultScreen(d)); }
  int screenH() const { return DisplayHeight(d, DefaultScreen(d)); }

  /** The client to these bounds, the frame round it, and told as ICCCM says. */
  void place(::Window w, int x, int y, int cw, int ch) {
    Managed& m = all[w];
    const bool bare = m.full;
    const int l = bare ? 0 : m.left, t = bare ? 0 : m.top;
    XMoveResizeWindow(d, m.frame, x - l, y - t, (unsigned) (cw + 2 * l), (unsigned) (ch + t + l));
    XMoveResizeWindow(d, w, l, t, (unsigned) cw, (unsigned) ch);
    ::XEvent e{};
    e.xconfigure.type = ConfigureNotify;
    e.xconfigure.event = e.xconfigure.window = w;
    e.xconfigure.x = x;
    e.xconfigure.y = y;
    e.xconfigure.width = cw;
    e.xconfigure.height = ch;
    XSendEvent(d, w, False, StructureNotifyMask, &e);
  }
  ::XRectangle where(::Window w) const {
    ::XWindowAttributes a{};
    int x = 0, y = 0;
    ::Window child;
    XGetWindowAttributes(d, w, &a);
    XTranslateCoordinates(d, w, root, 0, 0, &x, &y, &child);
    return {(short) x, (short) y, (unsigned short) a.width, (unsigned short) a.height};
  }
  void layout(::Window w) {
    Managed& m = all[w];
    if (m.full) place(w, 0, 0, screenW(), screenH());
    else if (m.wide) place(w, m.left, m.top, screenW() - 2 * m.left, screenH() - m.top - m.left);
    else place(w, m.normal.x, m.normal.y, m.normal.width, m.normal.height);
  }
  void focus(::Window w) {
    if (!all.count(w) || all[w].iconic) return;
    XRaiseWindow(d, all[w].frame);
    XSetInputFocus(d, w, RevertToPointerRoot, CurrentTime);
    set(root, "_NET_ACTIVE_WINDOW", 33, {(long) w});
  }
  void manage(::Window w) {
    Managed m;
    ::XWindowAttributes a{};
    if (!XGetWindowAttributes(d, w, &a)) return;
    const std::vector<long> motif = longs(w, atom("_MOTIF_WM_HINTS")), hints = longs(w, XA_WM_NORMAL_HINTS_);
    const bool bare = motif.size() > 2 && (motif[0] & 2) && motif[2] == 0;
    m.left = bare ? 0 : kBorder;
    m.top = bare ? 0 : kTitle;
    // Static gravity: the client stays where it asked to be. Otherwise the
    // frame's corner goes there.
    const bool stays = hints.size() > 17 && (hints[0] & 512) && hints[17] == StaticGravity;
    m.normal = {(short) (a.x + (stays ? 0 : m.left)), (short) (a.y + (stays ? 0 : m.top)), (unsigned short) a.width,
                (unsigned short) a.height};
    m.frame = XCreateSimpleWindow(d, root, 0, 0, 10, 10, 0, 0, 0x8080a0);
    m.full = has(w, "_NET_WM_STATE_FULLSCREEN");
    m.wide = has(w, "_NET_WM_STATE_MAXIMIZED_VERT") && has(w, "_NET_WM_STATE_MAXIMIZED_HORZ");
    XSelectInput(d, m.frame, SubstructureRedirectMask | SubstructureNotifyMask);
    XAddToSaveSet(d, w);
    XReparentWindow(d, w, m.frame, m.left, m.top);
    all[w] = m;
    layout(w);
    XMapWindow(d, w);
    XMapWindow(d, m.frame);
    set(w, "WM_STATE", atom("WM_STATE"), {1, 0});
    set(w, "_NET_FRAME_EXTENTS", 6, {m.left, m.left, m.top, m.left});
    focus(w);
  }
  void forget(::Window w, bool there) {
    const Managed m = all[w];
    all.erase(w);
    if (there) {
      XReparentWindow(d, w, root, m.normal.x, m.normal.y);
      XDeleteProperty(d, w, atom("_NET_WM_STATE")); // EWMH: gone when withdrawn
      XDeleteProperty(d, w, atom("WM_STATE"));
    }
    XDestroyWindow(d, m.frame);
  }
  void iconify(::Window w, bool on) {
    Managed& m = all[w];
    if (m.iconic == on) return;
    m.iconic = on;
    if (on) {
      XUnmapWindow(d, m.frame);
      XUnmapWindow(d, w);
    } else {
      XMapWindow(d, w);
      XMapWindow(d, m.frame);
    }
    set(w, "WM_STATE", atom("WM_STATE"), {on ? 3 : 1, 0});
    state(w, "_NET_WM_STATE_HIDDEN", on);
    if (!on) focus(w);
  }
  void configure(const XConfigureRequestEvent& r) {
    if (!all.count(r.window)) {
      XWindowChanges c{r.x, r.y, r.width, r.height, r.border_width, r.above, r.detail};
      XConfigureWindow(d, r.window, (unsigned) r.value_mask, &c);
      return;
    }
    Managed& m = all[r.window];
    const std::vector<long> h = longs(r.window, XA_WM_NORMAL_HINTS_);
    const bool stays = h.size() > 17 && (h[0] & 512) && h[17] == StaticGravity;
    if (r.value_mask & CWX) m.normal.x = (short) (r.x + (stays ? 0 : m.left));
    if (r.value_mask & CWY) m.normal.y = (short) (r.y + (stays ? 0 : m.top));
    int cw = r.value_mask & CWWidth ? r.width : m.normal.width, ch = r.value_mask & CWHeight ? r.height : m.normal.height;
    if (h.size() > 8 && (h[0] & 16)) cw = std::max(cw, (int) h[5]), ch = std::max(ch, (int) h[6]);
    if (h.size() > 8 && (h[0] & 32)) cw = std::min(cw, (int) h[7]), ch = std::min(ch, (int) h[8]);
    m.normal.width = (unsigned short) cw;
    m.normal.height = (unsigned short) ch;
    layout(r.window);
  }
  void message(const XClientMessageEvent& c) {
    if (!all.count(c.window)) return; // EWMH: only a window that is managed may ask
    Managed& m = all[c.window];
    if (c.message_type == atom("_NET_WM_STATE")) {
      for (int i = 1; i <= 2; ++i) {
        if (!c.data.l[i]) continue;
        char* name = XGetAtomName(d, (::Atom) c.data.l[i]);
        if (!name) continue;
        const bool on = c.data.l[0] == 2 ? !has(c.window, name) : c.data.l[0] == 1;
        state(c.window, name, on);
        XFree(name);
      }
      m.full = has(c.window, "_NET_WM_STATE_FULLSCREEN");
      m.wide = has(c.window, "_NET_WM_STATE_MAXIMIZED_VERT") && has(c.window, "_NET_WM_STATE_MAXIMIZED_HORZ");
      layout(c.window);
    } else if (c.message_type == atom("_NET_ACTIVE_WINDOW")) {
      iconify(c.window, false);
      focus(c.window);
    } else if (c.message_type == atom("WM_CHANGE_STATE") && c.data.l[0] == 3) {
      iconify(c.window, true);
    }
  }
  void run() {
    for (;;) {
      ::XEvent e;
      XNextEvent(d, &e);
      switch (e.type) {
        case MapRequest:
          if (all.count(e.xmaprequest.window)) iconify(e.xmaprequest.window, false);
          else manage(e.xmaprequest.window);
          break;
        case ConfigureRequest: configure(e.xconfigurerequest); break;
        case ClientMessage: message(e.xclient); break;
        case UnmapNotify:
          // Its own unmap of a client that is being minimised, or reparented,
          // is not the client's.
          // A minimised one leaves by the message ICCCM has it send.
          if (all.count(e.xunmap.window) &&
              (e.xunmap.send_event || (!all[e.xunmap.window].iconic && e.xunmap.event == all[e.xunmap.window].frame)))
            forget(e.xunmap.window, true);
          break;
        case DestroyNotify:
          if (all.count(e.xdestroywindow.window)) forget(e.xdestroywindow.window, false);
          break;
        default: break;
      }
      XFlush(d);
    }
  }
  static constexpr ::Atom XA_WM_NORMAL_HINTS_ = 40;
};

/** 0 when there is one on the display already, else the process that is it. */
static pid_t start() {
  int ready[2];
  if (pipe(ready) != 0) return 0;
  const pid_t child = fork();
  if (child == 0) {
    Manager m{XOpenDisplay(nullptr), 0, {}};
    m.root = DefaultRootWindow(m.d);
    XSetErrorHandler(onError);
    XSelectInput(m.d, m.root, SubstructureRedirectMask | SubstructureNotifyMask);
    XSync(m.d, False);
    const char answer = g_refused ? 'n' : 'y';
    if (write(ready[1], &answer, 1) != 1 || g_refused) _exit(0);
    m.run();
  }
  char answer = 'n';
  const bool got = read(ready[0], &answer, 1) == 1;
  close(ready[0]);
  close(ready[1]);
  if (got && answer == 'y') return child;
  int status;
  waitpid(child, &status, 0);
  return 0;
}

} // namespace wm

// ── The rest of the desktop ──────────────────────────────────────────────────

/** Another program: what a taskbar or the user does to a window, and what
 *  anybody can see of it. */
struct Desktop {
  ::Display* d = XOpenDisplay(nullptr);
  ::Window root = DefaultRootWindow(d);
  ~Desktop() { XCloseDisplay(d); }

  ::Atom atom(const char* n) const { return XInternAtom(d, n, False); }
  static ::Window of(TopLevelWindow& w) { return (::Window) (uintptr_t) w.getWindowHandle(); }

  std::vector<long> longs(::Window w, const char* name) const {
    return wm::Manager{d, root, {}}.longs(w, atom(name));
  }
  bool has(TopLevelWindow& w, const char* state) const {
    for (long a : longs(of(w), "_NET_WM_STATE"))
      if ((::Atom) a == atom(state)) return true;
    return false;
  }
  Rect area(::Window w) const {
    XSync(d, False);
    const ::XRectangle r = wm::Manager{d, root, {}}.where(w);
    return Rect(r.x, r.y, r.width, r.height);
  }
  void ask(TopLevelWindow& w, const char* what, long a0, const char* a1 = nullptr, const char* a2 = nullptr) const {
    ::XEvent e{};
    e.xclient.type = ClientMessage;
    e.xclient.window = of(w);
    e.xclient.message_type = atom(what);
    e.xclient.format = 32;
    e.xclient.data.l[0] = a0;
    e.xclient.data.l[1] = a1 ? (long) atom(a1) : 0;
    e.xclient.data.l[2] = a2 ? (long) atom(a2) : 0;
    e.xclient.data.l[3] = 2; // a pager: the user
    XSendEvent(d, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
    XSync(d, False);
  }
  void maximise(TopLevelWindow& w, bool on) const {
    ask(w, "_NET_WM_STATE", on, "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ");
  }
  void closeBox(TopLevelWindow& w) const {
    ::XEvent e{};
    e.xclient.type = ClientMessage;
    e.xclient.window = of(w);
    e.xclient.message_type = atom("WM_PROTOCOLS");
    e.xclient.format = 32;
    e.xclient.data.l[0] = (long) atom("WM_DELETE_WINDOW");
    XSendEvent(d, of(w), False, 0, &e);
    XSync(d, False);
  }
  /** The mouse on the peer's window. `at` is in it, `desk` on the desktop. */
  void mouse(TopLevelWindow& w, int type, Point at, Point desk) const {
    ::XEvent e{};
    e.xbutton.type = type;
    e.xbutton.window = (::Window) (uintptr_t) w.getContentHandle();
    e.xbutton.root = root;
    e.xbutton.same_screen = True;
    e.xbutton.x = (int) at.x;
    e.xbutton.y = (int) at.y;
    e.xbutton.x_root = (int) desk.x;
    e.xbutton.y_root = (int) desk.y;
    static ::Time clock = 1000;
    e.xbutton.time = clock += 5;
    if (type == MotionNotify) e.xmotion.state = Button1Mask;
    else e.xbutton.button = Button1, e.xbutton.state = type == ButtonRelease ? Button1Mask : 0;
    XSendEvent(d, e.xbutton.window, False, 0, &e);
    XFlush(d);
  }
};

static bool same(const Rect& a, float x, float y, float w, float h) {
  return std::fabs(a.x - x) < 1.5f && std::fabs(a.y - y) < 1.5f && std::fabs(a.w - w) < 1.5f && std::fabs(a.h - h) < 1.5f;
}
static void print(const char* what, const Rect& r) {
  std::printf("       %s: %.0f,%.0f %.0fx%.0f\n", what, r.x, r.y, r.w, r.h);
}

struct TestWindow : DocumentWindow {
  explicit TestWindow(const std::string& name = "Sonore", int buttons = allButtons)
      : DocumentWindow(name, Colour(20, 20, 24), buttons) {
    content.setWantsKeyboardFocus(true);
    setContentNonOwned(&content, false);
  }
  ~TestWindow() override { removeFromDesktop(); clearContentComponent(); }
  struct Content : Widget {
    int layouts = 0;
    void resized() override { ++layouts; }
  } content;
  int closes = 0, turns = 0;
  void closeButtonPressed() override { ++closes; }
  void activeWindowStatusChanged() override { ++turns; }
};

// ── The cases ────────────────────────────────────────────────────────────────

static void shown() {
  Desktop desk;
  TestWindow w("Caf\xc3\xa9");
  w.setResizable(true, false);
  w.setWindowBounds(Rect(120, 140, 500, 350));
  check(!w.isWindowVisible(), "a window is not shown until asked");
  w.setVisible(true);
  pump();
  print("asked for 120,140 500x350", desk.area(Desktop::of(w)));
  check(w.isWindowVisible() && same(desk.area(Desktop::of(w)), 120, 140, 500, 350),
        "shown where it was asked to be, its client area and not its border");
  check(same(w.getWindowBounds(), 120, 140, 500, 350), "getWindowBounds says so");
  check(same(w.content.bounds(), 0, 0, 500, 350), "the content fills it");
  w.setWindowBounds(Rect(200, 180, 420, 300));
  pump();
  print("moved to 200,180 420x300", desk.area(Desktop::of(w)));
  check(same(desk.area(Desktop::of(w)), 200, 180, 420, 300), "moved and resized the same way");
  check(same(w.content.bounds(), 0, 0, 420, 300), "the content with it");
  w.setTopLeftPosition(260, 200);
  w.setWindowSize(440, 320);
  pump();
  check(same(desk.area(Desktop::of(w)), 260, 200, 440, 320), "a position and then a size, at once");
  w.setWindowBounds(Rect(200, 180, 420, 300));
  pump();
  // What a click on a button after a round trip would do.
  for (int i = 0; i < 3; ++i) w.setWindowBounds(w.getWindowBounds()), pump(60);
  check(same(desk.area(Desktop::of(w)), 200, 180, 420, 300), "its own bounds set again leave it where it is");
  // An edge dragged faster than the window is laid out.
  const int before = w.content.layouts;
  for (int i = 1; i <= 60; ++i) XResizeWindow(desk.d, Desktop::of(w), (unsigned) (420 + i), 300);
  XSync(desk.d, False);
  usleep(400000);
  pump();
  std::printf("       60 sizes that were waiting: %d layouts\n", w.content.layouts - before);
  check(w.content.layouts - before <= 10 && same(w.content.bounds(), 0, 0, 480, 300), "sizes that are waiting are the last of them");
  w.setWindowBounds(Rect(200, 180, 420, 300));
  pump();
  w.setResizable(false, false);
  pump();
  print("its frame remade", desk.area(Desktop::of(w)));
  check(same(desk.area(Desktop::of(w)), 200, 180, 420, 300), "a remade frame is where the old one was");
  w.setVisible(false);
  pump();
  w.setVisible(true);
  pump();
  print("hidden and shown", desk.area(Desktop::of(w)));
  check(same(desk.area(Desktop::of(w)), 200, 180, 420, 300), "and so is one hidden and shown");
}

static void keyboard() {
  Desktop desk;
  TestWindow a("One"), b("Two");
  a.setVisible(true);
  a.toFront(true);
  pump();
  ::Window focus = 0;
  int revert = 0;
  XGetInputFocus(desk.d, &focus, &revert);
  check(focus == (::Window) (uintptr_t) a.getContentHandle(), "the keyboard is the component tree's");
  check(a.isActiveWindow() && a.turns == 1, "the window is the active one, and was told once");
  check(TopLevelWindow::getActiveTopLevelWindow() == &a, "and is found as that");
  b.setVisible(true);
  b.toFront(true);
  pump();
  std::printf("       one: active %d, told %d; two: active %d, told %d\n", a.isActiveWindow(), a.turns, b.isActiveWindow(), b.turns);
  check(!a.isActiveWindow() && b.isActiveWindow() && a.turns == 2 && b.turns == 1, "another takes over, each told once");
  desk.ask(a, "_NET_ACTIVE_WINDOW", 2);
  pump();
  check(a.isActiveWindow() && !b.isActiveWindow() && a.turns == 3 && b.turns == 2, "and back, picked on the taskbar");
  // A palette that closes when the user turns to another window.
  struct Palette : TopLevelWindow {
    std::unique_ptr<Palette>& mine;
    explicit Palette(std::unique_ptr<Palette>& m) : TopLevelWindow("Palette"), mine(m) {}
    void activeWindowStatusChanged() override {
      if (!isActiveWindow()) mine.reset();
    }
  };
  std::unique_ptr<Palette> palette;
  palette.reset(new Palette(palette));
  palette->centreWithSize(200, 100);
  palette->setVisible(true);
  palette->toFront(true);
  const bool was = pumpUntil([&] { return palette && palette->isActiveWindow(); });
  desk.ask(b, "_NET_ACTIVE_WINDOW", 2);
  pumpUntil([&] { return !palette; });
  pump(50);
  check(was && !palette && b.isActiveWindow(), "a palette that closes itself when it is no longer the active window");
}

static void maximised() {
  Desktop desk;
  TestWindow w;
  w.setResizable(true, false);
  w.setWindowBounds(Rect(100, 100, 400, 300));
  w.setVisible(true);
  pump();
  desk.maximise(w, true);
  pump();
  print("maximised", w.getWindowBounds());
  check(w.getWindowBounds().w > 900.0f && w.content.bounds().w > 900.0f, "maximised by the user, the tree follows");
  check(w.isFullScreen(), "and the window knows it is");
  w.maximiseButtonPressed();
  pump();
  check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "so its own button restores it");
  w.setFullScreen(true);
  pump();
  check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "maximised by the program");
  desk.maximise(w, false);
  pump();
  check(!w.isFullScreen(), "restored by the user, it knows that too");
  w.setKioskMode(true);
  pump();
  const Rect all = desk.area(desk.root);
  check(w.isKioskMode() && same(desk.area(Desktop::of(w)), 0, 0, all.w, all.h), "kiosk covers the screen");
  desk.ask(w, "_NET_WM_STATE", 0, "_NET_WM_STATE_FULLSCREEN");
  pump();
  check(!w.isKioskMode() && same(w.getWindowBounds(), 100, 100, 400, 300), "left by the user, it knows");
}

static void minimised() {
  Desktop desk;
  TestWindow w;
  w.setVisible(true);
  pump();
  w.setMinimised(true);
  check(w.isMinimised(), "minimised, as soon as it is asked");
  pump();
  check(w.isMinimised(), "and still so when it has happened");
  desk.ask(w, "_NET_ACTIVE_WINDOW", 2);
  pump();
  check(!w.isMinimised(), "restored by the user");
  desk.ask(w, "WM_CHANGE_STATE", 3);
  pump();
  check(w.isMinimised(), "minimised by the user");
  w.setMinimised(false);
  pump();
  check(!w.isMinimised(), "restored by the program");
  w.setVisible(false);
  pump();
  check(!w.isMinimised(), "a hidden window is not a minimised one");
  w.setMinimised(true);
  w.setVisible(true);
  pump();
  check(w.isMinimised() && desk.longs(Desktop::of(w), "WM_STATE") == std::vector<long>({3, 0}), "minimised, asked for while hidden");
  w.setVisible(false);
  pump();
  const std::vector<long> state = desk.longs(Desktop::of(w), "WM_STATE");
  check(state.empty() || state[0] == 0, "hidden while minimised, it leaves the taskbar");
}

static void askedWhileHidden() {
  Desktop desk;
  {
    TestWindow w;
    w.setResizable(true, false);
    w.setWindowBounds(Rect(100, 100, 400, 300));
    w.getWindowHandle();
    w.setAlwaysOnTop(true);
    w.setFullScreen(true);
    w.setVisible(true);
    pump();
    check(desk.has(w, "_NET_WM_STATE_ABOVE"), "on top, asked for before it was shown");
    check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "maximised, the same");
    w.setVisible(false);
    pump();
    w.setVisible(true);
    pump();
    check(desk.has(w, "_NET_WM_STATE_ABOVE"), "still on top when hidden and shown again");
    check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "and still maximised");
    w.setAlwaysOnTop(false);
    pump();
    check(!desk.has(w, "_NET_WM_STATE_ABOVE"), "and off");
  }
  {
    TestWindow w;
    w.getWindowHandle();
    w.setKioskMode(true);
    w.setVisible(true);
    pump();
    const Rect all = desk.area(desk.root);
    check(w.isKioskMode() && same(desk.area(Desktop::of(w)), 0, 0, all.w, all.h), "the whole screen, asked for before it was shown");
  }
  {
    TestWindow w;
    w.setVisible(true);
    w.setAlwaysOnTop(true);
    w.setFullScreen(true); // the manager has not seen the window yet
    pump();
    check(desk.has(w, "_NET_WM_STATE_ABOVE") && w.isFullScreen() && w.getWindowBounds().w > 900.0f,
          "asked for straight after it is shown");
    w.setFullScreen(false);
    pump();
    const std::vector<long> h = desk.longs(Desktop::of(w), "WM_NORMAL_HINTS");
    check(w.getWindowBounds().w == 400.0f && h.size() == 18 && (h[0] & 48) == 48 && h[5] == 400 && h[7] == 400,
          "restored, a window of a fixed size has it again");
    w.setKioskMode(true);
    w.setKioskMode(false);
    pump();
    check(!w.isKioskMode() && w.getWindowBounds().w == 400.0f, "in and straight out again");
  }
}

static void sizes() {
  Desktop desk;
  TestWindow w;
  w.setWindowBounds(Rect(100, 100, 400, 300)); // never resizable
  w.setVisible(true);
  pump();
  w.setWindowSize(520, 380);
  pump();
  print("a fixed-size window set to 520x380", desk.area(Desktop::of(w)));
  check(same(desk.area(Desktop::of(w)), 100, 100, 520, 380), "a window the user may not resize, resized by the program");
  std::vector<long> h = desk.longs(Desktop::of(w), "WM_NORMAL_HINTS");
  check(h.size() == 18 && h[5] == 520 && h[7] == 520 && h[6] == 380 && h[8] == 380, "and the user still may not");
  w.setWindowSize(300, 200);
  pump();
  check(same(desk.area(Desktop::of(w)), 100, 100, 300, 200), "nor when it is made smaller");
  w.setContentComponentSize(350, 250);
  pump();
  check(same(w.content.bounds(), 0, 0, 350, 250), "the content's size, asked for");
  w.centreWithSize(360, 240);
  pump();
  const Rect all = desk.area(desk.root);
  print("centred", desk.area(Desktop::of(w)));
  check(same(desk.area(Desktop::of(w)), (all.w - 360) / 2, (all.h - 240) / 2, 360, 240), "centred");

  TestWindow r;
  r.setResizable(true, false);
  r.setWindowBounds(Rect(100, 100, 900, 500));
  r.setVisible(true);
  pump();
  r.setResizeLimits(200, 150, 600, 400);
  pump();
  print("limited to 600x400", desk.area(Desktop::of(r)));
  check(same(desk.area(Desktop::of(r)), 100, 100, 600, 400), "a window outside new limits is brought inside");
  h = desk.longs(Desktop::of(r), "WM_NORMAL_HINTS");
  check(h.size() == 18 && h[5] == 200 && h[6] == 150 && h[7] == 600 && h[8] == 400, "which the window manager is told");
  r.setKioskMode(true);
  pump();
  check(same(desk.area(Desktop::of(r)), 0, 0, all.w, all.h), "the whole screen is not held to them");
  r.setKioskMode(false);
  pump();
  check(same(desk.area(Desktop::of(r)), 100, 100, 600, 400), "and leaving it is");
}

static void closing() {
  Desktop desk;
  TestWindow w;
  w.setVisible(true);
  pump();
  desk.closeBox(w);
  pump();
  check(w.closes == 1 && w.isWindowVisible(), "the close box asks, and closes nothing");
  desk.closeBox(w);
  usleep(100000);      // there, and nobody has looked
  w.getWindowBounds(); // whose answer comes with the click before it
  pump();
  check(w.closes == 2, "and is heard when the window asked the server something first");
  auto* gone = new DocumentWindow("Goes", Colour(), DocumentWindow::allButtons);
  bool went = false;
  gone->onCloseButtonPressed = [&] {
    delete gone;
    went = true; // its own capture, used after the window has gone
  };
  gone->setVisible(true);
  pump();
  desk.closeBox(*gone);
  pump();
  check(went, "a window deleted by its close box");
  auto* early = new DocumentWindow("Early", Colour(), DocumentWindow::allButtons);
  early->setVisible(true);
  early->toFront(true);
  delete early;
  pump();
  check(true, "a window deleted before the server has shown it");
}

/** A new frame, which another title bar or other buttons need. */
static void remade() {
  Desktop desk;
  TestWindow w;
  w.setResizable(true, false);
  w.setWindowBounds(Rect(100, 100, 400, 300));
  w.setVisible(true);
  pump();
  {
    const ::Window id = Desktop::of(w);
    ::Atom type;
    int format = 0;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    XGetWindowProperty(desk.d, id, 67 /*XA_WM_CLASS*/, 0, 256, False, 31 /*XA_STRING*/, &type, &format, &n, &left, &data);
    const std::string both = data ? std::string((const char*) data, n) : std::string();
    if (data) XFree(data);
    std::string self = "desktop_window_x11_test";
    if (both.find(self) != 0) self = both.substr(0, both.find('\0')); // built by another name
    check(!self.empty() && both == self + '\0' + self + '\0', "a window says what program it is of");
    const std::vector<long> pid = desk.longs(id, "_NET_WM_PID");
    check(pid.size() == 1 && pid[0] == (long) getpid(), "and which process");
  }
  w.setFullScreen(true);
  pump();
  w.setUsingNativeTitleBar(false);
  pump();
  check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "maximised, and still so with another title bar");
  w.setFullScreen(false);
  pump();
  print("restored after that", desk.area(Desktop::of(w)));
  check(same(w.getWindowBounds(), 100, 100, 400, 300), "it goes back to the size it had");
  desk.maximise(w, true); // by the user this time
  pump();
  w.setUsingNativeTitleBar(true);
  pump();
  w.setFullScreen(false);
  pump();
  print("and after the user's", w.getWindowBounds());
  check(same(w.getWindowBounds(), 100, 100, 400, 300), "maximised by the user, as well");
  w.setKioskMode(true);
  pump();
  w.setUsingNativeTitleBar(false);
  pump();
  const Rect all = desk.area(desk.root);
  check(w.isKioskMode() && same(desk.area(Desktop::of(w)), 0, 0, all.w, all.h), "the whole screen, and still so");
  w.setKioskMode(false);
  pump();
  print("and after the whole screen", w.getWindowBounds());
  check(same(w.getWindowBounds(), 100, 100, 400, 300), "and back from that");
}

static void drawnBar() {
  Desktop desk;
  TestWindow w;
  w.setResizable(true, false);
  w.setUsingNativeTitleBar(false);
  w.setWindowBounds(Rect(100, 100, 400, 300));
  w.setVisible(true);
  pump();
  check(same(desk.area(Desktop::of(w)), 100, 100, 400, 300), "a drawn title bar has no border round it");
  desk.mouse(w, ButtonPress, Point(60, 10), Point(160, 110));
  pump(60);
  // A hand moves faster than a window: three places before it has moved once.
  desk.mouse(w, MotionNotify, Point(80, 20), Point(180, 120));
  desk.mouse(w, MotionNotify, Point(100, 30), Point(200, 130));
  desk.mouse(w, MotionNotify, Point(120, 40), Point(220, 140));
  pump();
  print("dragged by 60,30", desk.area(Desktop::of(w)));
  check(same(desk.area(Desktop::of(w)), 160, 130, 400, 300), "dragged by its bar, it is where the pointer is");
  desk.mouse(w, ButtonRelease, Point(60, 10), Point(220, 140));
  pump(60);
  const Rect from = desk.area(Desktop::of(w));
  desk.mouse(w, ButtonPress, Point(2, 200), Point(from.x + 2, from.y + 200));
  pump(60);
  desk.mouse(w, MotionNotify, Point(-18, 200), Point(from.x - 18, from.y + 200));
  desk.mouse(w, MotionNotify, Point(-38, 200), Point(from.x - 38, from.y + 200));
  pump();
  desk.mouse(w, ButtonRelease, Point(2, 200), Point(from.x - 38, from.y + 200));
  pump(60);
  const Rect to = desk.area(Desktop::of(w));
  print("left edge by -40", to);
  check(same(to, from.x - 40, from.y, from.w + 40, from.h), "its left edge dragged, the right one stays");
  Widget* close = w.getCloseButton();
  const Point at = close ? close->localToRoot(close->localBounds().centre()) : Point();
  desk.mouse(w, ButtonPress, at, Point(to.x + at.x, to.y + at.y));
  desk.mouse(w, ButtonRelease, at, Point(to.x + at.x, to.y + at.y));
  check(pumpUntil([&] { return w.closes == 1; }), "its close button");
  check(close && close->accessibleInfo().offers(AccessibleAction::Press) &&
            close->performAccessibleAction(AccessibleAction::Press) && pumpUntil([&] { return w.closes == 2; }),
        "and a screen reader's press of it");
}

int main() {
  // Kept to the end. A server whose last client leaves starts itself afresh, and
  // the window manager's own knock just then may be turned away.
  ::Display* const kept = XOpenDisplay(nullptr);
  if (!kept) {
    std::printf("---- SKIPPED: no display ----\n");
    return 0;
  }
  const pid_t manager = wm::start();
  std::printf("window manager: %s\n", manager ? "this test's" : "the display's own");
  std::fflush(stdout);
  struct Case {
    const char* name;
    void (*run)();
  };
  const Case cases[] = {{"shown, moved, remade", shown}, {"the keyboard", keyboard},       {"maximised", maximised},
                        {"minimised", minimised},        {"asked while hidden", askedWhileHidden}, {"sizes", sizes},
                        {"closing", closing},            {"a drawn title bar", drawnBar},
                        {"a frame made again", remade}};
  for (const Case& c : cases) {
    std::printf("\n-- %s --\n", c.name);
    std::fflush(stdout);
    const pid_t child = fork();
    if (child == 0) {
      alarm(60);
      MessageManager::getInstance()->setCurrentThreadAsMessageThread();
      c.run();
      std::fflush(stdout);
      _exit(g_failures ? 1 : 42);
    }
    int status = 0;
    waitpid(child, &status, 0);
    const bool lived = WIFEXITED(status) && (WEXITSTATUS(status) == 42 || WEXITSTATUS(status) == 1);
    if (!lived) std::printf("  FAIL it ended early (status 0x%x)\n", status);
    if (!lived || WEXITSTATUS(status) != 42) ++g_failures;
  }
  if (manager) {
    kill(manager, SIGTERM);
    int status;
    waitpid(manager, &status, 0);
  }
  XCloseDisplay(kept);
  std::printf("\nDESKTOP WINDOW TESTS %s\n", g_failures ? "FAILED" : "PASSED");
  return g_failures ? 1 : 0;
}
#endif
