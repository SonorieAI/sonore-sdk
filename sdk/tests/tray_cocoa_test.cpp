// SPDX-License-Identifier: Apache-2.0
// The menu bar item, and hearing a notification clicked, as AppKit has them.
// The item is hidden before the run loop could show it, and nothing is posted
// from the bundle: macOS would ask whoever is at the Mac to allow it.
#if !defined(__APPLE__)
#include <cstdio>
int main() {
  std::printf("── menu bar item, macOS ──\n  ---- SKIPPED: not a Mac ----\n");
  return 0;
}
#else

#include <sonore/gfx/system_tray.h>
#include <sonore/message_manager.h>

#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>

// Inside it, not a using: AppKit brings the Rect and Point of 1984 with it.
namespace sonore {
namespace gfx {
using detail::tray::nsString;
using detail::tray::objc;
struct NSize {
  double width, height;
};
struct NPoint {
  double x, y;
};

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}
static id cls(const char* name) { return (id) objc_getClass(name); }

struct Tray : SystemTrayIconComponent {
  int clicks = 0, doubles = 0, rights = 0, balloons = 0;
  Tray() {
    onClick = [this] { ++clicks; };
    onDoubleClick = [this] { ++doubles; };
    onRightClick = [this] { ++rights; };
    onBalloonClicked = [this] { ++balloons; };
  }
  id button() const { return objc<id>((id) getNativeHandle(), "button"); }
  void show(const Bitmap& colour, const Bitmap& mask) {
    setIconImage(colour, mask);
    objc<void>((id) getNativeHandle(), "setVisible:", (BOOL) NO);
  }
};

/** `event` becomes the one AppKit is dealing with, and the item's button does
 *  what it does when it is pressed. */
static void press(id button, id event) {
  id app = objc<id>(cls("NSApplication"), "sharedApplication");
  objc<void>(app, "postEvent:atStart:", event, (BOOL) YES);
  id got = objc<id>(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", ~0ull,
                    objc<id>(cls("NSDate"), "distantPast"), nsString("kCFRunLoopDefaultMode"), (BOOL) YES);
  (void) got;
  id now = objc<id>(app, "currentEvent");
  if (!now || objc<unsigned long>(now, "type") != objc<unsigned long>(event, "type"))
    check(false, "the event is the current one");
  objc<BOOL>(app, "sendAction:to:from:", objc<SEL>(button, "action"), objc<id>(button, "target"), button);
}
static id mouse(unsigned long type, long clicks, unsigned long flags = 0) {
  return objc<id>(cls("NSEvent"),
                  "mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:clickCount:pressure:",
                  type, NPoint{0, 0}, flags, 0.0, 0l, (id) nullptr, 0l, clicks, 0.0f);
}
static id space() {
  return objc<id>(cls("NSEvent"),
                  "keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:"
                  "charactersIgnoringModifiers:isARepeat:keyCode:",
                  10ul, NPoint{0, 0}, 0ul, 0.0, 0l, (id) nullptr, nsString(" "), nsString(" "), (BOOL) NO,
                  (unsigned short) 49);
}

static void item() {
  std::printf("\n-- the item --\n");
  Tray tray;
  tray.setIconTooltip("Sonore");
  check(!tray.isInTray(), "not there until it has an image");
  Bitmap wide(72, 36);
  wide.clear(Colour(200, 40, 40));
  tray.show(wide, Bitmap());
  check(tray.isInTray() && tray.button(), "and then it is");
  id image = objc<id>(tray.button(), "image");
  const NSize size = objc<NSize>(image, "size");
  std::printf("       %.0f x %.0f\n", size.width, size.height);
  check(size.width == 36 && size.height == 18, "an image twice as wide as high stays that shape");
  check(!objc<BOOL>(image, "isTemplate"), "in its own colours");
  check(std::string(objc<const char*>(objc<id>(tray.button(), "toolTip"), "UTF8String")) == "Sonore",
        "with the tooltip given before");
  Bitmap mask(36, 36);
  mask.clear(Colour(0, 0, 0));
  tray.setIconImage(wide, mask);
  check(objc<BOOL>(objc<id>(tray.button(), "image"), "isTemplate"), "a mask is tinted by the system");

  press(tray.button(), mouse(2, 1));
  check(tray.clicks == 1, "a click");
  press(tray.button(), mouse(2, 2));
  check(tray.doubles == 1 && tray.clicks == 1, "a double click");
  press(tray.button(), mouse(4, 1));
  press(tray.button(), mouse(2, 1, 1ul << 18));
  check(tray.rights == 2 && tray.clicks == 1, "the right button, and Control and a click");
  press(tray.button(), space());
  check(tray.clicks == 2, "from the keyboard");
  tray.onClick = [] { throw std::runtime_error("the application's"); };
  press(tray.button(), mouse(2, 1));
  check(true, "what the application throws stays in it");
  tray.onClick = [&tray] { tray.removeFromTray(); };
  press(tray.button(), mouse(2, 1));
  check(!tray.isInTray(), "a click may remove it");

  tray.showInfoBubble("Rendered", "");
  Tray other;
  PushNotifications::getInstance()->notificationClicked("sonore-tray-bubble");
  check(tray.balloons == 1 && other.balloons == 0, "its bubble clicked is its own");
  {
    Tray brief;
    brief.showInfoBubble("Rendered", "");
  }
  PushNotifications::getInstance()->notificationClicked("sonore-tray-bubble");
  check(tray.balloons == 1, "and one whose icon has gone is nobody's");
}

// ── A notification clicked ───────────────────────────────────────────────────

static const char* g_identifier = "";
static const char* g_action = "";
static id same(id self, SEL) { return self; }
static id identifierOf(id, SEL) { return nsString(g_identifier); }
static id actionOf(id, SEL) { return nsString(g_action); }

struct Block {
  void* isa;
  int flags, reserved;
  void (*invoke)();
  void* descriptor;
};
static int g_done = 0;
static unsigned long g_options = 0;
static void done(void*) { ++g_done; }
static void doneWith(void*, unsigned long options) {
  ++g_done;
  g_options = options;
}

struct Hears : PushNotifications::Listener {
  std::vector<std::string> clicked;
  void handleNotification(bool, const PushNotifications::Notification& n) override { clicked.push_back(n.identifier); }
};

static void notifications() {
  std::printf("\n-- a notification clicked --\n");
  if (!PushNotifications::isAvailable()) {
    std::printf("  ---- SKIPPED: not in a bundle ----\n");
    return;
  }
  id centre = objc<id>(cls("UNUserNotificationCenter"), "currentNotificationCenter");
  id hosts = objc<id>(objc<id>(cls("NSObject"), "alloc"), "init");
  PushNotifications* push = PushNotifications::getInstance();
  Hears hears;
  objc<void>(centre, "setDelegate:", hosts);
  push->addListener(&hears);
  check(objc<id>(centre, "delegate") == hosts, "a delegate somebody else has set is left alone");
  push->removeListener(&hears);
  objc<void>(centre, "setDelegate:", (id) nullptr);
  push->addListener(&hears);
  id delegate = objc<id>(centre, "delegate");
  check(delegate != nullptr, "where there is none it is ours");
  if (!delegate) return;

  Class response = objc_allocateClassPair((Class) cls("NSObject"), "SonoreTestResponse", 0);
  class_addMethod(response, sel_registerName("notification"), (IMP) &same, "@@:");
  class_addMethod(response, sel_registerName("request"), (IMP) &same, "@@:");
  class_addMethod(response, sel_registerName("identifier"), (IMP) &identifierOf, "@@:");
  class_addMethod(response, sel_registerName("actionIdentifier"), (IMP) &actionOf, "@@:");
  objc_registerClassPair(response);
  id sent = objc<id>(objc<id>((id) response, "alloc"), "init");
  Block block{dlsym(RTLD_DEFAULT, "_NSConcreteStackBlock"), 0, 0, reinterpret_cast<void (*)()>(&done), nullptr};
  Block with = block;
  with.invoke = reinterpret_cast<void (*)()>(&doneWith);
  const char* clicked = "userNotificationCenter:didReceiveNotificationResponse:withCompletionHandler:";

  g_identifier = "render-3";
  g_action = "com.apple.UNNotificationDefaultActionIdentifier";
  std::thread([&] { objc<void>(delegate, clicked, centre, sent, (void*) &block); }).join();
  check(g_done == 1 && hears.clicked.empty(), "the system is answered at once, on its own thread");
  MessageManager::getInstance()->runDispatchLoopUntil(60);
  check(hears.clicked == std::vector<std::string>{"render-3"}, "and the click is heard on the message thread");
  g_action = "com.apple.UNNotificationDismissActionIdentifier";
  objc<void>(delegate, clicked, centre, sent, (void*) &block);
  MessageManager::getInstance()->runDispatchLoopUntil(60);
  check(g_done == 2 && hears.clicked.size() == 1, "one swept away was not clicked");
  objc<void>(delegate, "userNotificationCenter:willPresentNotification:withCompletionHandler:", centre, sent,
             (void*) &with);
  check(g_done == 3 && g_options == 4, "and one is shown with the program in front");
  push->removeListener(&hears);
}

static int run() {
  std::printf("── menu bar item, macOS ──\n");
  id app = objc<id>(cls("NSApplication"), "sharedApplication");
  objc<BOOL>(app, "setActivationPolicy:", 2l); // never in front
  MessageManager::getInstance();
  item();
  notifications();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
} // namespace gfx
} // namespace sonore

int main() {
  id pool = sonore::gfx::objc<id>(sonore::gfx::cls("NSAutoreleasePool"), "new");
  const int result = sonore::gfx::run();
  sonore::gfx::objc<void>(pool, "drain");
  return result;
}
#endif
