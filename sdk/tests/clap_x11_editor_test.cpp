// SPDX-License-Identifier: Apache-2.0
// A CLAP plugin's own editor on X11, opened by a host.
//
// x11_window_test drives the window and calls it whenever it likes. A host
// does not: it calls when the socket has something or when a timer it granted
// goes off, and never otherwise. So this one is only a host. It loads a built
// plugin, gives the editor a window, and waits in poll() like a real one.
//
//   clap_x11_editor_test <plugin.clap>
//
// Skips loudly without X11's headers or a display, as x11_window_test does.
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("── clap editor on x11 ──\n  ---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <clap/clap.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout); // an X error ends the process, and this is what is left
}

static bool g_offerFd = true, g_offerTimer = true;
static int g_fd = -1, g_timerMs = 0, g_fdCalls = 0;

/** Registered and not given back, and given back after it was closed. */
static int g_held = 0, g_dead = 0;

static bool registerFd(const clap_host_t*, int fd, clap_posix_fd_flags_t) {
  g_fd = fd;
  ++g_held;
  return true;
}
static bool modifyFd(const clap_host_t*, int, clap_posix_fd_flags_t) { return true; }
static bool unregisterFd(const clap_host_t*, int fd) {
  g_fd = -1;
  --g_held;
  if (fcntl(fd, F_GETFD) < 0) ++g_dead;
  return true;
}
static bool registerTimer(const clap_host_t*, uint32_t ms, clap_id* id) {
  g_timerMs = (int) ms;
  *id = 7;
  ++g_held;
  return true;
}
static bool unregisterTimer(const clap_host_t*, clap_id) {
  g_timerMs = 0;
  --g_held;
  return true;
}

/** This host is idle: it calls the plugin about parameters when the plugin
 *  asks it to, which is what a host with its transport stopped does. */
static bool g_flushAsked = false;
static int g_processAsked = 0;
static void rescan(const clap_host_t*, clap_param_rescan_flags) {}
static void clearParam(const clap_host_t*, clap_id, clap_param_clear_flags) {}
static void askFlush(const clap_host_t*) { g_flushAsked = true; }
static void askProcess(const clap_host_t*) { ++g_processAsked; }

static const void* hostExtension(const clap_host_t*, const char* id) {
  static const clap_host_params_t params = {rescan, clearParam, askFlush};
  if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) return &params;
  static const clap_host_posix_fd_support_t fds = {registerFd, modifyFd, unregisterFd};
  static const clap_host_timer_support_t timers = {registerTimer, unregisterTimer};
  if (g_offerFd && std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT) == 0) return &fds;
  if (g_offerTimer && std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0) return &timers;
  return nullptr;
}
static void nothing(const clap_host_t*) {}

static double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

/** What the plugin said about its parameters: values heard, and gestures. */
static int g_values = 0, g_begins = 0, g_ends = 0;
static bool hearEvent(const clap_output_events_t*, const clap_event_header_t* e) {
  g_values += e->type == CLAP_EVENT_PARAM_VALUE;
  g_begins += e->type == CLAP_EVENT_PARAM_GESTURE_BEGIN;
  g_ends += e->type == CLAP_EVENT_PARAM_GESTURE_END;
  return true;
}
static uint32_t noEvents(const clap_input_events_t*) { return 0; }
static const clap_event_header_t* noEvent(const clap_input_events_t*, uint32_t) { return nullptr; }
static const clap_input_events_t g_silence = {nullptr, noEvents, noEvent};
static const clap_output_events_t g_ear = {nullptr, hearEvent};

static void flush(const clap_plugin_t* plugin) {
  g_flushAsked = false;
  ((const clap_plugin_params_t*) plugin->get_extension(plugin, CLAP_EXT_PARAMS))
      ->flush(plugin, &g_silence, &g_ear);
}

/** The left button, as the server would report it. */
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

