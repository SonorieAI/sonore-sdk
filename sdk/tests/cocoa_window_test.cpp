// SPDX-License-Identifier: Apache-2.0
// The Cocoa window, driven on a Mac.
//
// The mirror of native_window_test.cpp and x11_window_test.cpp. AppKit is the
// real one: a real window that is never put on the screen, real NSEvents handed
// to the view, and the pixels read back from what AppKit had it draw. The two
// popups are real windows too, placed well off every screen.
//
// It skips loudly where there is no desktop to be a window on.
#include <cstdio>

#if !defined(__APPLE__)
int main() {
  std::printf("── cocoa window ──\n  ---- SKIPPED: not a Mac ----\n");
  return 0;
}
#else

#include <sonore/gfx/external_drag.h>
#include <sonore/gfx/native_editor.h>
#include <sonore/gfx/text_editor.h>
#include <sonore/gfx/vblank.h>
#include <sonore/gfx/window_cocoa.h>

#include <cmath>
#include <memory>
#include <string>
#include <vector>

using namespace sonore::gfx;
using cocoa::cls;
using cocoa::msg;
using Rect2 = cocoa::CGRect2;
using Point2 = cocoa::CGPoint2;

// Declared here: Apple's header brings a Point and a Rect of its own.
extern "C" void* CGEventCreateScrollWheelEvent(void* source, uint32_t units, uint32_t wheels, int32_t wheel1, ...);
extern "C" void CGEventSetLocation(void* event, cocoa::CGPoint2 location);
extern "C" void CFRelease(const void* object);

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static SEL sel(const char* name) { return sel_registerName(name); }
static id text(const char* utf8) { return nsax::string(utf8); }

/** The test's own way of asking for a rectangle, so that a wrong one in the
 *  header is not measured with itself. */
static Rect2 rectOf(id target, const char* selector) {
#if defined(__x86_64__)
  Rect2 out{};
  reinterpret_cast<void (*)(Rect2*, id, SEL)>(objc_msgSend_stret)(&out, target, sel(selector));
  return out;
#else
  return reinterpret_cast<Rect2 (*)(id, SEL)>(objc_msgSend)(target, sel(selector));
#endif
}

/** Green in its top left corner, red above the middle, blue below it. */
struct Flag : Component {
  Point down{-1.0f, -1.0f};
  int downs = 0, menus = 0, keys = 0, drops = 0, clicks = 0;
  KeyPress lastKey;
  bool takesKeys = true, ctrl = false;
  std::vector<std::string> files;
  std::function<void()> onDown;
  Flag() { setWantsKeyboardFocus(true); }
  void paint(Graphics& g) override {
    const Rect b = localBounds();
    g.setColour(Colour(255, 0, 0));
    g.fillRect(Rect(0.0f, 0.0f, b.w, b.h * 0.5f));
    g.setColour(Colour(0, 0, 255));
    g.fillRect(Rect(0.0f, b.h * 0.5f, b.w, b.h * 0.5f));
    g.setColour(Colour(0, 255, 0));
    g.fillRect(Rect(0.0f, 0.0f, 20.0f, 20.0f));
  }
  void mouseDown(const MouseEvent& e) override {
    ++downs;
    clicks = e.clickCount;
    down = e.position;
    ctrl = e.ctrlDown;
    if (onDown) onDown();
  }
  void contextMenu(const MouseEvent&) override { ++menus; }
  bool keyPressed(const KeyPress& k) override {
    ++keys;
    lastKey = k;
    return takesKeys;
  }
  bool isInterestedInFileDrag(const std::vector<std::string>&) override { return true; }
  void filesDropped(const std::vector<std::string>& f, Point) override {
    ++drops;
    files = f;
  }
};

/** A window with a plain view in it, which is what a host hands over. */
struct Host {
  id window = nullptr, view = nullptr;
  Host(double w, double h) {
    using Init = id (*)(id, SEL, Rect2, unsigned long, unsigned long, BOOL);
    window = reinterpret_cast<Init>(objc_msgSend)(
        msg<id>(cls("NSWindow"), sel("alloc")), sel("initWithContentRect:styleMask:backing:defer:"),
        Rect2{{100.0, 100.0}, {w, h}}, 1ul | 8ul, 2ul, NO);
    msg<void>(window, sel("setReleasedWhenClosed:"), (BOOL) NO);
    view = msg<id>(window, sel("contentView"));
  }
  ~Host() { msg<void>(window, sel("release")); }
  void resize(double w, double h) const {
    reinterpret_cast<void (*)(id, SEL, cocoa::CGSize2)>(objc_msgSend)(
        window, sel("setContentSize:"), cocoa::CGSize2{w, h});
  }
  id mouse(unsigned long type, double x, double y, unsigned long flags = 0, long clicks = 1) const {
    using Make = id (*)(id, SEL, unsigned long, Point2, unsigned long, double, long, id, long, long,
                        float);
    return reinterpret_cast<Make>(objc_msgSend)(
        cls("NSEvent"),
        sel("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:"
            "clickCount:pressure:"),
        type, Point2{x, y}, flags, 0.0, msg<long>(window, sel("windowNumber")), nullptr, 0l,
        clicks, 1.0f);
  }
  id key(const char* characters, const char* plain, unsigned long flags = 0,
         unsigned short code = 0) const {
    using Make = id (*)(id, SEL, unsigned long, Point2, unsigned long, double, long, id, id, id,
                        BOOL, unsigned short);
    return reinterpret_cast<Make>(objc_msgSend)(
        cls("NSEvent"),
        sel("keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:"
            "charactersIgnoringModifiers:isARepeat:keyCode:"),
        10ul, Point2{0.0, 0.0}, flags, 0.0, msg<long>(window, sel("windowNumber")), nullptr,
        text(characters), text(plain), NO, code);
  }
};

