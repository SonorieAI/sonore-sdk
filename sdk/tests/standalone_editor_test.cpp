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
#include <string>
#include <vector>

#if defined(SONORE_X11_HEADERS)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "temp_path.h"
#endif

namespace {
int g_failures = 0;
[[maybe_unused]] void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

#if defined(SONORE_X11_HEADERS)
/** The program as somebody starts it, with --midi-out-file `path`. */
int program(const char* path) {
  using namespace sonore::standalone;
  static App app;
  sonore::midiout::FileSink recording(path); // as in main(): exit() does not come by it
  recording.startLive();
  app.midiSink = &recording;
  const int result = runInteractive(app, Options());
  finishMidiOut(app);
  return result;
}

/** The same program after a file dialog: GTK has been started, whose own answer
 *  to a lost X server is to end the process. The server hangs up, and whatever
 *  read what the program prints has gone already. */
int programAfterADialog(const char* path) {
  using namespace sonore::standalone;
  const auto& x = sonore::gfx::x11::xlib();
  static App app;
  sonore::midiout::FileSink recording(path);
  recording.startLive();
  app.midiSink = &recording;
  ::Display* const own = x.ok ? x.XOpenDisplay(nullptr) : nullptr;
  ::Display* const other = own ? x.XOpenDisplay(nullptr) : nullptr;
  const auto hangUp = (int (*)(::Display*, ::XID)) dlsym(RTLD_DEFAULT, "XKillClient");
  if (!other || !hangUp) return 2;
  DisplayLoss loss(app);
  loss.watch();
  if (void* const gtk = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_GLOBAL)) sonore::gtk::start(gtk, false);
  const ::Atom something = x.XInternAtom(own, "SONORE_TEST", 0);
  const ::Window window = x.XCreateWindow(own, RootWindow(own, x.XDefaultScreen(own)), 0, 0, 8, 8, 0, 0, InputOnly,
                                          nullptr, 0, nullptr);
  x.XSync(own, 0);
  int nobody[2];
  if (pipe(nobody) != 0) return 2;
  dup2(nobody[1], 2);
  close(nobody[0]);
  close(nobody[1]);
  ::signal(SIGPIPE, SIG_DFL); // GTK may have it ignored
  hangUp(other, window);
  x.XSync(other, 0);
  for (int i = 0; i < 100; ++i) { // does not come back
    x.XDeleteProperty(own, window, something);
    x.XSync(own, 0);
    usleep(10000);
  }
  return 2;
}

/** The window of process `pid` that is on the screen, or none. */
::Window windowOf(::Display* d, ::Window at, long pid) {
  const auto& x = sonore::gfx::x11::xlib();
  using Tree = int (*)(::Display*, ::Window, ::Window*, ::Window*, ::Window**, unsigned*);
  static const Tree tree = (Tree) dlsym(RTLD_DEFAULT, "XQueryTree");
  ::Atom type = 0;
  int format = 0;
  unsigned long count = 0, left = 0;
  unsigned char* data = nullptr;
  bool its = false;
  if (x.XGetWindowProperty(d, at, x.XInternAtom(d, "_NET_WM_PID", 0), 0, 1, 0, 6 /*XA_CARDINAL*/, &type, &format,
                           &count, &left, &data) == 0 && data) {
    its = count == 1 && *(const long*) (const void*) data == pid;
    x.XFree(data);
  }
  ::XWindowAttributes a{};
  if (its && x.XGetWindowAttributes(d, at, &a) && a.map_state == IsViewable) return at;
  ::Window root = 0, parent = 0, *children = nullptr, found = 0;
  unsigned n = 0;
  if (!tree || !tree(d, at, &root, &parent, &children, &n)) return 0;
  for (unsigned i = 0; i < n && !found; ++i) found = windowOf(d, children[i], pid);
  if (children) x.XFree(children);
  return found;
}

