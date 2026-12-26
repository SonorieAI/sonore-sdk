// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a web page in a plugin's window on Linux, in a host that has
// never heard of GTK.
//
// WebKitGTK is written for a GTK program. A DAW is hardly ever one: it runs no
// GLib loop, it closes windows in the order that suits it, its locale is its
// own, and its session may be Wayland's. Each of those was a blank editor or
// the end of the DAW, so each is a program of its own here: what goes wrong
// goes wrong in the child, and is counted.
//
//   web_editor_x11_test <GuiProbe.clap> <GuiProbe.vst3> <GuiProbe.lv2> [<One.clap> <Two.clap>]
//
// The last two have a page that is a folder, served at an address.
//
// Skips loudly without X11's headers, a display, or WebKitGTK.
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("── web editors on x11 ──\n  ---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <dirent.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>

#include <sonore/dsp.h>
#include <sonore/host.h>
#include <sonore/plugin.h>
#include <sonore/webview_gtk.h>

// Last: Xlib calls a macro None, and the SDK has things of that name.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout);
}

/** One set of circumstances, in a process of its own. */
static void inItsOwn(const char* name, const std::function<void()>& body) {
  std::printf("%s\n", name);
  std::fflush(stdout);
  const pid_t child = fork();
  if (child == 0) {
    g_checks = g_failures = 0;
    body();
    std::fflush(stdout);
    // Not exit(): what a library does on its way out is not what this is about.
    _exit(g_failures > 99 ? 99 : g_failures);
  }
  int status = 0;
  waitpid(child, &status, 0);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    ++g_checks;
    return;
  }
  if (!WIFEXITED(status)) std::printf("  (ended by signal %d)\n", WTERMSIG(status));
  check(false, name);
}

static double now() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static Window makeParent(::Display* d) {
  const Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1200, 900, 0, 0, 0x203040);
  XMapWindow(d, w);
  XSync(d, 0);
  return w;
}

struct Child {
  Window window = 0;
  int width = 0, height = 0;
};
static Child childOf(::Display* d, Window parent) {
  Child c;
  Window root = 0, up = 0, *children = nullptr;
  unsigned count = 0;
  XSync(d, 0);
  XQueryTree(d, parent, &root, &up, &children, &count);
  if (count > 0) c.window = children[0];
  if (children) XFree(children);
  XWindowAttributes a{};
  if (c.window && XGetWindowAttributes(d, c.window, &a)) c.width = a.width, c.height = a.height;
  return c;
}

static unsigned long pixel(::Display* d, Window w, int x, int y) {
  XSync(d, 0);
  XImage* image = XGetImage(d, w, x, y, 1, 1, AllPlanes, ZPixmap);
  if (!image) return 0;
  const unsigned long p = XGetPixel(image, 0, 0) & 0xffffff;
  XDestroyImage(image);
  return p;
}

/** What the page the probe carries does as soon as it is running, and nothing
 *  else does: it puts its first parameter at 1.25 when told whose host it is
 *  in, and at 0.75 when the state came and no name was in it, which is how LV2
 *  has it. */
struct Sign {
  int parameter;
  double value;
};
constexpr Sign kNamed = {0, 1.25}, kUnnamed = {0, 0.75};
constexpr unsigned long kPageColour = 0x0d1014, kParentColour = 0x203040;

/** A host: blocks of audio, its own timers, and GLib only if it says so. */
struct Host {
  ::Display* d = XOpenDisplay(nullptr);
  Window parent = d ? makeParent(d) : 0;
  std::unique_ptr<sonore::host::HostedPlugin> plugin;
  bool runsGlib = false;
  Sign sign = kNamed;

  bool load(const std::string& path) {
    const auto found = sonore::host::describeFile(path);
    if (found.empty()) return false;
    if (found[0].format == "LV2") sign = kUnnamed;
    plugin = sonore::host::loadPlugin(found[0]);
    return plugin && plugin->prepare(48000.0, 256);
  }
  bool open() { return plugin->openEditor((void*) parent); }