/** What AppKit gets when it asks the view to draw itself. */
struct Picture {
  id rep = nullptr;
  double across = 1.0;
  explicit Picture(id view) {
    const Rect2 all = rectOf(view, "bounds");
    using Make = id (*)(id, SEL, Rect2);
    rep = reinterpret_cast<Make>(objc_msgSend)(
        view, sel("bitmapImageRepForCachingDisplayInRect:"), all);
    using Draw = void (*)(id, SEL, Rect2, id);
    reinterpret_cast<Draw>(objc_msgSend)(view, sel("cacheDisplayInRect:toBitmapImageRep:"), all,
                                         rep);
    if (all.size.width > 0.0) across = (double) msg<long>(rep, sel("pixelsWide")) / all.size.width;
  }
  /** 'r', 'g', 'b', or '.' for anything else. */
  char at(double x, double y) const {
    id c = msg<id>(rep, sel("colorAtX:y:"), (long) (x * across), (long) (y * across));
    if (!c) return '.';
    const double r = msg<double>(c, sel("redComponent")), g = msg<double>(c, sel("greenComponent")),
                 b = msg<double>(c, sel("blueComponent"));
    // Loosely: the screen's own colours are not quite these.
    if (r > 0.6 && g < 0.5 && b < 0.5) return 'r';
    if (g > 0.6 && r < 0.6 && b < 0.6) return 'g';
    if (b > 0.6 && r < 0.5 && g < 0.5) return 'b';
    return '.';
  }
};

static void runLoop(const char* mode, double seconds) {
  id loop = msg<id>(cls("NSRunLoop"), sel("currentRunLoop"));
  id until = msg<id>(cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), seconds);
  while (msg<double>(until, sel("timeIntervalSinceNow")) > 0.0)
    msg<BOOL>(loop, sel("runMode:beforeDate:"), text(mode), until);
}

static void testPicture() {
  std::printf("\n-- the picture --\n");
  Host host(300.0, 200.0);
  Flag flag;
  NativeWindowCocoa peer;
  check(peer.open(host.view, flag, 300, 200), "it opens in a view of the host's");
  id view = (id) peer.handle();
  {
    const Picture p(view);
    check(p.at(10, 10) == 'g' && p.at(150, 40) == 'r' && p.at(150, 160) == 'b' &&
              p.at(10, 190) == 'b',
          "the top of the picture is at the top");
  }
  // The host drags its own window bigger. Nobody calls setSize.
  host.resize(400.0, 260.0);
  check(peer.logicalWidth() == 400.0f && peer.logicalHeight() == 260.0f &&
            flag.bounds().w == 400.0f && flag.bounds().h == 260.0f,
        "a host that resizes its window resizes what is in it");
  {
    const Picture p(view);
    check(p.at(10, 10) == 'g' && p.at(390, 100) == 'r' && p.at(390, 250) == 'b',
          "and it is painted to the new edges");
  }
  peer.setSize(320, 220);
  check(peer.logicalWidth() == 320.0f && rectOf(view, "frame").size.width == 320.0,
        "setSize does both");
  // What a host says about scale is not what a Mac measures a window in.
  const float scale = peer.scale();
  peer.setScale(3.0f);
  check(peer.scale() == scale && peer.logicalWidth() == 320.0f,
        "a host's scale changes nothing: Cocoa has its own");
  int x = 0, y = 0;
  peer.desktopOrigin(&x, &y);
  check(x == 100, "it knows where on the desk it is");
  peer.close();
  check(msg<unsigned long>(msg<id>(host.view, sel("subviews")), sel("count")) == 0,
        "and closed, it is gone from the host's view");
}

/** Counts a press that ended off the component, which is no click. */
struct HeldPad : Component {
  int downs = 0, ups = 0;
  bool inside = true;
  void mouseDown(const MouseEvent&) override { ++downs; }
  void mouseUp(const MouseEvent& e) override {
    ++ups;
    inside = localBounds().contains(e.position);
  }
};

static void testHiddenWhileHeld() {
  std::printf("\n-- hidden with the button down --\n");
  Host host(300.0, 200.0);
  HeldPad page;
  NativeWindowCocoa peer;
  peer.open(host.view, page, 300, 200);
  id view = (id) peer.handle();
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0));
  check(std::fabs(peer.lastMousePosition().x - 30.0f) < 1.0f && std::fabs(peer.lastMousePosition().y - 10.0f) < 1.0f,
        "a press with no move before it says where the pointer is");
  peer.setVisible(false);
  check(page.downs == 1 && page.ups == 1 && !page.inside, "the press is over, and is not a click");
  peer.setVisible(true);
  msg<void>(view, sel("mouseUp:"), host.mouse(2, 30.0, 190.0));
  check(page.ups == 1, "and over once");
}

