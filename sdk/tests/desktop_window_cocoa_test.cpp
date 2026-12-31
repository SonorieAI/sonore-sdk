// SPDX-License-Identifier: Apache-2.0
// TopLevelWindow, ResizableWindow and DocumentWindow as AppKit has them. The
// windows are ordered onto the screen, since that is when AppKit has an opinion
// of them, and are quite transparent. Minimising and full screen are left out:
// whoever is at the Mac would see the Dock and the spaces move.
#if !defined(__APPLE__)
#include <cstdio>
int main() {
  std::printf("── desktop windows, macOS ──\n  ---- SKIPPED: not a Mac ----\n");
  return 0;
}
#else

#include <sonore/gfx/document_window.h>
#include <sonore/gfx/widgets.h>
#include <sonore/message_manager.h>

#include <cmath>
#include <cstdio>
#include <string>

// Inside it, not a using: AppKit brings the Rect and Point of 1984 with it.
namespace sonore {
namespace gfx {
using cocoa::cls;
using cocoa::msg;
using Size2 = cocoa::CGSize2;
using Point2 = cocoa::CGPoint2;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}
static SEL sel(const char* name) { return sel_registerName(name); }
static void pump(int ms = 60) { MessageManager::getInstance()->runDispatchLoopUntil(ms); }
static bool same(const Rect& a, float x, float y, float w, float h) {
  return std::fabs(a.x - x) < 1.5f && std::fabs(a.y - y) < 1.5f && std::fabs(a.w - w) < 1.5f && std::fabs(a.h - h) < 1.5f;
}
static void print(const char* what, const Rect& r) {
  std::printf("       %s: %.0f,%.0f %.0fx%.0f\n", what, r.x, r.y, r.w, r.h);
}

struct TestWindow : DocumentWindow {
  explicit TestWindow(const std::string& name = "Sonore", int buttons = allButtons)
      : DocumentWindow(name, Colour(20, 20, 24), buttons) {
    setWindowAlpha(0.0f);
    setContentNonOwned(&content, false);
  }
  ~TestWindow() override { removeFromDesktop(); clearContentComponent(); }
  Widget content;
  int closes = 0, turns = 0;
  void closeButtonPressed() override { ++closes; }
  void activeWindowStatusChanged() override { ++turns; }
  id ns() { return (id) getWindowHandle(); }
};

/** The mouse, at a place in the content, y down. */
static void mouse(DocumentWindow& w, unsigned long type, Point at) {
  id window = (id) w.getWindowHandle();
  using Make = id (*)(id, SEL, unsigned long, Point2, unsigned long, double, long, id, long, long, float);
  id event = reinterpret_cast<Make>(objc_msgSend)(
      cls("NSEvent"),
      sel("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:clickCount:pressure:"),
      type, Point2{(double) at.x, (double) (w.getWindowBounds().h - at.y)}, 0ul, 0.0,
      msg<long>(window, sel("windowNumber")), nullptr, 0l, 1l, 1.0f);
  // Straight to the view: an application that is never in front gets no first click.
  const char* to = type == 1 ? "mouseDown:" : (type == 2 ? "mouseUp:" : "mouseDragged:");
  msg<void>((id) w.getContentHandle(), sel(to), event);
}

static void shown() {
  std::printf("\n-- shown, moved, remade --\n");
  TestWindow w("Caf\xc3\xa9");
  w.setResizable(true, false);
  w.setWindowBounds(Rect(120, 140, 500, 350));
  check(!w.isWindowVisible(), "a window is not shown until asked");
  w.setVisible(true);
  pump();
  print("asked for 120,140 500x350", w.getWindowBounds());
  check(w.isWindowVisible() && same(w.getWindowBounds(), 120, 140, 500, 350), "shown where it was asked to be");
  check(same(w.content.bounds(), 0, 0, 500, 350), "the content fills it");
  w.setWindowBounds(Rect(200, 180, 420, 300));
  check(same(w.getWindowBounds(), 200, 180, 420, 300) && same(w.content.bounds(), 0, 0, 420, 300), "moved and resized");
  w.setTopLeftPosition(210, 190);
  w.setWindowSize(400, 280);
  check(same(w.getWindowBounds(), 210, 190, 400, 280), "a position and then a size keep the top left corner");
  w.setResizable(false, false);
  pump();
  print("its frame remade", w.getWindowBounds());
  check(w.isWindowVisible() && same(w.getWindowBounds(), 210, 190, 400, 280), "a remade frame is where the old one was");
  w.setVisible(false);
  check(!w.isWindowVisible(), "hidden");
  w.setVisible(true);
  check(same(w.getWindowBounds(), 210, 190, 400, 280), "and shown again in its place");
  check(msg<double>(w.ns(), sel("alphaValue")) == 0.0, "its opacity with it");
  w.setAlwaysOnTop(true);
  check(msg<long>(w.ns(), sel("level")) == 3, "above the others");
  w.setResizable(true, false);
  check(msg<long>(w.ns(), sel("level")) == 3, "and when its frame is remade");
  w.setAlwaysOnTop(false);
  check(msg<long>(w.ns(), sel("level")) == 0, "and not");
}

static void maximised() {
  std::printf("\n-- maximised --\n");
  {
    TestWindow w;
    w.setResizable(true, false);
    w.setWindowBounds(Rect(100, 100, 400, 300));
    w.setVisible(true);
    pump();
    check(!w.isFullScreen(), "not yet");
    msg<void>(w.ns(), sel("zoom:"), (id) nullptr);
    pump();
    print("maximised by the user", w.getWindowBounds());
    check(w.isFullScreen() && w.content.bounds().w > 900.0f, "maximised by the user, it knows and the tree follows");
    w.maximiseButtonPressed();
    pump();
    print("restored", w.getWindowBounds());
    check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "restored by its own button");
    w.setFullScreen(true);
    check(w.isFullScreen(), "by the program");
    w.setFullScreen(false);
    check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "and back");
    w.setVisible(false);
    w.setMinimised(true);
    check(w.isMinimised(), "minimised, asked for while hidden");
    w.setMinimised(false);
    check(!w.isMinimised(), "and thought better of");
    w.setFullScreen(true);
    check(w.isFullScreen(), "asked for while hidden");
    w.setVisible(true);
    check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "it is there when shown");
    w.setVisible(false);
    w.setFullScreen(false);
    check(!w.isFullScreen(), "undone while hidden");
    w.setVisible(true);
    pump();
    print("undone while hidden", w.getWindowBounds());
    check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "and shown so");
  }
  {
    TestWindow w;
    w.setResizable(true, false);
    w.setWindowBounds(Rect(100, 100, 400, 300));
    w.setVisible(true);
    w.setFullScreen(true);
    w.setUsingNativeTitleBar(false); // a new frame
    check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "maximised, and still so with another title bar");
    w.setFullScreen(false);
    print("restored after that", w.getWindowBounds());
    check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "it goes back to the size it had");
  }
  {
    TestWindow w; // of a fixed size
    w.setWindowBounds(Rect(100, 100, 400, 300));
    w.setVisible(true);
    check(!w.isFullScreen(), "a window of a fixed size is not a maximised one");
    w.setFullScreen(true);
    print("a fixed-size window maximised", w.getWindowBounds());
    check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "but can be made one");
    w.setFullScreen(false);
    check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "and back");
  }
  {
    TestWindow w;
    w.setUsingNativeTitleBar(false);
    w.setResizable(true, false);
    w.setWindowBounds(Rect(100, 100, 400, 300));
    w.setVisible(true);
    w.setFullScreen(true);
    print("a drawn title bar, maximised", w.getWindowBounds());
    check(w.isFullScreen() && w.getWindowBounds().w > 900.0f, "one with a drawn title bar");
    w.setFullScreen(false);
    check(!w.isFullScreen() && same(w.getWindowBounds(), 100, 100, 400, 300), "and back");
  }
}