/** A host's main loop, for `ms`. */
static void run(const clap_plugin_t* plugin, double ms) {
  const auto* fds =
      (const clap_plugin_posix_fd_support_t*) plugin->get_extension(plugin, CLAP_EXT_POSIX_FD_SUPPORT);
  const auto* timers =
      (const clap_plugin_timer_support_t*) plugin->get_extension(plugin, CLAP_EXT_TIMER_SUPPORT);
  const double end = nowMs() + ms;
  double due = nowMs() + g_timerMs;
  while (nowMs() < end) {
    pollfd p{g_fd, POLLIN, 0};
    const double until = g_timerMs > 0 && due < end ? due : end;
    const int wait = (int) (until - nowMs()) + 1;
    if (poll(&p, 1, wait > 0 ? wait : 0) > 0 && g_fd >= 0) {
      ++g_fdCalls;
      fds->on_fd(plugin, g_fd, CLAP_POSIX_FD_READ);
    }
    if (g_timerMs > 0 && nowMs() >= due) {
      timers->on_timer(plugin, 7);
      due = nowMs() + g_timerMs;
    }
    if (g_flushAsked) flush(plugin);
  }
}

/** The host moves a parameter, as automation does. */
static uint32_t oneEvent(const clap_input_events_t*) { return 1; }
static const clap_event_header_t* theEvent(const clap_input_events_t* list, uint32_t) {
  return (const clap_event_header_t*) list->ctx;
}
static bool dropEvent(const clap_output_events_t*, const clap_event_header_t*) { return true; }
static void automate(const clap_plugin_t* plugin, clap_id id, double value) {
  clap_event_param_value_t e{};
  e.header.size = sizeof(e);
  e.header.type = CLAP_EVENT_PARAM_VALUE;
  e.param_id = id;
  e.note_id = -1;
  e.port_index = e.channel = e.key = -1;
  e.value = value;
  const clap_input_events_t in = {&e, oneEvent, theEvent};
  const clap_output_events_t out = {nullptr, dropEvent};
  ((const clap_plugin_params_t*) plugin->get_extension(plugin, CLAP_EXT_PARAMS))->flush(plugin, &in, &out);
}

/** What is on the screen, read back from the server. */
static std::vector<unsigned long> picture(::Display* d, Window w, int width, int height) {
  std::vector<unsigned long> out;
  XImage* image = XGetImage(d, w, 0, 0, (unsigned) width, (unsigned) height, AllPlanes, ZPixmap);
  if (!image) return out;
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x) out.push_back(XGetPixel(image, x, y));
  XDestroyImage(image);
  return out;
}