static void testMouse() {
  std::printf("\n-- the mouse --\n");
  Host host(300.0, 200.0);
  Flag flag;
  NativeWindowCocoa peer;
  peer.open(host.view, flag, 300, 200);
  id view = (id) peer.handle();
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0));
  check(flag.downs == 1 && flag.down.x == 30.0f && flag.down.y == 10.0f,
        "a click ten from the top of the window is ten from the top");
  msg<void>(view, sel("mouseUp:"), host.mouse(2, 30.0, 190.0));
  msg<void>(view, sel("rightMouseDown:"), host.mouse(3, 30.0, 190.0));
  check(flag.menus == 1 && flag.downs == 1, "the right button asks for a menu");
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0, 1ul << 18));
  check(flag.menus == 2 && flag.downs == 1, "and so does Control and a click");
  int asked = 0;
  peer.router()->onPressFirst = [&](Component*) { return ++asked > 0; };
  msg<void>(view, sel("rightMouseDown:"), host.mouse(3, 30.0, 190.0, 1ul << 18));
  check(asked == 0 && flag.menus == 3, "the right button is not offered to the host first, whatever is held");
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0, 1ul << 18));
  check(asked == 1 && flag.menus == 3, "Control and a click is, being the left button");
  peer.router()->onPressFirst = nullptr;
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0, 0, 3));
  check(flag.downs == 2 && flag.clicks == 3, "the third click in a row is a third");
  msg<void>(view, sel("mouseUp:"), host.mouse(2, 30.0, 190.0));

  // The pointer goes to the host and comes back, and the host has its own.
  flag.setCursor(MouseCursor::Pointing);
  const auto current = [] { return msg<id>(cls("NSCursor"), sel("currentCursor")); };
  id hand = msg<id>(cls("NSCursor"), sel("pointingHandCursor"));
  id arrow = msg<id>(cls("NSCursor"), sel("arrowCursor"));
  msg<void>(view, sel("mouseMoved:"), host.mouse(5, 40.0, 100.0));
  check(current() == hand, "over a control the pointer is a hand");
  msg<void>(view, sel("mouseExited:"), host.mouse(5, 400.0, 100.0));
  check(current() == arrow, "and it is not left like that over the host");
  msg<void>(arrow, sel("set"));
  msg<void>(view, sel("mouseMoved:"), host.mouse(5, 40.0, 100.0));
  check(current() == hand, "and it is a hand again the next time");

  // A click that closes the editor it is in.
  flag.onDown = [&] { peer.close(); };
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0));
  check(!peer.isOpen(), "a click may close the window it is in");
}

static void testKeys() {
  std::printf("\n-- the keyboard --\n");
  constexpr unsigned long kCommand = 1ul << 20;
  Host host(300.0, 200.0);
  Component page;
  TextEditor field;
  field.setBounds({10.0f, 10.0f, 200.0f, 24.0f});
  page.addChild(&field);
  NativeWindowCocoa peer;
  peer.open(host.view, page, 300, 200);
  id view = (id) peer.handle();
  msg<BOOL>(host.window, sel("makeFirstResponder:"), view);
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 180.0));
  msg<void>(view, sel("mouseUp:"), host.mouse(2, 30.0, 180.0));
  msg<void>(view, sel("keyDown:"), host.key("a", "a"));
  msg<void>(view, sel("keyDown:"), host.key("\xc3\xa9", "\xc3\xa9"));
  check(field.getText() == "a\xc3\xa9", "what is typed is in the field");
  msg<void>(view, sel("keyDown:"), host.key("\xef\x9c\x84", "\xef\x9c\x84")); // F1
  check(field.getText() == "a\xc3\xa9", "F1 is not a letter");
  msg<void>(view, sel("keyDown:"), host.key("\xf0\x9f\x8e\xb9", "\xf0\x9f\x8e\xb9"));
  check(field.getText() == "a\xc3\xa9\xf0\x9f\x8e\xb9", "a character of two halves is one");

  // Command and a letter is offered to the views before the menus: AppKit does
  // the walking, from the window down.
  field.setText("abc");
  field.selectAll();
  check(msg<BOOL>(host.window, sel("performKeyEquivalent:"), host.key("x", "x", kCommand)) == YES &&
            field.getText().empty(),
        "Command-X cuts, and is not left to the host's Edit menu");
  // A field's own shortcuts are its own only while the keyboard is on it.
  field.setText("abc");
  field.selectAll();
  msg<BOOL>(host.window, sel("makeFirstResponder:"), (id) nullptr);
  check(msg<BOOL>(host.window, sel("performKeyEquivalent:"), host.key("x", "x", kCommand)) == NO &&
            field.getText() == "abc",
        "but not while the keyboard is the host's");
  peer.close();

  Flag flag;
  flag.takesKeys = false;
  peer.open(host.view, flag, 300, 200);
  view = (id) peer.handle();
  msg<BOOL>(host.window, sel("makeFirstResponder:"), view);
  peer.router()->setFocus(&flag);
  check(msg<BOOL>(host.window, sel("performKeyEquivalent:"), host.key("s", "s", kCommand)) == NO &&
            flag.keys == 1,
        "one that nothing here wants is the host's");

  // A layout with no Latin letters: Command makes the key what it is on one that
  // has, as the system's own menus have it. The key C is on is \u0441 there.
  msg<BOOL>(host.window, sel("performKeyEquivalent:"), host.key("c", "\xd1\x81", kCommand, 8));
  check(flag.lastKey.character == 'c' && flag.lastKey.ctrlDown,
        "Command-C is Command-C on a Russian keyboard");

  // The pointer's Command is what adds to a selection, as Control is elsewhere.
  flag.ctrl = false;
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 190.0, kCommand));
  check(flag.downs > 0 && flag.ctrl, "Command and a click is ctrlDown, and the left button");
}

