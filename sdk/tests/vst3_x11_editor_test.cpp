// SPDX-License-Identifier: Apache-2.0
// A VST3 plugin's own editor on X11, opened by a host.
//
// The mirror of clap_x11_editor_test, and only a host for the same reason. On
// Linux VST3 gives a plugin no clock and no events of its own: the host has an
// IRunLoop, the plugin asks the frame for it, and an editor that does not is a
// picture. So this calls the view when its socket or its timer says to and
// never otherwise.
//
//   vst3_x11_editor_test <plugin.so>
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("── vst3 editor on x11 ──\n  ---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <poll.h>
#include <vst3_c_api.h>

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
static bool same(const Steinberg_TUID a, const Steinberg_TUID b) {
  return std::memcmp(a, b, sizeof(Steinberg_TUID)) == 0;
}
static Steinberg_uint32 one(void*) { return 1; }

// ── The run loop, and the frame it is asked for through ─────────────────────
static bool g_offerLoop = true;
static int g_loopRefs = 0, g_fd = -1, g_timerMs = 0, g_fdCalls = 0;
static Steinberg_Linux_IEventHandler* g_events = nullptr;
static Steinberg_Linux_ITimerHandler* g_timer = nullptr;

static Steinberg_tresult loopQuery(void*, const Steinberg_TUID, void** obj) {
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
static Steinberg_uint32 loopAddRef(void*) { return (Steinberg_uint32) ++g_loopRefs; }
static Steinberg_uint32 loopRelease(void*) { return (Steinberg_uint32) --g_loopRefs; }
static Steinberg_tresult loopWatch(void*, Steinberg_Linux_IEventHandler* h, int fd) {
  h->lpVtbl->addRef(h);
  g_events = h;
  g_fd = fd;
  return Steinberg_kResultOk;
}
static Steinberg_tresult loopUnwatch(void*, Steinberg_Linux_IEventHandler* h) {
  if (h != g_events) return Steinberg_kInvalidArgument;
  g_events = nullptr;
  g_fd = -1;
  h->lpVtbl->release(h);
  return Steinberg_kResultOk;
}
static Steinberg_tresult loopTime(void*, Steinberg_Linux_ITimerHandler* h, Steinberg_uint64 ms) {
  h->lpVtbl->addRef(h);
  g_timer = h;
  g_timerMs = (int) ms;
  return Steinberg_kResultOk;
}
static Steinberg_tresult loopUntime(void*, Steinberg_Linux_ITimerHandler* h) {
  if (h != g_timer) return Steinberg_kInvalidArgument;
  g_timer = nullptr;
  g_timerMs = 0;
  h->lpVtbl->release(h);
  return Steinberg_kResultOk;
}
static Steinberg_Linux_IRunLoopVtbl g_loopVtbl = {loopQuery, loopAddRef, loopRelease, loopWatch,
                                                  loopUnwatch, loopTime, loopUntime};
static Steinberg_Linux_IRunLoop g_loop = {&g_loopVtbl};

static Steinberg_tresult frameQuery(void* self, const Steinberg_TUID iid, void** obj) {
  *obj = nullptr;
  if (g_offerLoop && same(iid, Steinberg_Linux_IRunLoop_iid)) {
    ++g_loopRefs;
    *obj = &g_loop;
  } else if (same(iid, Steinberg_IPlugFrame_iid) || same(iid, Steinberg_FUnknown_iid)) {
    *obj = self;
  }
  return *obj ? Steinberg_kResultOk : Steinberg_kNoInterface;
}
static Steinberg_tresult frameResize(void*, Steinberg_IPlugView*, Steinberg_ViewRect*) {
  return Steinberg_kResultFalse;
}
static Steinberg_IPlugFrameVtbl g_frameVtbl = {frameQuery, one, one, frameResize};
static Steinberg_IPlugFrame g_frame = {&g_frameVtbl};

// ── What the host is told about edits ───────────────────────────────────────
static int g_begins = 0, g_edits = 0, g_ends = 0;
static double g_lastEdit = -1.0;
static Steinberg_Vst_ParamID g_lastId = 0xFFFFFFFFu;
static bool g_inOrder = true;

static Steinberg_tresult handlerQuery(void*, const Steinberg_TUID, void** obj) {
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
static Steinberg_tresult handlerBegin(void*, Steinberg_Vst_ParamID) {
  ++g_begins;
  return Steinberg_kResultOk;
}
static Steinberg_tresult handlerPerform(void*, Steinberg_Vst_ParamID id, double value) {
  g_lastId = id;
  ++g_edits;
  g_lastEdit = value;
  if (g_begins != g_ends + 1) g_inOrder = false;
  return Steinberg_kResultOk;
}
static Steinberg_tresult handlerEnd(void*, Steinberg_Vst_ParamID) {
  ++g_ends;
  return Steinberg_kResultOk;
}
static Steinberg_tresult handlerRestart(void*, Steinberg_int32) { return Steinberg_kResultOk; }
static Steinberg_Vst_IComponentHandlerVtbl g_handlerVtbl = {
    handlerQuery, one, one, handlerBegin, handlerPerform, handlerEnd, handlerRestart};
static Steinberg_Vst_IComponentHandler g_handler = {&g_handlerVtbl};

static double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

/** A host's main loop, for `ms`. */
static void run(double ms) {
  const double end = nowMs() + ms;
  double due = nowMs() + g_timerMs;
  while (nowMs() < end) {
    pollfd p{g_fd, POLLIN, 0};
    const double until = g_timerMs > 0 && due < end ? due : end;
    const int wait = (int) (until - nowMs()) + 1;
    if (poll(&p, 1, wait > 0 ? wait : 0) > 0 && g_events) {
      ++g_fdCalls;
      g_events->lpVtbl->onFDIsSet(g_events, g_fd);
    }
    if (g_timer && nowMs() >= due) {
      g_timer->lpVtbl->onTimer(g_timer);
      due = nowMs() + g_timerMs;
    }
  }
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

static Window childOf(::Display* d, Window parent) {
  Window root = 0, up = 0, *children = nullptr;
  unsigned count = 0;
  XQueryTree(d, parent, &root, &up, &children, &count);
  const Window child = count > 0 ? children[0] : 0;
  if (children) XFree(children);
  return child;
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
  std::printf("── vst3 editor on x11 ──\n");
  if (argc < 2) return 2;
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) {
    std::printf("  ---- SKIPPED: no X display ----\n");
    return 0;
  }
  void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  auto enter = lib ? (bool (*)(void*)) dlsym(lib, "ModuleEntry") : nullptr;
  auto getFactory = lib ? (Steinberg_IPluginFactory * (*) ()) dlsym(lib, "GetPluginFactory") : nullptr;
  check(enter && getFactory && enter(lib), "the plugin loads");
  if (!getFactory) return 1;
  Steinberg_IPluginFactory* factory = getFactory();
  Steinberg_PClassInfo info{};
  factory->lpVtbl->getClassInfo(factory, 0, &info);
  Steinberg_Vst_IComponent* component = nullptr;
  factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                  (Steinberg_FIDString) Steinberg_Vst_IComponent_iid,
                                  (void**) &component);
  Steinberg_Vst_IEditController* controller = nullptr;
  if (component) {
    component->lpVtbl->initialize(component, nullptr);
    component->lpVtbl->queryInterface(component, Steinberg_Vst_IEditController_iid,
                                      (void**) &controller);
  }
  check(controller != nullptr, "and has a controller");
  if (!controller) return 1;
  controller->lpVtbl->setComponentHandler(controller, &g_handler);
  Steinberg_Vst_ParameterInfo param{};
  controller->lpVtbl->getParameterInfo(controller, 0, &param);

  int width = 0, height = 0;
  Window parent = 0;
  Steinberg_IPlugView* view = nullptr;
  const auto open = [&] {
    view = controller->lpVtbl->createView(controller, "editor");
    if (!view) return false;
    Steinberg_ViewRect rect{};
    view->lpVtbl->getSize(view, &rect);
    width = rect.right - rect.left;
    height = rect.bottom - rect.top;
    parent = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, (unsigned) width,
                                 (unsigned) height, 0, 0, 0);
    XMapWindow(d, parent);
    XSync(d, 0);
    view->lpVtbl->setFrame(view, &g_frame);
    return view->lpVtbl->attached(view, (void*) (uintptr_t) parent,
                                  Steinberg_kPlatformTypeX11EmbedWindowID) == Steinberg_kResultOk;
  };
  const auto close = [&](bool frameFirst) {
    if (frameFirst) view->lpVtbl->setFrame(view, nullptr);
    view->lpVtbl->removed(view);
    if (!frameFirst) view->lpVtbl->setFrame(view, nullptr);
    view->lpVtbl->release(view);
  };

  std::printf("\n-- a host with a run loop --\n");
  check(open(), "the editor opens");
  check(g_fd >= 0 && g_timer != nullptr, "and asks the run loop for its socket and for the time");

  controller->lpVtbl->setParamNormalized(controller, param.id, 0.0);
  run(300);
  auto before = picture(d, parent, width, height);
  controller->lpVtbl->setParamNormalized(controller, param.id, 1.0);
  run(300);
  check(!before.empty() && picture(d, parent, width, height) != before,
        "a knob follows automation with the mouse still");

  // Every part of the window in turn, until the host hears of one. Where the
  // knobs are belongs to the editor's layout, not to this, and a drag that only
  // changed the picture may have folded a section. From the bottom up and in small steps, which meets
  // a slider before the heading over it: a press on a heading folds what is
  // under it, and from the top a slow machine could fold everything away.
  controller->lpVtbl->setParamNormalized(controller, param.id, 0.5);
  run(100);
  before = picture(d, parent, width, height);
  const Window child = childOf(d, parent);
  bool moved = false;
  int pressedX = 0, pressedY = 0;
  for (const int x : {(int) width / 2, (int) width / 4, (int) width * 3 / 4})
    for (int y = (int) height - 10; child && g_edits == 0 && y > 20; y -= 8) {
      pressedX = x;
      pressedY = y;
      mouse(d, child, ButtonPress, x, y);
      for (int i = 1; i <= 6; ++i) mouse(d, child, MotionNotify, x + i * 5, y - i * 5);
      mouse(d, child, ButtonRelease, x + 30, y - 30);
      run(60);
      moved = moved || picture(d, parent, width, height) != before;
    }
  check(moved, "and a drag moves something");
  check(g_edits > 0, "which the host is told, or it could not record or undo it");
  check(g_begins > 0 && g_begins == g_ends && g_inOrder, "as one gesture, begun before and ended after");
  check(g_lastEdit >= 0.0 && g_lastEdit <= 1.0, "in the host's own units");

  // A host that asks which parameter the pointer is on, as Cubase's AI Knob does.
  {
    Steinberg_Vst_IParameterFinder* finder = nullptr;
    view->lpVtbl->queryInterface(view, Steinberg_Vst_IParameterFinder_iid, (void**) &finder);
    check(finder != nullptr, "the host can ask what is under the pointer");
    if (finder) {
      Steinberg_Vst_ParamID id = 12345;
      check(finder->lpVtbl->findParameter(finder, pressedX, pressedY, &id) == Steinberg_kResultOk &&
                id == g_lastId,
            "and is told the parameter that a drag from there moved");
      id = 12345;
      check(finder->lpVtbl->findParameter(finder, -5, 10, &id) != Steinberg_kResultOk &&
                finder->lpVtbl->findParameter(finder, 1, 1, &id) != Steinberg_kResultOk && id == 12345 &&
                finder->lpVtbl->findParameter(finder, 1, 1, nullptr) != Steinberg_kResultOk,
            "off the editor, or where there is no control, there is none");
      finder->lpVtbl->release(finder);
    }
  }

  close(false);
  check(g_fd < 0 && !g_timer && g_loopRefs == 0, "closing gives everything back");
  XDestroyWindow(d, parent);
  check(open(), "it opens again");
  close(true);
  check(g_fd < 0 && !g_timer && g_loopRefs == 0, "and closes when the host takes its frame first");
  XDestroyWindow(d, parent);
  check(open(), "it opens again");
  {
    const Window first = parent;
    parent = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, (unsigned) width, (unsigned) height,
                                 0, 0, 0);
    XMapWindow(d, parent);
    XSync(d, 0);
    check(view->lpVtbl->attached(view, (void*) (uintptr_t) parent,
                                 Steinberg_kPlatformTypeX11EmbedWindowID) == Steinberg_kResultOk &&
              g_loopRefs == 1 && childOf(d, first) == 0 && childOf(d, parent) != 0,
          "moved to another window it is only there, and asked for once");
    XDestroyWindow(d, first);
  }
  view->lpVtbl->release(view);
  check(g_fd < 0 && !g_timer && g_loopRefs == 0 && childOf(d, parent) == 0,
        "and when the host lets go of it without a word");
  XDestroyWindow(d, parent);

  std::printf("\n-- a host that destroys its window before the editor --\n");
  open();
  XDestroyWindow(d, parent);
  XSync(d, 0);
  g_fdCalls = 0;
  run(200);
  check(g_fdCalls < 20, "the editor lives, and does not ask to be called in a loop");
  close(false);

  std::printf("\n-- a host that lets go of the plugin before the editor --\n");
  {
    Steinberg_Vst_IComponent* other = nullptr;
    factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                    (Steinberg_FIDString) Steinberg_Vst_IComponent_iid,
                                    (void**) &other);
    other->lpVtbl->initialize(other, nullptr);
    Steinberg_Vst_IEditController* const kept = controller;
    other->lpVtbl->queryInterface(other, Steinberg_Vst_IEditController_iid, (void**) &controller);
    open();
    controller->lpVtbl->release(controller);
    controller = kept;
    other->lpVtbl->terminate(other);
    other->lpVtbl->release(other);
    check(g_fd < 0 && !g_timer && g_loopRefs == 0, "gets everything back then");
    view->lpVtbl->setFrame(view, nullptr);
    view->lpVtbl->removed(view);
    view->lpVtbl->release(view);
    XDestroyWindow(d, parent);
  }

  // The desktop at 150% and a host that never mentions it: the editor is the
  // size the host was told, not the screen's idea of it cut to that window.
  std::printf("\n-- a desktop at 150%%, and a host that does not say so --\n");
  {
    const char dpi[] = "Xft.dpi:\t144\n";
    XChangeProperty(d, DefaultRootWindow(d), XA_RESOURCE_MANAGER, XA_STRING, 8, PropModeReplace,
                    (const unsigned char*) dpi, (int) sizeof(dpi) - 1);
    XSync(d, 0);
    const int plain = width;
    check(open() && width == plain, "it is told the plain size");
    run(100);
    XWindowAttributes at{};
    if (const Window drawn = childOf(d, parent)) XGetWindowAttributes(d, drawn, &at);
    std::printf("  ---- %dx%d, for a host that was told %dx%d ----\n", at.width, at.height, width, height);
    check(at.width == width && at.height == height, "and the editor is that size");
    close(true);
    XDestroyWindow(d, parent);
    XDeleteProperty(d, DefaultRootWindow(d), XA_RESOURCE_MANAGER);
    XSync(d, 0);
  }

  std::printf("\n-- a host with no run loop --\n");
  g_offerLoop = false;
  check(!open(), "is told there is no editor, rather than shown a dead one");
  view->lpVtbl->setFrame(view, nullptr);
  view->lpVtbl->release(view);
  XDestroyWindow(d, parent);

  controller->lpVtbl->setComponentHandler(controller, nullptr);
  controller->lpVtbl->release(controller);
  component->lpVtbl->terminate(component);
  component->lpVtbl->release(component);
  XCloseDisplay(d);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE VST3 X11 EDITOR TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
#endif