int main(int argc, char** argv) {
  std::printf("── clap editor on x11 ──\n");
  if (argc < 2) return 2;
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) {
    std::printf("  ---- SKIPPED: no X display ----\n");
    return 0;
  }
  void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  const auto* entry = lib ? (const clap_plugin_entry_t*) dlsym(lib, "clap_entry") : nullptr;
  check(entry && entry->init(argv[1]), "the plugin loads");
  if (!entry) return 1;
  const auto* factory = (const clap_plugin_factory_t*) entry->get_factory(CLAP_PLUGIN_FACTORY_ID);

  static const clap_host_t host = {CLAP_VERSION_INIT, nullptr, "x11 editor test", "Sonore", "", "1",
                                   hostExtension, nothing, askProcess, nothing};
  const clap_plugin_t* plugin =
      factory->create_plugin(factory, &host, factory->get_plugin_descriptor(factory, 0)->id);
  check(plugin && plugin->init(plugin), "and starts");
  if (!plugin) return 1;
  const auto* gui = (const clap_plugin_gui_t*) plugin->get_extension(plugin, CLAP_EXT_GUI);
  const auto* params = (const clap_plugin_params_t*) plugin->get_extension(plugin, CLAP_EXT_PARAMS);
  clap_param_info_t info{};
  check(gui && params && params->get_info(plugin, 0, &info), "with an editor and a parameter");
  if (!gui || !params) return 1;

  uint32_t width = 0, height = 0;
  double scale = 0.0; // 0: a host that says nothing about it
  Window parent = 0;
  const auto embed = [&] {
    parent = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, width, height, 0, 0, 0);
    XMapWindow(d, parent);
    XSync(d, 0);
    clap_window_t w{};
    w.api = CLAP_WINDOW_API_X11;
    w.x11 = parent;
    return gui->set_parent(plugin, &w) && gui->show(plugin);
  };
  const auto open = [&] {
    if (!gui->create(plugin, CLAP_WINDOW_API_X11, false)) return false;
    if (scale > 0.0) gui->set_scale(plugin, scale);
    gui->get_size(plugin, &width, &height);
    return embed();
  };
  const auto followsAutomation = [&] {
    automate(plugin, info.id, info.min_value);
    run(plugin, 300);
    const auto before = picture(d, parent, (int) width, (int) height);
    automate(plugin, info.id, info.max_value);
    run(plugin, 300); // and nobody touches the mouse
    return !before.empty() && picture(d, parent, (int) width, (int) height) != before;
  };

  // Most hosts offer both. The socket is for input; only the timer says that
  // time has passed, and an editor that is not told shows a knob where it was.
  std::printf("\n-- a host with a socket watch and a timer --\n");
  check(open(), "the editor opens");
  check(g_fd >= 0, "it hands over its socket");
  check(g_timerMs > 0, "and asks for a timer as well");
  check(followsAutomation(), "a knob follows automation with the mouse still");
  {
    const Window first = parent;
    check(embed() && g_held == 2 && g_dead == 0 && followsAutomation(),
          "moved to another window it gives both back, and asks again");
    XDestroyWindow(d, first);
  }
  gui->destroy(plugin);
  check(g_fd < 0 && g_timerMs == 0 && g_held == 0, "closing gives both back");
  XDestroyWindow(d, parent);

  // Nothing is being processed here, so nobody is going to come and look for
  // what the user did. The plugin has to say there is something.
  std::printf("\n-- a host that is not processing --\n");
  check(open(), "the editor opens");
  run(plugin, 100);
  const auto child = [&] {
    Window root = 0, up = 0, *children = nullptr, first = 0;
    unsigned count = 0;
    XQueryTree(d, parent, &root, &up, &children, &count);
    if (count > 0) first = children[0];
    if (children) XFree(children);
    return first;
  };
  g_values = g_begins = g_ends = 0;
  // Every part of the window, until something is heard: where the knobs are is
  // the layout's business. From the bottom up and in small steps, which meets
  // a slider before the heading over it: a press on a heading folds what is
  // under it, and from the top a slow machine could fold everything away.
  for (const int x : {(int) width / 2, (int) width / 4, (int) width * 3 / 4})
    for (int y = (int) height - 10; g_values == 0 && y > 20; y -= 8) {
      mouse(d, child(), ButtonPress, x, y);
      for (int i = 1; i <= 4; ++i) mouse(d, child(), MotionNotify, x + i * 5, y - i * 5);
      mouse(d, child(), ButtonRelease, x + 20, y - 20);
      run(plugin, 15);
    }
  run(plugin, 50);
  check(g_values > 0, "a drag reaches it all the same");
  check(g_begins > 0 && g_begins == g_ends, "begun and ended");
  bool isInstrument = false;
  for (const char* const* f = plugin->desc->features; f && *f; ++f)
    if (std::strcmp(*f, CLAP_PLUGIN_FEATURE_INSTRUMENT) == 0) isInstrument = true;
  if (isInstrument) {
    // The on-screen keyboard. The host then flushes for some other reason
    // before it gets round to processing, and the note must outlive that.
    constexpr uint32_t kFrames = 256;
    static float left[kFrames], right[kFrames];
    float* channels[2] = {left, right};
    clap_audio_buffer_t out{};
    out.data32 = channels;
    out.channel_count = 2;
    clap_process_t block{};
    block.frames_count = kFrames;
    block.audio_outputs = &out;
    block.audio_outputs_count = 1;
    block.in_events = &g_silence;
    block.out_events = &g_ear;
    const auto loudest = [&](int blocks) {
      float peak = 0.0f;
      for (int b = 0; b < blocks; ++b) {
        plugin->process(plugin, &block);
        for (float v : left) peak = v > peak ? v : (-v > peak ? -v : peak);
      }
      return peak;
    };
    check(plugin->activate(plugin, 48000.0, 1, kFrames) && plugin->start_processing(plugin) &&
              loudest(20) < 1e-4f,
          "the instrument is quiet");
    g_processAsked = 0;
    int keyX = 0, keyY = 0;
    for (int y = (int) height - 10; g_processAsked == 0 && y > 20; y -= 10)
      for (int x = 30; g_processAsked == 0 && x < (int) width - 20; x += 60) {
        mouse(d, child(), ButtonPress, x, y);
        run(plugin, 10);
        if (g_processAsked > 0) {
          keyX = x;
          keyY = y;
          break;
        }
        mouse(d, child(), ButtonRelease, x, y);
        run(plugin, 5);
      }
    check(g_processAsked > 0, "a key on the screen asks to be heard");
    flush(plugin);
    check(loudest(20) > 1e-3f, "and is, though a flush came first");
    mouse(d, child(), ButtonRelease, keyX, keyY);
    run(plugin, 20);
    flush(plugin);
    loudest(48000 * 10 / (int) kFrames);
    check(loudest(20) < 1e-3f, "and so is letting it go");
    plugin->stop_processing(plugin);
    plugin->deactivate(plugin);
  }
  gui->destroy(plugin);
  XDestroyWindow(d, parent);

  // Hosts differ in which goes first, and both are allowed.
  std::printf("\n-- a host that destroys its window before the editor --\n");
  check(open(), "it opens again");
  run(plugin, 100);
  XDestroyWindow(d, parent);
  XSync(d, 0);
  g_fdCalls = 0;
  automate(plugin, info.id, info.min_value);
  run(plugin, 300);
  check(true, "the editor lives through automation with its window gone");
  check(g_fdCalls < 20, "without asking to be called back in a loop");
  gui->hide(plugin);
  gui->destroy(plugin);
  check(open(), "and closes, and opens in a new window");
  XDestroyWindow(d, parent);
  XSync(d, 0);
  gui->destroy(plugin);
  check(true, "and closes with nothing heard in between");

  // Everything a host says and hears here is in device pixels. An editor that
  // was opened without being told the scale takes them for its own units: it
  // opens the right size with everything in it half as big, and halves the
  // window the first time the host sizes it.
  const auto childIs = [&](uint32_t w, uint32_t h) {
    Window root = 0, up = 0, *children = nullptr;
    unsigned count = 0;
    XWindowAttributes at{};
    XQueryTree(d, parent, &root, &up, &children, &count);
    if (count > 0) XGetWindowAttributes(d, children[0], &at);
    if (children) XFree(children);
    std::printf("  ---- %dx%d, for a host that said %ux%u ----\n", at.width, at.height, w, h);
    return at.width == (int) w && at.height == (int) h;
  };
  // The desktop at 150% and a host that never mentions it: the editor is the
  // size the host was told, not the screen's idea of it cut to that window.
  std::printf("\n-- a desktop at 150%%, and a host that does not say so --\n");
  {
    const char dpi[] = "Xft.dpi:\t144\n";
    XChangeProperty(d, DefaultRootWindow(d), XA_RESOURCE_MANAGER, XA_STRING, 8, PropModeReplace,
                    (const unsigned char*) dpi, (int) sizeof(dpi) - 1);
    XSync(d, 0);
    const uint32_t plain = width;
    check(open() && width == plain, "it is told the plain size");
    run(plugin, 100);
    check(childIs(width, height), "and the editor is that size");
    gui->destroy(plugin);
    XDestroyWindow(d, parent);
    XDeleteProperty(d, DefaultRootWindow(d), XA_RESOURCE_MANAGER);
    XSync(d, 0);
  }

  std::printf("\n-- a host on a display at 200%% --\n");
  const uint32_t plainWidth = width;
  scale = 2.0;
  check(open() && width == plainWidth * 2, "it asks for twice the pixels");
  run(plugin, 100);
  check(childIs(width, height), "and fills them");
  check(gui->set_size(plugin, width, height), "a host that then sets that very size");
  run(plugin, 100);
  check(childIs(width, height), "changes nothing");
  gui->destroy(plugin);
  XDestroyWindow(d, parent);
  scale = 1.0;

  std::printf("\n-- a host with a timer only --\n");
  g_offerFd = false;
  g_offerTimer = true;
  check(open() && g_timerMs > 0 && followsAutomation(), "the timer alone is enough");
  gui->destroy(plugin);
  XDestroyWindow(d, parent);

  std::printf("\n-- a host with neither --\n");
  g_offerTimer = false;
  check(!open(), "is told there is no editor, rather than shown a dead one");
  gui->destroy(plugin);
  XDestroyWindow(d, parent);
  g_offerFd = g_offerTimer = true;

  plugin->destroy(plugin);
  entry->deinit();
  XCloseDisplay(d);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE CLAP X11 EDITOR TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
#endif