static void testClock() {
  std::printf("\n-- the clock --\n");
  Host host(300.0, 200.0);
  Flag flag;
  NativeWindowCocoa peer;
  int ticks = 0;
  peer.onTick = [&] { ++ticks; };
  peer.open(host.view, flag, 300, 200);
  // Waited for, up to ten seconds: a busy machine is late, and that is not this.
  const auto four = [&](const char* mode) {
    ticks = 0;
    for (int i = 0; i < 100 && ticks < 4; ++i) runLoop(mode, 0.1);
    return ticks >= 4;
  };
  check(four("kCFRunLoopDefaultMode"), "it ticks");
  check(four("NSEventTrackingRunLoopMode"), "and while the host is having one of its own controls dragged");
  // An Audio Unit's host closes an editor by taking its view away.
  id view = msg<id>((id) peer.handle(), sel("retain"));
  msg<void>(view, sel("removeFromSuperview"));
  ticks = 0;
  runLoop("kCFRunLoopDefaultMode", 0.3);
  const int away = ticks;
  msg<void>(host.view, sel("addSubview:"), view);
  msg<void>(view, sel("release"));
  check(away == 0 && four("kCFRunLoopDefaultMode"), "not while it is in no window, and again once it is");
  ticks = 0;
  peer.onTick = [&] { ++ticks; peer.close(); };
  for (int i = 0; i < 100 && ticks == 0; ++i) runLoop("kCFRunLoopDefaultMode", 0.1);
  runLoop("kCFRunLoopDefaultMode", 0.2);
  check(ticks == 1 && !peer.isOpen(), "a tick may close the window, and is the last");
}

static id g_board = nullptr;
static id dragBoard(id, SEL) { return g_board; }
static Point2 dragPlace(id, SEL) { return {150.0, 50.0}; }

static void testFiles() {
  std::printf("\n-- files --\n");
  Class dragClass = objc_allocateClassPair((Class) cls("NSObject"), "SonoreTestDrag", 0);
  class_addMethod(dragClass, sel("draggingPasteboard"), (IMP) dragBoard, "@@:");
  class_addMethod(dragClass, sel("draggingLocation"), (IMP) dragPlace, "{CGPoint=dd}@:");
  objc_registerClassPair(dragClass);
  id drag = msg<id>(msg<id>((id) dragClass, sel("alloc")), sel("init"));
  g_board = msg<id>(cls("NSPasteboard"), sel("pasteboardWithUniqueName"));
  id urls = msg<id>(cls("NSMutableArray"), sel("array"));
  const char* const names[] = {"/tmp/one.wav", "/tmp/caf\xc3\xa9 two.wav"};
  for (const char* n : names)
    msg<void>(urls, sel("addObject:"), msg<id>(cls("NSURL"), sel("fileURLWithPath:"), text(n)));
  msg<long>(g_board, sel("clearContents"));
  msg<BOOL>(g_board, sel("writeObjects:"), urls);

  Host host(300.0, 200.0);
  Flag flag;
  NativeWindowCocoa peer;
  peer.open(host.view, flag, 300, 200);
  id view = (id) peer.handle();
  check(msg<unsigned long>(view, sel("draggingEntered:"), drag) == 1ul, "a file is welcome");
  check(msg<BOOL>(view, sel("performDragOperation:"), drag) == YES && flag.files.size() == 2 &&
            flag.files[0] == names[0],
        "and two of them arrive, as paths");
  msg<void>(g_board, sel("releaseGlobally"));
  msg<void>(drag, sel("release"));
}

struct Note : Component, TextDragAndDropTarget {
  int enters = 0, moves = 0, exits = 0, drops = 0;
  Point at{0.0f, 0.0f};
  std::string got;
  std::function<void()> onDrop;
  TextDragAndDropTarget* asTextDragAndDropTarget() override { return this; }
  bool isInterestedInTextDrag(const std::string& t) override { return t != "no"; }
  void textDragEnter(const std::string&, Point) override { ++enters; }
  void textDragMove(const std::string&, Point p) override {
    ++moves;
    at = p;
  }
  void textDragExit(const std::string&) override { ++exits; }
  void textDropped(const std::string& t, Point p) override {
    ++drops;
    got = t;
    at = p;
    if (onDrop) onDrop();
  }
};

static void testTextDrop() {
  std::printf("\n-- text dropped --\n");
  id drag = msg<id>(msg<id>((id) objc_getClass("SonoreTestDrag"), sel("alloc")), sel("init"));
  g_board = msg<id>(cls("NSPasteboard"), sel("pasteboardWithUniqueName"));
  const auto put = [](const char* words) {
    msg<long>(g_board, sel("clearContents"));
    msg<BOOL>(g_board, sel("writeObjects:"), msg<id>(cls("NSArray"), sel("arrayWithObject:"), text(words)));
  };
  Host host(300.0, 200.0);
  Component tree;
  Note note;
  note.setBounds({100.0f, 100.0f, 200.0f, 100.0f}); // the drag is at 150, 150 from the top
  tree.addChild(&note);
  std::unique_ptr<NativeWindowCocoa> peer(new NativeWindowCocoa());
  peer->open(host.view, tree, 300, 200);
  id view = (id) peer->handle();
  put("C\xe2\x99\xaf minor");
  check(msg<unsigned long>(view, sel("draggingEntered:"), drag) == 1ul && note.enters == 1, "text is welcome");
  check(msg<unsigned long>(view, sel("draggingUpdated:"), drag) == 1ul && note.enters == 1 && note.moves == 2,
        "asked about again at every move, and entered once");
  check(note.at.x == 50.0f && note.at.y == 50.0f, "at its place in the component");
  msg<void>(view, sel("draggingExited:"), drag);
  check(note.exits == 1 && note.drops == 0, "it may leave");
  msg<unsigned long>(view, sel("draggingEntered:"), drag);
  check(msg<BOOL>(view, sel("performDragOperation:"), drag) == YES && note.got == "C\xe2\x99\xaf minor" &&
            note.enters == note.exits,
        "or be let go");
  put("no");
  check(msg<unsigned long>(view, sel("draggingEntered:"), drag) == 0ul &&
            msg<BOOL>(view, sel("performDragOperation:"), drag) == NO && note.drops == 1,
        "what the target does not want is refused");
  put("the last");
  note.onDrop = [&] { peer.reset(); };
  msg<unsigned long>(view, sel("draggingEntered:"), drag);
  msg<BOOL>(view, sel("performDragOperation:"), drag);
  check(note.drops == 2 && !peer, "a drop may close the window");
  msg<void>(g_board, sel("releaseGlobally"));
  msg<void>(drag, sel("release"));
}