  bool until(double seconds, const std::function<bool()>& done) {
    static const auto iterate =
        (int (*)(void*, int)) dlsym(dlopen("libglib-2.0.so.0", RTLD_NOW), "g_main_context_iteration");
    float left[256] = {}, right[256] = {};
    float* channels[2] = {left, right};
    sonore::AudioBlock<float> io(channels, 2, 256);
    for (const double end = now() + seconds; now() < end;) {
      if (runsGlib)
        for (int i = 0; i < 50 && iterate(nullptr, 0); ++i) {}
      plugin->idleEditor();
      plugin->process(io);
      if (done && done()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return !done;
  }
  bool answered() const {
    return std::abs(plugin->parameterValue(sign.parameter) - sign.value) < 1e-3;
  }
  bool pageAnswers() {
    return until(20.0, [&] { return answered(); });
  }
  void forget() {
    plugin->setParameterValue(sign.parameter, 0.0);
    until(0.1, nullptr);
  }
};

static pid_t pageProcess() {
  pid_t found = 0;
  DIR* proc = opendir("/proc");
  while (dirent* e = proc ? readdir(proc) : nullptr) {
    const pid_t pid = (pid_t) std::atoi(e->d_name);
    if (pid <= 0) continue;
    char name[64] = {};
    int parent = 0;
    if (FILE* f = std::fopen(("/proc/" + std::string(e->d_name) + "/stat").c_str(), "r")) {
      if (std::fscanf(f, "%*d (%63[^)]) %*c %d", name, &parent) == 2 && parent == (int) getpid() &&
          std::strncmp(name, "WebKitWebProc", 13) == 0)
        found = pid;
      std::fclose(f);
    }
  }
  if (proc) closedir(proc);
  return found;
}

static void anEditor(const std::string& path, bool glib) {
  Host h;
  h.runsGlib = glib;
  if (!h.load(path)) return check(false, "the plugin loads");
  check(h.open(), "the editor opens");
  check(h.pageAnswers(), "the page runs, and what it moves arrives");
  uint32_t width = 0, height = 0;
  h.plugin->editorSize(width, height);
  const Child c = childOf(h.d, h.parent);
  check(c.window && c.width == (int) width && c.height == (int) height,
        "it is as big as the plugin says");
  check(h.until(10.0, [&] { return pixel(h.d, h.parent, c.width - 3, c.height - 3) == kPageColour; }),
        "and is drawn to its far corner");
  check(std::strcmp(std::setlocale(LC_ALL, nullptr), "C") == 0, "the host's locale is still its own");
  h.plugin->closeEditor();
  check(childOf(h.d, h.parent).window == 0, "closed, its window is gone from the host's");
  bool again = true;
  for (int i = 0; i < 3; ++i) {
    h.forget();
    again = again && h.open() && h.pageAnswers();
    h.plugin->closeEditor();
  }
  check(again, "and it can be opened again, and again");
  h.plugin.reset();
  check(true, "the plugin goes, and nothing calls it afterwards");
}

/** Closed and unloaded at every stage of a page's start, by a host that goes
 *  on running the loop the page's messages come from. What arrives late must
 *  not be delivered to code that is gone. */
static void unloadedEarly(const std::string& path, bool glib) {
  static const auto iterate =
      (int (*)(void*, int)) dlsym(dlopen("libglib-2.0.so.0", RTLD_NOW), "g_main_context_iteration");
  for (const double wait : {0.0, 0.02, 0.06, 0.12, 0.25, 0.5, 1.0}) {
    Host h;
    h.runsGlib = glib;
    if (!h.load(path) || !h.open()) return check(false, "the editor opens");
    if (wait > 0.0) h.until(wait, nullptr);
    h.plugin->closeEditor();
    h.plugin.reset();
    for (const double end = now() + 0.7; glib && now() < end;) {
      for (int i = 0; i < 50 && iterate(nullptr, 0); ++i) {}
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
  }
  check(true, "closed and unloaded at any moment, the host lives");
}

static void onADenseScreen(const std::string& path) {
  Host h;
  if (!h.load(path)) return check(false, "the plugin loads");
  h.plugin->setEditorScale(1.5);
  check(h.open() && h.pageAnswers(), "the editor opens at 150%");
  uint32_t width = 0, height = 0;
  h.plugin->editorSize(width, height);
  const Child c = childOf(h.d, h.parent);
  check(c.window && c.width == (int) width && c.height == (int) height,
        "and is as big as the host was told");
  check(h.until(10.0, [&] { return pixel(h.d, h.parent, c.width - 3, c.height - 3) == kPageColour; }),
        "to its far corner");
  h.plugin->closeEditor();
}

static void theParentGoesFirst(const std::string& path, bool glib) {
  Host h;
  h.runsGlib = glib;
  if (!h.load(path) || !h.open()) return check(false, "the editor opens");
  check(h.pageAnswers(), "the page runs");
  XDestroyWindow(h.d, h.parent);
  XSync(h.d, 0);
  h.until(0.5, nullptr);
  check(true, "the host destroys its window around the editor, and lives");
  h.plugin->closeEditor();
  h.parent = makeParent(h.d);
  h.forget();
  check(h.open() && h.pageAnswers(), "the next one opens in a new window");
  h.plugin->closeEditor();
}

static void thePageDies(const std::string& path) {
  Host h;
  if (!h.load(path) || !h.open() || !h.pageAnswers()) return check(false, "the editor opens");
  h.forget();
  const pid_t page = pageProcess();
  if (!page) return check(false, "the page has a process");
  kill(page, SIGKILL);
  check(h.pageAnswers(), "the process that draws the page is killed, and the page comes back");
  for (int i = 0; i < 3; ++i) {
    h.forget();
    if (const pid_t next = pageProcess()) kill(next, SIGKILL);
    h.until(i < 2 ? 20.0 : 1.5, [&] { return h.answered(); });
  }
  check(!h.answered(), "but not for ever, if it goes on dying");
  h.plugin->closeEditor();
}

/** Plugins whose page is a folder. The scheme it is served by belongs to a web
 *  context, WebKit takes one handler for each and keeps the first, and the
 *  default context is the whole process's: the second plugin to open got
 *  nothing, and once the first was unloaded its handler was code that was
 *  gone, which the next page called. */
static void foldersOfTwo(const std::string& one, const std::string& two, bool glib) {
  Host a, b;
  a.runsGlib = b.runsGlib = glib;
  a.sign = {0, 0.5};
  b.sign = {0, 0.25};
  if (!a.load(one) || !b.load(two)) return check(false, "the plugins load");
  check(a.open() && a.pageAnswers(), "a page and its folder are served");
  check(b.open() && b.pageAnswers(), "and another plugin's, while the first is open");
  const double visits = a.plugin->parameterValue(1);
  std::printf("  (visit %g)\n", visits);
  a.plugin->closeEditor();
  a.forget();
  check(a.open() && a.pageAnswers(), "the first again, with the second's open");
  check(visits >= 1.0 && a.plugin->parameterValue(1) == visits + 1.0, "with what it stored the time before");
  a.plugin->closeEditor();
  b.plugin->closeEditor();
}
static void foldersInTurn(const std::string& one, const std::string& two, bool glib) {
  for (int i = 0; i < 4; ++i) {
    Host h;
    h.runsGlib = glib;
    h.sign = {0, i % 2 ? 0.25 : 0.5};
    if (!h.load(i % 2 ? two : one)) return check(false, "the plugin loads");
    check(h.open() && h.pageAnswers(), i == 0   ? "one opens"
                                       : i == 1 ? "it is unloaded, and the other opens"
                                       : i == 2 ? "and that, and the first is loaded again"
                                                : "and the other again");
    h.plugin->closeEditor();
    h.plugin.reset();
    // Where it was is taken, so that the next is not loaded there: at the
    // same address, code that is gone is there again.
    for (int k = 0; k < 400; ++k) mmap(nullptr, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
}

/** WebKit's threads for following the display, one for each web context. */
static int displayThreads() {
  int n = 0;
  DIR* tasks = opendir("/proc/self/task");
  while (dirent* e = tasks ? readdir(tasks) : nullptr) {
    char name[64] = {};
    if (FILE* f = std::fopen(("/proc/self/task/" + std::string(e->d_name) + "/comm").c_str(), "r")) {
      if (std::fgets(name, sizeof(name), f) && std::strncmp(name, "VBlankMonitor", 13) == 0) ++n;
      std::fclose(f);
    }
  }
  if (tasks) closedir(tasks);
  return n;
}

/** Added to a project and removed, over and over. Every time left a web context
 *  behind, and its thread. */
static void folderAgainAndAgain(const std::string& path) {
  int before = 0;
  for (int i = 0; i < 6; ++i) {
    Host h;
    h.sign = {0, 0.5};
    if (!h.load(path) || !h.open() || !h.pageAnswers()) return check(false, "it opens");
    h.plugin->closeEditor();
    h.plugin.reset();
    if (i == 0) before = displayThreads();
  }
  const int after = displayThreads();
  std::printf("  (%d thread(s) after the first, %d after the sixth)\n", before, after);
  check(after <= before, "a plugin unloaded and loaded again leaves nothing running");
}

/** The view by itself, for what a host does to it that ours has no call for. */
static void theViewAlone() {
  ::Display* d = XOpenDisplay(nullptr);
  const Window parent = makeParent(d);
  const auto run = [&](sonore::gtk::WebViewHost& v, double seconds, const std::function<bool()>& done) {
    for (const double end = now() + seconds; now() < end;) {
      v.pump();
      if (done && done()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return !done;
  };
  const std::string page =
      "<!doctype html><body style='margin:0;background:#0d1014'><script>"
      "setInterval(function(){window.webkit.messageHandlers.sonore.postMessage("
      "JSON.stringify({type:'set',index:0,value:innerWidth}))},50)</script></body>";
  {
    sonore::gtk::WebViewHost view;
    if (!view.create(parent, 600, 400, page, "", "t")) return check(false, view.status().c_str());
    const auto fills = [&](int w, int h) {
      return run(view, 10.0, [&] {
        const Child c = childOf(d, parent);
        return c.width == w && c.height == h && pixel(d, parent, w - 3, h - 3) == kPageColour &&
               pixel(d, parent, w + 3, h + 3) == kParentColour;
      });
    };
    check(fills(600, 400), "a view is the size it was made");
    view.setSize(800, 500);
    check(fills(800, 500), "it grows");
    view.setSize(420, 300);
    check(fills(420, 300), "and shrinks");
    view.setVisible(false);
    check(run(view, 5.0, [&] { return pixel(d, parent, 100, 100) == kParentColour; }), "it hides");
    view.setVisible(true);
    check(fills(420, 300), "and is shown again");
    double across = 0.0;
    view.onMessage = [&](const sonore::BridgeMessage& m) { across = m.value; };
    check(run(view, 5.0, [&] { return across == 420.0; }), "a page counts pixels, until told");
    view.setScale(2.0);
    check(run(view, 5.0, [&] { return across == 210.0; }),
          "that there are two to each of its own on this screen");
  }

  // The standalone app: the window is ours, and the user closes it.
  auto& a = sonore::gtk::api();
  void* window = a.gtk_window_new(0);
  sonore::gtk::WebViewHost inside;
  inside.createInContainer(window, 300, 200, page, "", "t");
  a.gtk_widget_show_all(window);
  run(inside, 0.3, nullptr);
  a.gtk_widget_destroy(window);
  check(!inside.ready() && !inside.handle(), "a view hears that its window was closed");
  inside.destroy();
  check(true, "and may be told so as well");
}

/** A host that is a GTK program, and does its part of XEmbed. */
static void inAGtkHost() {
  auto& a = sonore::gtk::api();
  if (!a.ok || !sonore::gtk::start(a.library, true)) return check(false, "GTK starts");
  const auto socketNew = (void* (*) ()) dlsym(a.library, "gtk_socket_new");
  const auto socketId = (unsigned long (*)(void*)) dlsym(a.library, "gtk_socket_get_id");
  void* window = a.gtk_window_new(0);
  void* socket = socketNew();
  a.gtk_container_add(window, socket);
  a.gtk_widget_show_all(window);
  sonore::gtk::WebViewHost view;
  check(view.create(socketId(socket), 600, 400,
                    "<!doctype html><body style='margin:0;background:#0d1014'></body>", "", "t"),
        "a view goes into a socket");
  ::Display* d = XOpenDisplay(nullptr);
  const Window outer = a.gdk_x11_window_get_xid(a.gtk_widget_get_window(window));
  const auto drawnTo = [&](int w, int h) {
    for (const double end = now() + 10.0; now() < end;) {
      for (int i = 0; i < 50 && a.g_main_context_iteration(nullptr, 0); ++i) {}
      XWindowAttributes at{};
      XGetWindowAttributes(d, outer, &at);
      if (at.width >= w && at.height >= h && pixel(d, outer, w - 3, h - 3) == kPageColour)
        return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return false;
  };
  check(drawnTo(600, 400), "which makes room for it");
  view.setSize(700, 450);
  check(drawnTo(700, 450), "and more when it asks");
  view.destroy();
  a.gtk_widget_destroy(window);
}

static void besideAnotherGtk(const std::string& path) {
  if (!dlopen("libgtk-x11-2.0.so.0", RTLD_NOW | RTLD_GLOBAL) &&
      !dlopen("libgtk-4.so.1", RTLD_NOW | RTLD_GLOBAL)) {
    std::printf("  ---- no other GTK here to try it beside ----\n");
    return;
  }
  Host h;
  if (!h.load(path)) return check(false, "the plugin loads");
  check(h.open(), "an editor opens all the same");
  const Child c = childOf(h.d, h.parent);
  check(c.window != 0, "with something in it");
  h.until(0.3, nullptr);
  h.plugin->closeEditor();
}

/** One key, in a page in a host's window. The page puts the parameter at 1
 *  when it is given the key, and at 2 when a field has text in it. */
static void aKey(const char* body, KeySym sym, bool toHost, double says, bool undone = false) {
  using sonore::gtk::WebViewHost;
  ::Display* d = XOpenDisplay(nullptr);
  const Window parent = makeParent(d);
  XSelectInput(d, parent, KeyPressMask | KeyReleaseMask);
  XSync(d, 0);
  static const sonore::ParamInfo params[] = {{"gain", "Gain", "", 0.f, 10.f, 0.f}};
  sonore::PluginDescriptor pd{};
  pd.id = "com.sonorie.webkeys";
  pd.name = "Keys";
  pd.params = params;
  pd.numParams = 1;
  WebViewHost view;
  double said = 0;
  bool ready = false;
  view.onMessage = [&](const sonore::BridgeMessage& m) {
    if (m.kind == sonore::BridgeMessage::Kind::CaptureKeys) view.captureKeys = m.value >= 0.5; // as a wrapper does
    if (m.kind != sonore::BridgeMessage::Kind::Set) return;
    if (m.value > 8) ready = true;
    else if (m.value > said) said = m.value;
  };
  const std::string page =
      std::string("<!doctype html><body style='margin:0'><script>function say(x){sonore.set(0,x)};"
                  "addEventListener('keydown',function(){say(1)},true);"
                  "addEventListener('load',function(){setTimeout(function(){say(9)},300)})</script>") + body;
  check(view.create((unsigned long) parent, 1200, 900, page, sonore::bridgeScript(pd), "com.sonorie.webkeys"),
        "a page opens");
  view.setVisible(true);
  int pressed = 0, released = 0;
  auto& gtk = sonore::gtk::api();
  auto until = [&](const std::function<bool()>& done, double limit) {
    for (const double end = now() + limit; now() < end && !done();) {
      for (int i = 0; i < 50 && gtk.gtk_events_pending(); ++i) gtk.gtk_main_iteration_do(0);
      while (XPending(d)) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type != KeyPress && e.type != KeyRelease) continue;
        if (XLookupKeysym(&e.xkey, 0) == sym) ++(e.type == KeyPress ? pressed : released);
      }
      usleep(3000);
    }
    return done();
  };
  check(until([&] { return ready; }, 60), "and starts");
  const Window child = childOf(d, parent).window;
  // With no mask an event goes to whoever made the window: GTK asks the
  // server for the second kind of input event, and takes the first from others.
  // A click gives the page the focus inside its window, as a user's does.
  XEvent e{};
  e.xbutton.type = ButtonPress;
  e.xbutton.window = child;
  e.xbutton.root = DefaultRootWindow(d);
  e.xbutton.x = e.xbutton.x_root = 60;
  e.xbutton.y = e.xbutton.y_root = 40;
  e.xbutton.button = 1;
  e.xbutton.time = 1000;
  e.xbutton.same_screen = 1;
  XSendEvent(d, child, 0, 0, &e);
  e.xbutton.type = ButtonRelease;
  e.xbutton.state = Button1Mask;
  XSendEvent(d, child, 0, 0, &e);
  until([] { return false; }, 0.4);
  XEvent k{};
  k.xkey.window = child;
  k.xkey.root = DefaultRootWindow(d);
  k.xkey.time = 2000;
  k.xkey.same_screen = 1;
  k.xkey.keycode = XKeysymToKeycode(d, sym);
  k.xkey.type = KeyPress;
  XSendEvent(d, child, 0, 0, &k);
  check(until([&] { return said >= says; }, 20), "the page is given the key");
  k.xkey.type = KeyRelease;
  k.xkey.time = 2100;
  if (toHost) until([&] { return pressed > 0; }, 10);
  XSendEvent(d, child, 0, 0, &k);
  if (toHost) until([&] { return released > 0; }, 10);
  else until([] { return false; }, 0.7);
  const int wanted = toHost ? 1 : 0;
  if (pressed != wanted || released != wanted) std::printf("  (%d down, %d up)\n", pressed, released);
  check(pressed == wanted && released == wanted, toHost ? "and the host after it, down and up" : "and the host is not");
  if (undone) {
    k.xkey.type = KeyPress;
    k.xkey.time = 3000;
    k.xkey.state = ControlMask;
    k.xkey.keycode = XKeysymToKeycode(d, XK_z);
    XSendEvent(d, child, 0, 0, &k);
    check(until([&] { return said >= 3; }, 20), "and Ctrl+Z takes it back");
  }
  view.destroy();
}

/** Two files dragged from a file manager, dropped on a page. */
static void droppedFiles() {
  ::Display* d = XOpenDisplay(nullptr);
  const Window parent = makeParent(d);
  XSync(d, 0);
  static const sonore::ParamInfo params[] = {{"gain", "Gain", "", 0.f, 10.f, 0.f}};
  sonore::PluginDescriptor pd{};
  pd.id = "com.sonorie.webdrop";
  pd.name = "Drop";
  pd.params = params;
  pd.numParams = 1;
  sonore::gtk::WebViewHost view;
  double said = 0;
  std::vector<sonore::BridgeMessage> files;
  view.onMessage = [&](const sonore::BridgeMessage& m) {
    if (m.kind == sonore::BridgeMessage::Kind::Set) said = m.value;
    if (m.kind == sonore::BridgeMessage::Kind::ChooseFile) files.push_back(m);
  };
  const char* page =
      "<!doctype html><body style='margin:0'><script>"
      "addEventListener('dragover',function(e){e.preventDefault()});"
      "addEventListener('drop',function(e){sonore.set(0,sonore.loadDropped(e,['kick','snare','hat']));"
      "sonore.loadDropped({preventDefault:function(){},dataTransfer:{files:[1]}},'again')});"
      "addEventListener('load',function(){setTimeout(function(){sonore.set(0,9)},300)})</script>";
  check(view.create((unsigned long) parent, 1200, 900, page, sonore::bridgeScript(pd), "com.sonorie.webdrop"),
        "a page opens");
  view.setVisible(true);
  const Window child = childOf(d, parent).window;

  // The file manager, on a connection of its own.
  ::Display* m = XOpenDisplay(nullptr);
  const Window source = XCreateSimpleWindow(m, DefaultRootWindow(m), 0, 0, 8, 8, 0, 0, 0);
  const auto atom = [&](const char* name) { return XInternAtom(m, name, 0); };
  const Atom selection = atom("XdndSelection"), uriList = atom("text/uri-list");
  std::string paths[2];
  std::string list;
  for (int i = 0; i < 2; ++i) {
    paths[i] = "/tmp/sonore drop " + std::to_string((long) getpid()) + " " + std::to_string(i) + ".wav";
    if (FILE* f = std::fopen(paths[i].c_str(), "w")) std::fclose(f);
    list += "file:///tmp/sonore%20drop%20" + std::to_string((long) getpid()) + "%20" + std::to_string(i) + ".wav\r\n";
  }
  XSetSelectionOwner(m, selection, source, CurrentTime);
  int statuses = 0;
  bool willTake = false;
  auto& gtk = sonore::gtk::api();
  auto until = [&](const std::function<bool()>& done, double limit) {
    for (const double end = now() + limit; now() < end && !done();) {
      for (int i = 0; i < 50 && gtk.gtk_events_pending(); ++i) gtk.gtk_main_iteration_do(0);
      while (XPending(m)) {
        XEvent e;
        XNextEvent(m, &e);
        if (e.type == SelectionRequest) {
          const XSelectionRequestEvent& r = e.xselectionrequest;
          XEvent reply{};
          reply.type = SelectionNotify;
          reply.xselection.requestor = r.requestor;
          reply.xselection.selection = r.selection;
          reply.xselection.target = r.target;
          reply.xselection.time = r.time;
          if (r.target == uriList) {
            XChangeProperty(m, r.requestor, r.property, r.target, 8, PropModeReplace,
                            (const unsigned char*) list.data(), (int) list.size());
            reply.xselection.property = r.property;
          }
          XSendEvent(m, r.requestor, 0, 0, &reply);
          XFlush(m);
        } else if (e.type == ClientMessage && e.xclient.message_type == atom("XdndStatus")) {
          ++statuses;
          willTake = (e.xclient.data.l[1] & 1) != 0;
        }
      }
      usleep(3000);
    }
    return done();
  };
  const auto send = [&](const char* type, long l1, long l2, long l3, long l4) {
    XEvent e{};
    e.type = ClientMessage;
    e.xclient.display = m;
    e.xclient.window = child;
    e.xclient.message_type = atom(type);
    e.xclient.format = 32;
    const long data[5] = {(long) source, l1, l2, l3, l4};
    for (int i = 0; i < 5; ++i) e.xclient.data.l[i] = data[i];
    XSendEvent(m, child, 0, 0, &e);
    XFlush(m);
  };
  check(until([&] { return said > 8; }, 60), "and starts");
  send("XdndEnter", 5L << 24, (long) uriList, 0, 0);
  // A file manager goes on saying where the pointer is until it is told yes.
  for (int i = 0; i < 40 && !willTake; ++i) {
    const int had = statuses;
    send("XdndPosition", 0, (long) (200 + i) << 16 | 200, CurrentTime, (long) atom("XdndActionCopy"));
    until([&] { return statuses > had; }, 1.0);
    until([] { return false; }, 0.1);
  }
  check(willTake, "files dragged over it are welcome");
  // And a hand moves on a little before it lets go. The page answers in its
  // own process, and what it said counts from the next move.
  for (int i = 0; i < 5; ++i) {
    send("XdndPosition", 0, (long) (260 + i) << 16 | 200, CurrentTime, (long) atom("XdndActionCopy"));
    until([] { return false; }, 0.2);
  }
  send("XdndDrop", 0, CurrentTime, 0, 0);
  until([&] { return said < 8 && files.size() >= 2; }, 20);
  until([] { return false; }, 0.5);
  check(said == 2, "two files dropped for three purposes are two files");
  check(files.size() == 2 && files[0].purpose == "kick" && files[0].path == paths[0] && files[1].purpose == "snare" &&
            files[1].path == paths[1],
        "each reaches the plugin with its path, once");
  view.destroy();
  for (const std::string& p : paths) std::remove(p.c_str());
}

static void keysInAPage() {
  inItsOwn("the spacebar, which the page does not use", [] { aKey("<p>hi", XK_space, true, 1); });
  inItsOwn("a letter", [] { aKey("<p>hi", XK_k, true, 1); });
  inItsOwn("a key the page uses", [] {
    aKey("<script>addEventListener('keydown',function(e){e.preventDefault()})</script>", XK_space, false, 1);
  });
  inItsOwn("a letter typed in a text field", [] {
    aKey("<input id=a style='width:900px;height:600px'><script>a.oninput=function(){say(a.value?2:3)}</script>", XK_k, false, 2,
         true);
  });
  inItsOwn("a letter, when the page asked for the keyboard", [] {
    aKey("<script>addEventListener('load',function(){sonore.captureKeys(true)})</script>", XK_k, false, 1);
  });
}

int main(int argc, char** argv) {
  std::printf("── web editors on x11 ──\n");
  if (argc < 4)
    return std::printf("usage: web_editor_x11_test <plugin.clap> <plugin.vst3> <plugin.lv2>\n"), 2;
  // Held to the end. Xvfb starts itself afresh when its last client goes, and
  // each of the programs below would be the last: the next then found no server.
  if (!XOpenDisplay(nullptr)) return std::printf("  ---- SKIPPED: no display ----\n"), 0;
  bool here = false;
  for (const char* lib : {"libwebkit2gtk-4.1.so.0", "libwebkit2gtk-4.0.so.37"}) {
    // Asked in a child: GTK is not to be in this process, nor in the next ones.
    const pid_t child = fork();
    if (child == 0) _exit(dlopen(lib, RTLD_LAZY) ? 0 : 1);
    int status = 0;
    waitpid(child, &status, 0);
    here = here || (WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
  if (!here) return std::printf("  ---- SKIPPED: WebKitGTK is not installed ----\n"), 0;

  for (int i = 1; i <= 3; ++i) {
    const std::string path = argv[i];
    const std::string kind = i == 1 ? "CLAP" : i == 2 ? "VST3" : "LV2";
    inItsOwn((kind + ", in a host with no GLib loop").c_str(), [&] { anEditor(path, false); });
    inItsOwn((kind + ", in a host that runs one").c_str(), [&] { anEditor(path, true); });
    inItsOwn((kind + ", whose window goes first").c_str(), [&] { theParentGoesFirst(path, false); });
    inItsOwn((kind + ", whose window goes first, under GLib").c_str(),
             [&] { theParentGoesFirst(path, true); });
    inItsOwn((kind + ", unloaded while its page starts").c_str(), [&] { unloadedEarly(path, false); });
    inItsOwn((kind + ", unloaded while its page starts, under GLib").c_str(),
             [&] { unloadedEarly(path, true); });
    // An LV2 host says the scale as it opens the interface, which
    // lv2_x11_ui_test does; ours has no say in it afterwards.
    if (i != 3) inItsOwn((kind + ", on a dense screen").c_str(), [&] { onADenseScreen(path); });
    inItsOwn((kind + ", whose page dies").c_str(), [&] { thePageDies(path); });
  }
  keysInAPage();
  inItsOwn("files dropped on a page", droppedFiles);
  // What the pages store goes in a folder of this test's own.
  char store[] = "/tmp/sonore-web-XXXXXX";
  const bool stores = !std::getenv("XDG_DATA_HOME") && mkdtemp(store);
  if (stores) setenv("XDG_DATA_HOME", store, 1);
  if (argc > 5)
    inItsOwn("a folder's plugin, again and again", [&] { folderAgainAndAgain(argv[4]); });
  if (argc > 5)
    for (const bool glib : {false, true}) {
      const char* where = glib ? ", under GLib" : "";
      inItsOwn((std::string("two plugins with a folder each") + where).c_str(),
               [&] { foldersOfTwo(argv[4], argv[5], glib); });
      inItsOwn((std::string("one unloaded before the next") + where).c_str(),
               [&] { foldersInTurn(argv[4], argv[5], glib); });
      inItsOwn((std::string("a folder's plugin unloaded while its page starts") + where).c_str(),
               [&] { unloadedEarly(argv[4], glib); });
    }
  if (stores) {
    unsetenv("XDG_DATA_HOME");
    std::error_code ignored;
    std::filesystem::remove_all(store, ignored);
  }
  inItsOwn("the view by itself", theViewAlone);
  inItsOwn("in a GTK host", inAGtkHost);
  inItsOwn("beside another GTK", [&] { besideAnotherGtk(argv[1]); });

  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
#endif
