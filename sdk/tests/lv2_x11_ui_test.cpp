// SPDX-License-Identifier: Apache-2.0
// An LV2 plugin's own interface on X11, opened by a host.
//
// Only a host, as clap_x11_editor_test and vst3_x11_editor_test are. LV2 gives an interface less than either: a
// window, a function to write ports with, and a call to idle(). So this calls
// idle() and port_event() and nothing else.
//
//   lv2_x11_ui_test <bundle.lv2> <plugin.so> [--expect-keys]
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("── lv2 interface on x11 ──\n  ---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout); // an X error ends the process, and this is what is left
}

// ── The ABI, written from LV2's ui.h rather than taken from the SDK ──────────
#define UI_URI "http://lv2plug.in/ns/extensions/ui#"
struct Feature {
  const char* uri;
  void* data;
};
using Write = void (*)(void*, uint32_t port, uint32_t size, uint32_t protocol, const void*);
struct Descriptor {
  const char* uri;
  void* (*instantiate)(const Descriptor*, const char*, const char*, Write, void*, void** widget,
                       const Feature* const*);
  void (*cleanup)(void*);
  void (*port_event)(void*, uint32_t port, uint32_t size, uint32_t format, const void*);
  const void* (*extension_data)(const char*);
};
struct Idle {
  int (*idle)(void*);
};
struct Touch {
  void* handle;
  void (*touch)(void*, uint32_t port, bool grabbed);
};
struct Resize {
  void* handle;
  int (*resize)(void*, int, int);
};
struct UridMap {
  void* handle;
  uint32_t (*map)(void*, const char*);
};
struct HostAtom {
  uint32_t size, type;
};

static uint32_t mapUri(void*, const char* uri) {
  static std::vector<std::string> known;
  for (size_t i = 0; i < known.size(); ++i)
    if (known[i] == uri) return (uint32_t) i + 1;
  known.push_back(uri);
  return (uint32_t) known.size();
}

// ── What the host was told ──────────────────────────────────────────────────
static int g_grabs = 0, g_releases = 0, g_writes = 0, g_noteOns = 0, g_noteOffs = 0;
static bool g_inOrder = true, g_wellFormed = true, g_notesFit = true;
static int g_width = 0, g_height = 0;

static void onWrite(void*, uint32_t port, uint32_t size, uint32_t protocol, const void* data) {
  if (protocol == 0) {
    ++g_writes;
    if (size != sizeof(float) || port > 64) g_wellFormed = false;
    if (g_grabs != g_releases + 1) g_inOrder = false;
    return;
  }
  const auto* atom = (const HostAtom*) data;
  if (protocol != mapUri(nullptr, "http://lv2plug.in/ns/ext/atom#eventTransfer") ||
      size != sizeof(HostAtom) + atom->size ||
      atom->type != mapUri(nullptr, "http://lv2plug.in/ns/ext/midi#MidiEvent") || atom->size != 3) {
    g_notesFit = false;
    return;
  }
  const auto* midi = (const uint8_t*) (atom + 1);
  if (midi[0] == 0x90 && midi[2] > 0) ++g_noteOns;
  else if (midi[0] == 0x80) ++g_noteOffs;
  else g_notesFit = false;
}
static void onTouch(void*, uint32_t, bool grabbed) { ++(grabbed ? g_grabs : g_releases); }
static int onResize(void*, int width, int height) {
  g_width = width;
  g_height = height;
  return 0;
}
static int g_tookWidth = 0, g_tookHeight = 0;
static int onSizeTaken(void*, int width, int height) {
  g_tookWidth = width;
  g_tookHeight = height;
  return 0;
}

static std::string readFile(const std::string& path) {
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

static std::vector<unsigned long> picture(::Display* d, Window w, int width, int height) {
  std::vector<unsigned long> out;
  XImage* image = XGetImage(d, w, 0, 0, (unsigned) width, (unsigned) height, AllPlanes, ZPixmap);
  if (!image) return out;
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x) out.push_back(XGetPixel(image, x, y));
  XDestroyImage(image);
  return out;
}

static void mouse(::Display* d, Window w, int type, int x, int y) {
  XEvent e{};
  e.type = type;
  if (type == MotionNotify) {
    e.xmotion.window = w;
    e.xmotion.x = e.xmotion.x_root = x;
    e.xmotion.y = e.xmotion.y_root = y;
    e.xmotion.state = Button1Mask;
    e.xmotion.same_screen = 1;
  } else {
    e.xbutton.window = w;
    e.xbutton.x = e.xbutton.x_root = x;
    e.xbutton.y = e.xbutton.y_root = y;
    e.xbutton.button = Button1;
    e.xbutton.state = type == ButtonRelease ? Button1Mask : 0;
    e.xbutton.same_screen = 1;
  }
  XSendEvent(d, w, 0, 0, &e);
  XFlush(d);
}