static Size2 sizeOf(id window, const char* name) {
  return reinterpret_cast<Size2 (*)(id, SEL)>(objc_msgSend)(window, sel(name));
}

static void sizes() {
  std::printf("\n-- sizes --\n");
  TestWindow w;
  w.setWindowBounds(Rect(100, 100, 400, 300));
  w.setVisible(true);
  w.setWindowSize(520, 380);
  check(same(w.getWindowBounds(), 100, 100, 520, 380), "a window the user may not resize, resized by the program");
  w.centreWithSize(360, 240);
  const Rect c = w.getWindowBounds();
  print("centred", c);
  check(std::fabs(c.w - 360) < 1 && std::fabs(c.h - 240) < 1 && c.x > 300, "centred");
  w.setResizable(true, false);
  w.setWindowBounds(Rect(100, 100, 900, 500));
  w.setResizeLimits(200, 150, 600, 400);
  check(same(w.getWindowBounds(), 100, 100, 600, 400), "brought inside new limits");
  Size2 most = sizeOf(w.ns(), "contentMaxSize"), least = sizeOf(w.ns(), "contentMinSize");
  check(most.width == 600 && most.height == 400 && least.width == 200 && least.height == 150, "which AppKit is told");
  w.setFixedAspectRatio(2.0f);
  Size2 ratio = sizeOf(w.ns(), "contentAspectRatio");
  check(ratio.height > 0 && ratio.width / ratio.height == 2.0, "a fixed shape");
  w.setFixedAspectRatio(0.0f);
  ratio = sizeOf(w.ns(), "contentAspectRatio");
  std::printf("       freed, AppKit has %g:%g\n", ratio.width, ratio.height);
  check(ratio.width == 0.0 && ratio.height == 0.0, "and free of it again");
}