/** The program is ended from outside while its window is up, by `signal`, or
 *  with 0 by the X server hanging up on it: does the recording survive, and
 *  the sound, and does it end with `code`? */
bool keepsWhatItHas(::Display* d, int signal, int code) {
  const auto& x = sonore::gfx::x11::xlib();
  const std::string recording = sonoretest::tempPath("ended.mid");
  const std::string session = sonore::standalone::sessionPath();
  std::remove(recording.c_str());
  std::remove(session.c_str());
  std::fflush(stdout);
  const pid_t child = fork();
  if (child == 0) {
    setenv("ALSA_CONFIG_PATH", "/dev/null", 1); // no sound card
    setenv("JACK_NO_START_SERVER", "1", 1);
    setenv("JACK_DEFAULT_SERVER", "sonore-test-none", 1);
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) ::signal(s, SIG_DFL);
    execl("/proc/self/exe", "standalone", "--window", recording.c_str(), (char*) nullptr);
    _exit(127);
  }
  ::Window window = 0;
  for (int i = 0; i < 1000 && !window; ++i) {
    usleep(10000);
    sonore::gfx::x11::ErrorTrap trap(d); // a window can go while it is asked about
    window = windowOf(d, RootWindow(d, x.XDefaultScreen(d)), (long) child);
  }
  if (signal || !window) {
    kill(child, window ? signal : SIGKILL);
  } else if (const auto hangUp = (int (*)(::Display*, ::XID)) dlsym(RTLD_DEFAULT, "XKillClient")) {
    hangUp(d, window);
    x.XFlush(d);
  }
  int status = 0;
  waitpid(child, &status, 0);
  sonore::MidiFileData made;
  std::vector<uint8_t> sound;
  const bool wrote = sonore::readMidiFile(recording.c_str(), &made);
  const bool kept = sonore::standalone::readSession(session, sound) && !sound.empty();
  std::printf("       %s: %s %d, the recording %s, the sound %s\n", signal ? strsignal(signal) : "the X server hangs up",
              WIFEXITED(status) ? "exit code" : "ended by signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status),
              wrote ? "written" : "lost", kept ? "kept" : "lost");
  return window && WIFEXITED(status) && WEXITSTATUS(status) == code && wrote && kept;
}

/** programAfterADialog(), run: is the recording there? */
bool keepsItAfterADialog() {
  const std::string recording = sonoretest::tempPath("dialog.mid");
  std::fflush(stdout);
  const pid_t child = fork();
  if (child == 0) {
    execl("/proc/self/exe", "standalone", "--dialog", recording.c_str(), (char*) nullptr);
    _exit(127);
  }
  int status = 0;
  waitpid(child, &status, 0);
  sonore::MidiFileData made;
  return WIFEXITED(status) && WEXITSTATUS(status) == 1 && sonore::readMidiFile(recording.c_str(), &made);
}
#endif
} // namespace

int main(int argc, char** argv) {
  using namespace sonore::standalone;
#if defined(SONORE_X11_HEADERS)
  if (argc == 3 && std::string(argv[1]) == "--window") return program(argv[2]); // keepsWhatItHas()
  if (argc == 3 && std::string(argv[1]) == "--dialog") return programAfterADialog(argv[2]);
#endif
  (void) argc;
  (void) argv;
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
  // Whoever runs this keeps the sound and the devices they have. Not HOME: the
  // key to their display may be in it.
  setenv("XDG_CONFIG_HOME", sonoretest::tempPath("config"), 1);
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
  // The whole program, ended by something other than its window.
  check(keepsWhatItHas(display, SIGINT, 0), "Ctrl+C ends it as closing the window does");
  check(keepsWhatItHas(display, SIGTERM, 0), "and so does the end of the login");
  check(keepsWhatItHas(display, 0, 1), "what it has is kept when the X server goes, too");
  check(keepsItAfterADialog(), "and after GTK was started for a dialog, with nobody left to read what it says");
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