int main(int argc, char** argv) {
  std::printf("── lv2 interface on x11 ──\n");
  if (argc < 3) return 2;
  const bool expectKeys = argc > 3 && std::strcmp(argv[3], "--expect-keys") == 0;
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) {
    std::printf("  ---- SKIPPED: no X display ----\n");
    return 0;
  }
  const std::string manifest = readFile(std::string(argv[1]) + "/manifest.ttl");
  check(manifest.find("a ui:X11UI") != std::string::npos, "the bundle offers an X11 interface");
  void* lib = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
  auto entry =
      lib ? (const Descriptor* (*) (uint32_t)) dlsym(lib, "lv2ui_descriptor") : nullptr;
  const Descriptor* ui = entry ? entry(0) : nullptr;
  check(ui != nullptr, "and its binary has one");
  if (!ui) return 1;
  check(manifest.find(std::string("<") + ui->uri + ">") != std::string::npos,
        "by the name the bundle gives it");
  const auto* idle = (const Idle*) ui->extension_data(UI_URI "idleInterface");
  check(idle && idle->idle, "which can be idled");

  void* widget = nullptr;
  const Feature* none[] = {nullptr};
  check(!ui->instantiate(ui, "urn:test", argv[1], onWrite, nullptr, &widget, none) && !widget,
        "a host with no window to offer is refused");

  const Window parent = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 900, 700, 0, 0, 0);
  XMapWindow(d, parent);
  XSync(d, 0);
  Touch touch{nullptr, onTouch};
  Resize resize{nullptr, onResize};
  UridMap map{nullptr, mapUri};
  Feature fParent{UI_URI "parent", (void*) (uintptr_t) parent}, fTouch{UI_URI "touch", &touch},
      fResize{UI_URI "resize", &resize}, fMap{"http://lv2plug.in/ns/ext/urid#map", &map};
  const Feature* all[] = {&fParent, &fTouch, &fResize, &fMap, nullptr};
  void* handle = ui->instantiate(ui, "urn:test", argv[1], onWrite, nullptr, &widget, all);
  check(handle != nullptr, "the interface opens");
  if (!handle || !idle) return 1;

  const auto child = (Window) (uintptr_t) widget;
  Window root = 0, up = 0, *children = nullptr;
  unsigned count = 0;
  XQueryTree(d, child, &root, &up, &children, &count);
  if (children) XFree(children);
  check(up == parent, "inside the host's window, which is told which one it is");
  check(g_width > 100 && g_height > 100 && g_width <= 900 && g_height <= 700,
        "and what size it wants to be");

  bool alive = true;
  const auto run = [&](int ms) {
    for (; ms > 0; ms -= 20) {
      if (idle->idle(handle) != 0) alive = false;
      usleep(20000);
    }
  };
  const auto tell = [&](uint32_t port, float value) {
    ui->port_event(handle, port, sizeof(float), 0, &value);
  };

  tell(0, -1000.0f); // clamped to wherever the bottom is
  run(300);
  auto before = picture(d, child, g_width, g_height);
  tell(0, 1000.0f);
  run(300);
  check(!before.empty() && picture(d, child, g_width, g_height) != before,
        "a knob goes where the host says, with the mouse still");
  check(g_writes == 0, "and does not say it back");

  // What a careless host might send.
  const double wide = 1.0;
  const HostAtom stray{64, 9};
  ui->port_event(handle, 0, sizeof(wide), 0, &wide);
  ui->port_event(handle, 0, sizeof(float), 7, &wide);
  ui->port_event(handle, 9999, sizeof(float), 0, &wide);
  ui->port_event(handle, 0, sizeof(float), 0, nullptr);
  ui->port_event(handle, 5, sizeof(stray), 3, &stray);
  run(60);

  // Over the whole window. Where things are is the editor's business.
  for (int y = 20; y < g_height - 5; y += expectKeys ? 20 : 40)
    for (int x = 30; x < g_width - 20; x += 60) {
      mouse(d, child, ButtonPress, x, y);
      for (int i = 1; i <= 4; ++i) mouse(d, child, MotionNotify, x + i * 5, y - i * 5);
      mouse(d, child, ButtonRelease, x + 20, y - 20);
      if (idle->idle(handle) != 0) alive = false;
    }
  run(100);
  std::printf("  ---- %d writes, %d grabs, %d notes ----\n", g_writes, g_grabs, g_noteOns);
  check(g_writes > 0 && g_wellFormed, "a drag writes the port");
  check(g_grabs > 0 && g_grabs == g_releases && g_inOrder,
        "between taking hold of it and letting go");
  if (expectKeys) check(g_noteOns > 0, "the keyboard sends notes");
  else check(g_noteOns == 0, "an effect has no keyboard");
  check(g_noteOns == g_noteOffs && g_notesFit, "each let go of, in a form a host can pass on");
  check(alive, "and the interface never asked to be closed");
  ui->cleanup(handle);

  // A host on a dense screen, which says so.
  struct Option {
    int32_t context;
    uint32_t subject, key, size, type;
    const void* value;
  };
  const float twice = 2.0f, absurd = -3.0f;
  const int oneWidth = g_width, oneHeight = g_height;
  const auto sized = [&](const float* scale) {
    const Option options[] = {{0, 0, mapUri(nullptr, UI_URI "updateRate"), 4, 9999, &twice},
                              {0, 0, mapUri(nullptr, UI_URI "scaleFactor"), 4,
                               mapUri(nullptr, "http://lv2plug.in/ns/ext/atom#Float"), scale},
                              {0, 0, 0, 0, 0, nullptr}};
    const Feature fOptions{"http://lv2plug.in/ns/ext/options#options", (void*) options};
    const Feature* dense[] = {&fParent, &fResize, &fMap, &fOptions, nullptr};
    g_width = g_height = 0;
    handle = ui->instantiate(ui, "urn:test", argv[1], onWrite, nullptr, &widget, dense);
    if (!handle) return false;
    run(100);
    XWindowAttributes a{};
    XGetWindowAttributes(d, (Window) (uintptr_t) widget, &a);
    ui->cleanup(handle);
    return a.width == g_width && a.height == g_height;
  };
  check(sized(&twice) && g_width == oneWidth * 2 && g_height == oneHeight * 2,
        "a host that says a pixel is two gets an interface twice the size");
  check(sized(&absurd) && g_width == oneWidth && g_height == oneHeight,
        "and one that says nonsense is not believed");

  // Resized by its host to less than it can be. Any other host hears nothing
  // of the size it took instead, as some take ui:resize for a minimum; this
  // SDK's own offers a feature to be told by.
  const auto* sizer = (const Resize*) ui->extension_data(UI_URI "resize");
  Resize taken{nullptr, onSizeTaken};
  const Feature fTaken{"urn:sonorie:ui:sizeTaken", &taken};
  for (const bool ours : {false, true}) {
    const Feature* offered[] = {&fParent, &fResize, &fMap, ours ? &fTaken : nullptr, nullptr};
    handle = ui->instantiate(ui, "urn:test", argv[1], onWrite, nullptr, &widget, offered);
    if (!handle || !sizer) {
      check(false, "it opens to be resized");
      break;
    }
    g_width = g_height = g_tookWidth = g_tookHeight = 0;
    const bool took = sizer->resize(handle, 640, 40) == 0;
    run(60);
    XWindowAttributes a{};
    XSync(d, 0);
    XGetWindowAttributes(d, (Window) (uintptr_t) widget, &a);
    std::printf("  ---- 640x40 is %dx%d; ui:resize %dx%d, told %dx%d ----\n", a.width, a.height, g_width,
                g_height, g_tookWidth, g_tookHeight);
    check(took && a.width == 640 && a.height > 40 && g_width == 0 && g_height == 0,
          ours ? "nor does this SDK's host get a request for it" : "a host that sizes it gets no request back");
    check(ours ? g_tookWidth == a.width && g_tookHeight == a.height : g_tookWidth == 0,
          ours ? "but is told the size it took" : "and nothing else");
    ui->cleanup(handle);
  }

  // A host that is less than polite: no optional features, and its own window
  // destroyed while the interface is still in it.
  const Feature* least[] = {&fParent, nullptr};
  handle = ui->instantiate(ui, "urn:test", argv[1], onWrite, nullptr, &widget, least);
  check(handle != nullptr, "it opens for a host that offers only a window");
  if (handle) {
    alive = true;
    mouse(d, (Window) (uintptr_t) widget, ButtonPress, 60, 60);
    mouse(d, (Window) (uintptr_t) widget, ButtonRelease, 60, 60);
    run(60);
    check(alive, "and works there");
    XDestroyWindow(d, parent);
    XSync(d, 0);
    run(100);
    check(!alive, "a host that destroys the window is told the interface is gone");
    ui->cleanup(handle);
  }
  XCloseDisplay(d);

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE LV2 X11 UI TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
#endif