static void closing() {
  std::printf("\n-- closing --\n");
  TestWindow w;
  w.setVisible(true);
  msg<void>(w.ns(), sel("performClose:"), (id) nullptr);
  check(w.closes == 1 && w.isWindowVisible(), "the close box asks, and closes nothing");
  for (int i = 0; i < 20; ++i) {
    auto* gone = new DocumentWindow("Goes", Colour(), DocumentWindow::allButtons);
    gone->setWindowAlpha(0.0f);
    bool went = false;
    gone->onCloseButtonPressed = [&] {
      delete gone;
      went = true;
    };
    gone->setVisible(true);
    id pool = msg<id>(msg<id>(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
    msg<void>((id) gone->getWindowHandle(), sel("performClose:"), (id) nullptr);
    msg<void>(pool, sel("drain"));
    if (i == 0) check(went, "a window deleted by its close box");
    else if (!went) check(false, "and again");
  }
  pump();
  check(TopLevelWindow::getNumTopLevelWindows() == 1, "and twenty of them");
}

static void drawnBar() {
  std::printf("\n-- a drawn title bar --\n");
  TestWindow w;
  w.setResizable(true, false);
  w.setUsingNativeTitleBar(false);
  w.setWindowBounds(Rect(100, 100, 400, 300));
  w.setVisible(true);
  check(msg<BOOL>(w.ns(), sel("canBecomeKeyWindow")), "a window with no frame can have the keyboard");
  mouse(w, 1, Point(60, 10));
  mouse(w, 6, Point(100, 30));
  print("dragged by 40,20", w.getWindowBounds());
  check(same(w.getWindowBounds(), 140, 120, 400, 300), "dragged by its bar");
  mouse(w, 6, Point(70, 20)); // from where it now is
  check(same(w.getWindowBounds(), 150, 130, 400, 300), "and on");
  mouse(w, 2, Point(60, 10));
  mouse(w, 1, Point(2, 200));
  mouse(w, 6, Point(-38, 200));
  mouse(w, 2, Point(2, 200));
  print("left edge by -40", w.getWindowBounds());
  check(same(w.getWindowBounds(), 110, 130, 440, 300), "its left edge dragged, the right one stays");
  Widget* close = w.getCloseButton();
  const Point at = close ? close->localToRoot(close->localBounds().centre()) : Point();
  mouse(w, 1, at);
  mouse(w, 2, at);
  pump();
  check(w.closes == 1, "its close button");
}

static void active() {
  std::printf("\n-- the active one --\n");
  TestWindow w;
  w.setVisible(true);
  pump();
  const int before = w.turns;
  id centre = msg<id>(cls("NSNotificationCenter"), sel("defaultCenter"));
  auto post = [&](const char* name) {
    reinterpret_cast<void (*)(id, SEL, id, id)>(objc_msgSend)(centre, sel("postNotificationName:object:"),
                                                              nsax::string(name), w.ns());
  };
  post("NSWindowDidResignKeyNotification");
  post("NSWindowDidBecomeKeyNotification");
  post("NSWindowDidResignKeyNotification");
  check(w.turns >= before + 2, "told when it gets the keyboard and when it loses it");
}

int run() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── desktop windows, macOS ──\n");
  id pool = msg<id>(msg<id>(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
  id screens = msg<id>(cls("NSScreen"), sel("screens"));
  if (!screens || msg<unsigned long>(screens, sel("count")) == 0) {
    std::printf("  ---- SKIPPED: no desktop to be a window on ----\n");
    return 0;
  }
  msg<BOOL>(msg<id>(cls("NSApplication"), sel("sharedApplication")), sel("setActivationPolicy:"), 2l);
  MessageManager::getInstance()->setCurrentThreadAsMessageThread();
  shown();
  maximised();
  sizes();
  closing();
  drawnBar();
  active();
  msg<void>(pool, sel("drain"));
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE DESKTOP WINDOW TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}

} // namespace gfx
} // namespace sonore

int main() { return sonore::gfx::run(); }

#endif
