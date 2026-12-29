// SPDX-License-Identifier: Apache-2.0
// The standalone's window with a plugin's own native editor in it, on macOS and
// Linux: the showcase under the audio bar, in a real NSWindow kept off the
// screen or a real X11 window on whatever display there is, with no device open.
#define SONORE_BUILD_STANDALONE 1
#define SONORE_STANDALONE_NO_MAIN 1
#include "../examples/showcase/plugin.cpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {
int g_failures = 0;
[[maybe_unused]] void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
} // namespace

int main() {
  using namespace sonore::standalone;
  std::printf("A standalone showing the plugin's own editor\n");
#if defined(__APPLE__)
  using sonore::cocoa::cls;
  using sonore::cocoa::msg;
  id pool = msg<id>(msg<id>(cls("NSAutoreleasePool"), sel_registerName("alloc")), sel_registerName("init"));
  msg<id>(cls("NSApplication"), sel_registerName("sharedApplication"));
#elif !defined(SONORE_X11_HEADERS)
  std::printf("SKIP: built without X11's headers\n");
  return 0;
#else
  const auto& x = sonore::gfx::x11::xlib();
  ::Display* display = x.ok ? x.XOpenDisplay(nullptr) : nullptr;
  if (!display) {
    std::printf("SKIP: no X display\n");
    return 0;
  }
#endif

#if defined(__APPLE__) || defined(SONORE_X11_HEADERS)
  static App app;
  prepare(app, 48000.0, 256);
  PlatformAudio audio; // never opened
  DeviceHub hub{app, audio};
  Instance* inst = &app.instance;
  check(showsOwnEditor(), "this plugin draws its own editor");
  const double w = (double) inst->guiWidth, h = (double) (inst->guiHeight + shellHeight());
  uint64_t uiTick = 0, nextPoll = 0;
#if defined(__APPLE__)
  using NewWindow = id (*)(id, SEL, sonore::cocoa::CGRectStruct, unsigned long, long, BOOL);
  id window = reinterpret_cast<NewWindow>(objc_msgSend)(
      msg<id>(cls("NSWindow"), sel_registerName("alloc")),
      sel_registerName("initWithContentRect:styleMask:backing:defer:"),
      sonore::cocoa::CGRectStruct{{-20000.0, -20000.0}, {w, h}}, 0ul, 2l, NO);
  id content = msg<id>(window, sel_registerName("contentView"));

  const bool opened = openShell(inst, hub, content, uiTick, nextPoll);
  const auto wait = [] {
    for (int i = 0; i < 20; ++i) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  };
#else
  AppWindowX11 frame;
  const bool opened = frame.create(kDesc.name, (int) w, (int) h) &&
                      openShell(inst, hub, frame.handle(), uiTick, nextPoll);
  if (opened) frame.show(inst);
  const ::Window window = (::Window) (uintptr_t) frame.handle();
  bool stillOpen = true;
  const auto wait = [&] {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (stillOpen && std::chrono::steady_clock::now() < until) stillOpen = frame.step(inst);
  };
#endif
  check(opened && hub.shell && hub.shell->editor(), "it opens in the window, under the bar");
  if (!opened) return 1;
  wait();
  check(uiTick > 0, "its clock runs, which is what watches the devices");
  const auto fills = [&](double wide, double high) {
    const sonore::gfx::Rect all = hub.shell->bounds(), own = hub.shell->editor()->bounds();
    std::printf("       bar and editor %.0fx%.0f, editor %.0fx%.0f at %.0f\n", all.w, all.h, own.w, own.h, own.y);
    return std::fabs(all.w - wide) < 1.0 && std::fabs(all.h - high) < 1.0 &&
           std::fabs(own.h - (high - (double) shellHeight())) < 1.0 && own.y == (float) shellHeight();
  };
  check(fills(w, h), "the editor has the size a host would give it");

#if defined(__APPLE__)
  using SetSize = void (*)(id, SEL, sonore::cocoa::CGSizeStruct);
  reinterpret_cast<SetSize>(objc_msgSend)(window, sel_registerName("setContentSize:"),
                                          sonore::cocoa::CGSizeStruct{1000.0, 700.0});
#else
  // Another program's request, as a window manager's is.
  const double s = (double) inst->nativeEditor.scale();
  x.XResizeWindow(display, window, (unsigned) std::lround(1000.0 * s), (unsigned) std::lround(700.0 * s));
  x.XFlush(display);
#endif
  wait();
  check(fills(1000.0, 700.0), "and follows the window's edge");
  check(inst->guiWidth == 1000 && inst->guiHeight == 700 - shellHeight(), "which is the size the session keeps");
#if defined(SONORE_X11_HEADERS)
  // An edge that is dragged while the program is busy: the sizes are waiting.
  int layouts = 0;
  sonore::gfx::NativeWindowX11* peer = inst->nativeEditor.window();
  const std::function<void()> layOut = peer->onResized;
  peer->onResized = [&] {
    ++layouts;
    if (layOut) layOut();
  };
  for (int i = 1; i <= 60; ++i) {
    x.XResizeWindow(display, window, (unsigned) std::lround((1000.0 - 2 * i) * s),
                    (unsigned) std::lround((700.0 - i) * s));
    x.XSync(display, 0);
  }
  wait();
  peer->onResized = layOut;
  std::printf("       60 waiting sizes: laid out %d times\n", layouts);
  check(layouts >= 1 && layouts <= 6 && fills(880.0, 640.0), "sixty sizes that wait are a few, and the last");
#endif

  hub.shell->settingsButton().setToggled(true);
  check(hub.shell->settingsOpen() && hub.shell->outputBox().selectedText() == "None (no output open)",
        "the panel opens, and says nothing is playing");

#if defined(SONORE_X11_HEADERS)
  // A keyboard goes away while the list with it in is on the screen. Nothing
  // has these numbers, so none opens: what is asked for is what is looked at.
  {
    const std::string file = "/tmp/sonore_editor_keys_" + std::to_string((long) getpid());
    const std::string before = sonore::alsaseqdetail::clientsFile();
    sonore::alsaseqdetail::clientsFile() = file;
    const auto plug = [&](const std::vector<const char*>& names) {
      if (std::FILE* f = std::fopen(file.c_str(), "w")) {
        for (size_t i = 0; i < names.size(); ++i)
          std::fprintf(f, "Client %d : \"%s\" [Kernel Legacy]\n  Port   0 : \"%s\" (RWeX) [In/Out]\n",
                       99000 + (int) i, names[i], names[i]);
        std::fclose(f);
      }
    };
    sonore::gfx::ComboBox& box = hub.shell->midiBox();
    const auto row = [&](const char* name) {
      for (size_t i = 0; i < box.items().size(); ++i)
        if (box.items()[i] == name) return (int) i;
      return -1;
    };
    const auto shown = [&](const char* name, bool there) {
      for (int i = 0; i < 20 && (row(name) >= 0) != there; ++i) wait();
      return (row(name) >= 0) == there;
    };
    plug({"Pads", "Keys", "Drums"});
    bool ok = shown("Keys", true);
    box.onOpenMenu(box);
    sonore::gfx::PopupWindow& menu = inst->nativeEditor.popup();
    const int clicked = row("Keys") + 1;
    plug({"Keys", "Drums"});
    ok = ok && shown("Pads", false) && menu.isOpen() && menu.content();
    if (ok) menu.content()->dismissWith(clicked);
    wait();
    check(ok && app.midiListed == "Keys", "a keyboard picked from an open menu is the one the menu said");

    plug({"Pads", "Keys", "Drums"});
    ok = shown("Pads", true);
    const int at = row("Keys");
    plug({"Keys", "Drums"}); // which the list says nothing of yet
    app.midiListed.clear();
    box.setSelectedIndex(at);
    check(ok && app.midiListed == "Keys", "and so is one picked before the list has been read again");

    plug({"Pads", "Keys", "Drums"});
    ok = shown("Pads", true);
    app.midiListed.clear();
    const int gone = row("Pads");
    plug({"Keys", "Drums"});
    box.setSelectedIndex(gone);
    check(ok && app.midiListed.empty() && row("Pads") < 0 && box.selectedText() == "None",
          "one that has gone is no other, and the list says so");
    stopMidi(app);
    sonore::alsaseqdetail::clientsFile() = before;
    std::remove(file.c_str());
  }
#endif

#if defined(SONORE_X11_HEADERS)
  // The window manager gives the keyboard to the window; the typing goes to
  // the editor inside it.
  x.XSetInputFocus(display, window, 1 /*RevertToPointerRoot*/, CurrentTime);
  x.XSync(display, 0);
  wait();
  ::Window focused = 0;
  int revert = 0;
  x.XGetInputFocus(display, &focused, &revert);
  check(focused == (::Window) (uintptr_t) inst->nativeEditor.handle(), "the window's keyboard goes to the editor");
  check(stillOpen, "it stays open until it is closed");
  ::XEvent event{};
  event.xclient.type = ClientMessage;
  event.xclient.window = window;
  event.xclient.message_type = x.XInternAtom(display, "WM_PROTOCOLS", 0);
  event.xclient.format = 32;
  event.xclient.data.l[0] = (long) x.XInternAtom(display, "WM_DELETE_WINDOW", 0);
  x.XSendEvent(display, window, 0, 0, &event);
  x.XFlush(display);
  wait();
  check(!stillOpen, "and its close button ends it");
#endif

  closeShell(inst, hub);
  const uint64_t stopped = uiTick;
  wait();
  check(!inst->nativeEditor.isOpen() && uiTick == stopped, "closed, its clock stops");
#if defined(__APPLE__)
  msg<void>(window, sel_registerName("close"));
  msg<void>(pool, sel_registerName("drain"));
#else
  frame.close();
  x.XCloseDisplay(display);
#endif
#if defined(__APPLE__)
  // The menus and the delegate, without which the red button left a program
  // with no window, and Command-Q, Command-V did nothing. Last: quitting does
  // not come back.
  id nsapp = msg<id>(cls("NSApplication"), sel_registerName("sharedApplication"));
  mac::prepareApplication(nsapp, kDesc.name);
  const auto actionFor = [&](long menu, const char* title) {
    id item = msg<id>(msg<id>(nsapp, sel_registerName("mainMenu")), sel_registerName("itemAtIndex:"), menu);
    item = msg<id>(msg<id>(item, sel_registerName("submenu")), sel_registerName("itemWithTitle:"),
                   sonore::cocoa::nsString(title));
    return item ? msg<SEL>(item, sel_registerName("action")) : (SEL) nullptr;
  };
  check(actionFor(0, (std::string("Quit ") + kDesc.name).c_str()) == sel_registerName("terminate:") &&
            actionFor(1, "Paste") == sel_registerName("paste:"),
        "there is a menu to quit with, and one to paste with");
  check(msg<BOOL>(msg<id>(nsapp, sel_registerName("delegate")),
                  sel_registerName("applicationShouldTerminateAfterLastWindowClosed:"), nsapp) == YES,
        "closing the window ends the program");
  mac::atQuit() = [] {
    check(true, "and what has to be finished first is");
    std::printf("%d failure(s)\n", g_failures);
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
  };
  msg<void>(nsapp, sel_registerName("terminate:"), (id) nullptr);
  check(false, "quitting ends the program");
#endif
  std::printf("%d failure(s)\n", g_failures);
  return g_failures ? 1 : 0;
#endif
}