static void testRefresh() {
  std::printf("\n-- the display's refresh --\n");
  const double rate = VBlankAttachment::displayRefreshRate();
  Host host(300.0, 200.0);
  Component tree, nowhere;
  NativeWindowCocoa peer;
  peer.open(host.view, tree, 300, 200);
  const auto run = [](double seconds) {
    msg<void>(msg<id>(cls("NSRunLoop"), sel("currentRunLoop")), sel("runUntilDate:"),
              msg<id>(cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), seconds));
  };
  const auto asleep = reinterpret_cast<unsigned (*)(unsigned)>(dlsym(RTLD_DEFAULT, "CGDisplayIsAsleep"));
  const auto mainDisplay = reinterpret_cast<unsigned (*)()>(dlsym(RTLD_DEFAULT, "CGMainDisplayID"));
  int fired = 0, elsewhere = 0;
  double first = 0.0, last = 0.0;
  bool forwards = true;
  std::unique_ptr<VBlankAttachment> once;
  int onces = 0;
  {
    VBlankAttachment here(&tree, [&](double stamp) {
      if (fired == 0) first = stamp;
      else forwards = forwards && stamp > last;
      last = stamp;
      ++fired;
    });
    VBlankAttachment there(&nowhere, [&](double) { ++elsewhere; });
    once.reset(new VBlankAttachment(&tree, [&](double) {
      ++onces;
      once.reset();
    }));
    check(std::string(VBlankAttachment::backendName()) == "cvdisplaylink", "the display is listened to");
    run(1.0);
    std::printf("       %d in a second, of a display at %.1f Hz\n", fired, rate);
    if (fired == 0 && asleep && mainDisplay && asleep(mainDisplay())) {
      std::printf("  ---- SKIPPED: the display is asleep ----\n");
      once.reset();
      return;
    }
    // A machine with other work misses some, and never has more than there are.
    check(fired > rate * 0.4 && fired < rate * 1.2, "once for every refresh");
    check(forwards && last - first > 0.5 && last - first < 1.5, "its time in seconds, and forwards");
    check(elsewhere == 0, "not for a component in no window");
    check(onces == 1, "one that ends itself is called once");
    peer.close();
    const int before = fired;
    run(0.2);
    check(fired == before, "nor once the window has closed");
  }
  check(std::string(VBlankAttachment::backendName()) == "none", "and with nobody left it stops");
  const int before = fired;
  run(0.1);
  check(fired == before, "one still on its way finds nobody");
}

/** Drags its files, or its text, out of the window on the first move. */
struct ClipSource : Component {
  std::vector<std::string> files;
  std::string words;
  int calls = 0, ups = 0;
  bool began = false, taken = false;
  void mouseDrag(const MouseEvent&) override {
    if (began) return;
    const auto finished = [this](bool t) { ++calls; taken = t; };
    began = words.empty() ? performExternalDragDropOfFiles(files, finished)
                          : performExternalDragDropOfText(words, finished);
  }
  void mouseUp(const MouseEvent&) override { ++ups; }
};

// The session itself is caught here. A real one follows the pointer of
// whoever is at this Mac, and lets go of the files over what they have open.
static id g_items = nullptr, g_dragSource = nullptr;
static id caughtSession(id self, SEL, id items, id event, id source) {
  g_items = msg<id>(items, sel("retain"));
  g_dragSource = source;
  return event ? self : nullptr;
}

static void testDragOut() {
  std::printf("\n-- files and text dragged out --\n");
  const std::string one = "/tmp/sonore drag \xe2\x99\xab 1.mid", two = "/tmp/sonore drag 2.wav";
  for (const std::string& path : {one, two})
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) std::fclose(f);

  Host host(300.0, 200.0);
  for (int round = 0; round < 3; ++round) {
    Component tree;
    ClipSource source;
    tree.addChild(&source);
    source.setBounds({0, 0, 300, 200});
    if (round == 1) source.words = "h\xc3\xa9llo";
    else source.files = {one, two};
    auto peer = std::make_unique<NativeWindowCocoa>();
    peer->open(host.view, tree, 300, 200);
    source.setBounds({0, 0, 300, 200});
    id view = (id) peer->handle();
    class_replaceMethod(object_getClass(view), sel("beginDraggingSessionWithItems:event:source:"),
                        (IMP) caughtSession, "@@:@@@");
    g_items = g_dragSource = nullptr;
    msg<void>(view, sel("mouseDown:"), host.mouse(1, 50.0, 50.0, 0));
    msg<void>(view, sel("mouseDragged:"), host.mouse(6, 70.0, 60.0, 0));
    check(source.began && g_items && g_dragSource, "the drag is handed to the system");
    if (!g_items) continue;
    check(source.ups == 1 && peer->router() && !peer->router()->captured(), "the component's own gesture is over, once");
    const unsigned long count = msg<unsigned long>(g_items, sel("count"));
    // What a program it is dropped on would read.
    id board = msg<id>(cls("NSPasteboard"), sel("pasteboardWithUniqueName"));
    id writers = msg<id>(cls("NSMutableArray"), sel("array"));
    bool seen = true;
    for (unsigned long i = 0; i < count; ++i) {
      id item = msg<id>(g_items, sel("objectAtIndex:"), i);
      msg<void>(writers, sel("addObject:"), msg<id>(item, sel("item")));
      const Rect2 frame = rectOf(item, "draggingFrame");
      seen = seen && frame.size.width == 32.0 && frame.origin.x > 40.0 && frame.origin.x < 80.0 &&
             msg<id>(item, sel("imageComponents")) != nullptr;
    }
    msg<long>(board, sel("clearContents"));
    msg<BOOL>(board, sel("writeObjects:"), writers);
    check(seen, "each is under the pointer, with a picture");
    if (round != 1) {
      id list = msg<id>(board, sel("propertyListForType:"), text("NSFilenamesPboardType"));
      const bool both = list && msg<unsigned long>(list, sel("count")) == 2ul;
      check(both && one == msg<const char*>(msg<id>(list, sel("objectAtIndex:"), 0ul), sel("UTF8String")) &&
                two == msg<const char*>(msg<id>(list, sel("objectAtIndex:"), 1ul), sel("UTF8String")),
            "two files by their names, one with a note in it");
    } else {
      id words = msg<id>(board, sel("stringForType:"), text("public.utf8-plain-text"));
      check(words && source.words == msg<const char*>(words, sel("UTF8String")), "text as text");
    }
    msg<void>(board, sel("releaseGlobally"));
    check(msg<unsigned long>(g_dragSource, sel("draggingSession:sourceOperationMaskForDraggingContext:"),
                             (id) nullptr, 0l) == 1ul,
          "offered as a copy");
    if (round == 2) peer->close(); // the editor closed while it was on its way
    check(source.calls == 0, "nothing is said until it ends");
    msg<void>(g_dragSource, sel("draggingSession:endedAtPoint:operation:"), (id) nullptr, Point2{900.0, 500.0},
              round == 1 ? 0ul : 1ul);
    check(source.calls == 1 && source.taken == (round != 1), "then whether it was taken, once");
    msg<void>(g_items, sel("release"));
  }
  {
    // One that was a drag inside the window first, over a row of its list.
    struct Listed : ClipSource {
      void mouseDrag(const MouseEvent& e) override {
        MouseRouter* r = routerFor(this);
        if (r && !r->isDragging() && !began) r->startDrag("clip", this, e.rootPosition);
        else ClipSource::mouseDrag(e);
      }
    } listed;
    struct Row : Component {
      int exits = 0, drops = 0;
      bool isInterestedInDrag(const DragSource&) override { return true; }
      void itemDragExit(const DragSource&) override { ++exits; }
      void itemDropped(const DragSource&, Point) override { ++drops; }
    } row;
    Component tree;
    listed.words = "clip";
    tree.addChild(&listed);
    tree.addChild(&row);
    NativeWindowCocoa peer;
    peer.open(host.view, tree, 300, 200);
    listed.setBounds({0, 0, 100, 200});
    row.setBounds({100, 0, 200, 200});
    id view = (id) peer.handle();
    g_items = g_dragSource = nullptr;
    msg<void>(view, sel("mouseDown:"), host.mouse(1, 50.0, 50.0, 0));
    msg<void>(view, sel("mouseDragged:"), host.mouse(6, 150.0, 60.0, 0));
    msg<void>(view, sel("mouseDragged:"), host.mouse(6, 160.0, 60.0, 0));
    check(g_dragSource && row.exits == 1 && row.drops == 0 && listed.ups == 1,
          "a drag inside the window that goes out of it is not dropped where it was");
    if (g_dragSource)
      msg<void>(g_dragSource, sel("draggingSession:endedAtPoint:operation:"), (id) nullptr, Point2{900.0, 500.0}, 0ul);
    if (g_items) msg<void>(g_items, sel("release"));
    peer.close();
    tree.removeChild(&listed);
    tree.removeChild(&row);
  }
  int calls = 0;
  const auto counted = [&](bool) { ++calls; };
  check(!performExternalDragDropOfFiles({one}, counted) && !performExternalDragDropOfText("x", counted) && calls == 0,
        "with no button down there is no drag");
  std::remove(one.c_str());
  std::remove(two.c_str());
}

static void testPopup() {
  std::printf("\n-- a popup --\n");
  id centre = msg<id>(cls("NSNotificationCenter"), sel("defaultCenter"));
  for (int round = 0; round < 3; ++round) {
    Flag flag;
    NativeWindowCocoa popup;
    int dismissed = 0;
    popup.onDismissedOutside = [&] { ++dismissed; popup.close(); };
    const bool opened = popup.openPopup(flag, -6000, -5000, 80, 40);
    int x = 0, y = 0;
    popup.desktopOrigin(&x, &y);
    id window = opened ? msg<id>((id) popup.handle(), sel("window")) : (id) nullptr;
    const bool key = window && msg<BOOL>(window, sel("canBecomeKeyWindow")) == YES;
    if (round == 0) {
      check(opened && x == -6000 && y == -5000, "it opens where it was asked to");
      check(key, "and can have the keyboard, which is how it is dismissed");
      const Picture p((id) popup.handle());
      check(p.at(5, 5) == 'g' && p.at(60, 5) == 'r' && p.at(60, 35) == 'b', "the right way up");
    }
    msg<void>(centre, sel("postNotificationName:object:"),
              text("NSWindowDidResignKeyNotification"), window);
    if (round == 0)
      check(dismissed == 1 && !popup.isOpen(), "a click elsewhere closes it");
    // And closed by whoever opened it, which is nobody clicking elsewhere.
    dismissed = 0;
    popup.openPopup(flag, -6000, -5000, 80, 40);
    // It has the keyboard, which AppKit gives nobody in an app that is not in front.
    msg<void>(msg<id>((id) popup.handle(), sel("window")), sel("becomeKeyWindow"));
    popup.close();
    if (round == 0) check(dismissed == 0, "and nothing is said when its owner does");
  }

  // The screens have changed since the editor opened: the list is still one,
  // far from the control and from any screen there is.
  Display before;
  before.bounds = before.workArea = sonore::gfx::Rect(-20000.0f, -20000.0f, 200.0f, 150.0f);
  before.isMain = true;
  Displays::set({before});
  const Rect2 main = rectOf(msg<id>(msg<id>(cls("NSScreen"), sel("screens")), sel("objectAtIndex:"), 0ul), "frame");
  const int x = (int) (main.size.width / 2.0), y = (int) (main.size.height / 2.0);
  PopupMenu menu;
  menu.addItem(1, "Sine");
  PopupWindow after;
  after.show(menu, Font(), (float) x, (float) y, 24.0f, 0.0f, 0.0f, [](int) {});
  Rect2 frame{};
  if (after.isOpen()) frame = rectOf(msg<id>((id) after.handle(), sel("window")), "frame");
  const int atX = (int) frame.origin.x;
  const int atY = (int) (main.origin.y + main.size.height - frame.origin.y - frame.size.height);
  check(after.isOpen() && atX == x && atY == y + 24, "the first menu after the screens change opens under its control");
  after.close();
}

static BOOL g_retina = NO;
static Rect2 backingOf(id, SEL, Rect2 r) {
  const double s = g_retina ? 2.0 : 1.0;
  return {{r.origin.x * s, r.origin.y * s}, {r.size.width * s, r.size.height * s}};
}

/** Two displays of different density, on a machine that has one: AppKit is the
 *  real one but for what a point is worth. */
static void testRetina() {
  std::printf("\n-- a Retina display --\n");
  Method asks = class_getInstanceMethod((Class) cls("NSView"), sel("convertRectToBacking:"));
  IMP real = method_setImplementation(asks, (IMP) backingOf);
  Host host(300.0, 200.0);
  Flag flag;
  NativeWindowCocoa peer;
  // As an Audio Unit's is: made first, put in the host's window afterwards.
  using Init = id (*)(id, SEL, Rect2);
  id container = reinterpret_cast<Init>(objc_msgSend)(
      msg<id>(cls("NSView"), sel("alloc")), sel("initWithFrame:"), Rect2{{0, 0}, {300, 200}});
  peer.open(container, flag, 300, 200);
  g_retina = YES;
  msg<void>(host.view, sel("addSubview:"), container);
  check(peer.bitmap().width() == 600 && peer.logicalWidth() == 300.0f && flag.bounds().w == 300.0f,
        "put in a window that is on one, it is drawn at twice the pixels");
  g_retina = NO;
  msg<void>((id) peer.handle(), sel("viewDidChangeBackingProperties"));
  check(peer.bitmap().width() == 300 && peer.logicalWidth() == 300.0f,
        "and dragged to a plain one, at one again");
  peer.close();
  msg<void>(container, sel("removeFromSuperview"));
  msg<void>(container, sel("release"));
  method_setImplementation(asks, real);
}

static id g_general = nullptr;
static id generalBoard(id, SEL) { return g_general; }

/** The system's clipboard is whoever's machine this is: the real class, and a
 *  board of the test's own in its place. */
static void testClipboard() {
  std::printf("\n-- the clipboard --\n");
  g_general = msg<id>(cls("NSPasteboard"), sel("pasteboardWithUniqueName"));
  Method m = class_getClassMethod((Class) cls("NSPasteboard"), sel("generalPasteboard"));
  IMP real = method_setImplementation(m, (IMP) generalBoard);
  id type = text("public.utf8-plain-text");
  {
    Host host(300.0, 200.0);
    Flag flag;
    NativeWindowCocoa peer;
    peer.open(host.view, flag, 300, 200);
    Clipboard::setText("Caf\xc3\xa9 lead");
  }
  id there = msg<id>(g_general, sel("stringForType:"), type);
  check(there && std::string(msg<const char*>(there, sel("UTF8String"))) == "Caf\xc3\xa9 lead",
        "what is copied is there for other programs, the editor closed or not");
  msg<long>(g_general, sel("clearContents"));
  msg<BOOL>(g_general, sel("setString:forType:"), text("from elsewhere"), type);
  std::string got;
  check(Clipboard::getText(&got) && got == "from elsewhere", "and what they copy can be pasted");
  method_setImplementation(m, real);
  msg<void>(g_general, sel("releaseGlobally"));
}

static void testClosedFromInside() {
  std::printf("\n-- closed from inside --\n");
  struct Page : Component {
    std::function<void()> onWheel;
    bool mouseWheel(const MouseEvent&, float) override {
      if (onWheel) onWheel();
      return true;
    }
  };
  struct Editor {
    Page page; Button close; TextEditor field; NativeWindowCocoa window;
    Editor() { page.addChild(&close); page.addChild(&field); close.setBounds({10.0f, 5.0f, 80.0f, 24.0f}); field.setBounds({10.0f, 100.0f, 200.0f, 24.0f}); }
    ~Editor() { window.close(); page.removeChild(&close); page.removeChild(&field); }
  };
  Host host(300.0, 200.0);
  auto e = std::unique_ptr<Editor>(new Editor());
  check(e->window.open(host.view, e->page, 300, 200), "a window with a Close button");
  e->close.onClick = [&] { e.reset(); };
  id view = (id) e->window.handle();
  msg<id>(view, sel("retain"));
  msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 185.0));
  msg<void>(view, sel("mouseUp:"), host.mouse(2, 30.0, 185.0));
  check(e == nullptr, "which destroys the whole of it");
  msg<void>(view, sel("mouseMoved:"), host.mouse(5, 31.0, 185.0));
  msg<void>(view, sel("release"));
  e.reset(new Editor());
  e->window.open(host.view, e->page, 300, 200);
  e->window.onTick = [&] { e.reset(); };
  view = msg<id>((id) e->window.handle(), sel("retain"));
  msg<void>(view, sel("sonoreTick:"), (id) nullptr);
  check(e == nullptr, "one that its own clock destroys");
  msg<void>(view, sel("release"));
  e.reset(new Editor());
  e->window.open(host.view, e->page, 300, 200);
  view = msg<id>((id) e->window.handle(), sel("retain"));
  msg<BOOL>(host.window, sel("makeFirstResponder:"), view);
  e->window.router()->setFocus(&e->field);
  e->field.onTextChange = [&](const std::string&) { e.reset(); };
  msg<void>(view, sel("keyDown:"), host.key("a", "a"));
  check(e == nullptr, "and one that a letter destroys, through the input method");
  msg<void>(view, sel("release"));

  // A trackpad's scroll is several notches in one event.
  e.reset(new Editor());
  e->window.open(host.view, e->page, 300, 200);
  int notches = 0;
  e->page.onWheel = [&] { ++notches; e.reset(); };
  view = msg<id>((id) e->window.handle(), sel("retain"));
  void* scroll = CGEventCreateScrollWheelEvent(nullptr, 0 /* pixels */, 1, 60);
  // It counts from the top of the screen, and without a window is where it says.
  id screen = msg<id>(msg<id>(cls("NSScreen"), sel("screens")), sel("objectAtIndex:"), 0ul);
  CGEventSetLocation(scroll, Point2{150.0, rectOf(screen, "frame").size.height - 150.0});
  msg<void>(view, sel("scrollWheel:"), msg<id>(cls("NSEvent"), sel("eventWithCGEvent:"), scroll));
  CFRelease(scroll);
  check(e == nullptr && notches == 1, "one that the first notch of a trackpad's scroll destroys");
  msg<void>(view, sel("release"));

  // What an input method was composing is committed by it, or by a click.
  for (const bool click : {false, true}) {
    e.reset(new Editor());
    e->window.open(host.view, e->page, 300, 200);
    view = msg<id>((id) e->window.handle(), sel("retain"));
    msg<BOOL>(host.window, sel("makeFirstResponder:"), view);
    e->window.router()->setFocus(&e->field);
    e->field.onTextChange = [&](const std::string&) {
      if (!e->field.composition().isActive()) e.reset();
    };
    using Mark = void (*)(id, SEL, id, cocoa::NSRange2, cocoa::NSRange2);
    reinterpret_cast<Mark>(objc_msgSend)(view, sel("setMarkedText:selectedRange:replacementRange:"), text("ka"),
                                         cocoa::NSRange2{2, 0}, cocoa::NSRange2{cocoa::kNSNotFound, 0});
    const bool composing = e != nullptr;
    if (click) msg<void>(view, sel("mouseDown:"), host.mouse(1, 30.0, 150.0));
    else msg<void>(view, sel("unmarkText"));
    check(composing && e == nullptr, click ? "one that a click ending a composition destroys"
                                           : "one that the end of a composition destroys");
    msg<void>(view, sel("release"));
  }
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── cocoa window ──\n");
  id pool = msg<id>(msg<id>(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
  id screens = msg<id>(cls("NSScreen"), sel("screens"));
  if (!screens || msg<unsigned long>(screens, sel("count")) == 0) {
    std::printf("  ---- SKIPPED: no desktop to be a window on ----\n");
    return 0;
  }
  id app = msg<id>(cls("NSApplication"), sel("sharedApplication"));
  msg<BOOL>(app, sel("setActivationPolicy:"), 2l); // no Dock icon, and never in front
  testPicture();
  testMouse();
  testHiddenWhileHeld();
  testKeys();
  testClock();
  testFiles();
  testTextDrop();
  testDragOut();
  testRefresh();
  testPopup();
  testRetina();
  testClipboard();
  testClosedFromInside();
  msg<void>(pool, sel("drain"));
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE COCOA WINDOW TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}

#endif
