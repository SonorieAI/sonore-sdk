// SPDX-License-Identifier: Apache-2.0
// OpenGL in an editor on a Mac: a screen of another scale, and what the render
// thread autoreleases. A window that is never put on the screen, and AppKit's
// own NSOpenGLContext with its `update` counted.
//
// It skips loudly where there is no desktop or no OpenGL.
#include <sonore/gfx/opengl.h>
#include <sonore/gfx/window_cocoa.h>

#include <atomic>
#include <cstdio>

using namespace sonore::gfx;
using cocoa::cls;
using cocoa::msg;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}
static SEL sel(const char* name) { return sel_registerName(name); }

static std::atomic<int> g_alive{0};
static void countedDealloc(id self, SEL command) {
  --g_alive;
  struct Super {
    id receiver;
    Class superClass;
  } to{self, (Class) cls("NSObject")};
  reinterpret_cast<void (*)(Super*, SEL)>(objc_msgSendSuper)(&to, command);
}

static void runLoop(double seconds) {
  id pool = msg<id>(msg<id>(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
  id loop = msg<id>(cls("NSRunLoop"), sel("currentRunLoop"));
  id until = msg<id>(cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), seconds);
  while (msg<double>(until, sel("timeIntervalSinceNow")) > 0.0)
    msg<BOOL>(loop, sel("runMode:beforeDate:"), nsax::string("kCFRunLoopDefaultMode"), until);
  msg<void>(pool, sel("drain"));
}

static double g_scaleNow = 2.0;
static double scaleNow(id, SEL) { return g_scaleNow; }
static std::atomic<int> g_contextUpdates{0};
static IMP g_realUpdate = nullptr;
static void countedUpdate(id self, SEL command) {
  ++g_contextUpdates;
  reinterpret_cast<void (*)(id, SEL)>(g_realUpdate)(self, command);
}
int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── OpenGL in an editor on a Mac ──\n");
  id screens = msg<id>(cls("NSScreen"), sel("screens"));
  if (!screens || msg<unsigned long>(screens, sel("count")) == 0) {
    std::printf("  ---- SKIPPED: no desktop to be a window on ----\n");
    return 0;
  }
  msg<BOOL>(msg<id>(cls("NSApplication"), sel("sharedApplication")), sel("setActivationPolicy:"), 2l);
  using Init = id (*)(id, SEL, cocoa::CGRect2, unsigned long, unsigned long, BOOL);
  id window = reinterpret_cast<Init>(objc_msgSend)(
      msg<id>(cls("NSWindow"), sel("alloc")), sel("initWithContentRect:styleMask:backing:defer:"),
      cocoa::CGRect2{{100.0, 100.0}, {300.0, 200.0}}, 1ul, 2ul, NO);
  msg<void>(window, sel("setReleasedWhenClosed:"), (BOOL) NO);
  Class moved = objc_allocateClassPair(object_getClass(window), "SonoreTestMovedWindow", 0);
  class_addMethod(moved, sel("backingScaleFactor"), (IMP) scaleNow, "d@:");
  objc_registerClassPair(moved);
  object_setClass(window, moved);
  Method update = class_getInstanceMethod((Class) cls("NSOpenGLContext"), sel("update"));
  g_realUpdate = method_setImplementation(update, (IMP) countedUpdate);
  struct Draws : OpenGLRenderer {
    std::atomic<int> frames{0};
    std::atomic<bool> asksCocoa{false};
    id counted = nullptr;
    void newOpenGLContextCreated() override {}
    void renderOpenGL() override {
      ++frames;
      if (!asksCocoa) return;
      ++g_alive;
      msg<id>(msg<id>(msg<id>(counted, sel("alloc")), sel("init")), sel("autorelease"));
    }
    void openGLContextClosing() override {}
  } draws;
  Class counted = objc_allocateClassPair((Class) cls("NSObject"), "SonoreTestCounted", 0);
  class_addMethod(counted, sel("dealloc"), (IMP) countedDealloc, "v@:");
  objc_registerClassPair(counted);
  draws.counted = (id) counted;
  Component page, area;
  page.addChild(&area);
  area.setBounds(sonore::gfx::Rect(10.0f, 10.0f, 100.0f, 80.0f));
  NativeWindowCocoa peer;
  peer.open(msg<id>(window, sel("contentView")), page, 300, 200);
  OpenGLContext gl;
  gl.setRenderer(&draws);
  gl.setContinuousRepainting(true);
  if (!gl.attachTo(area, peer.handle())) {
    std::printf("  ---- SKIPPED: no OpenGL here ----\n");
  } else {
    runLoop(0.4);
    g_contextUpdates = 0;
    runLoop(0.2);
    check(g_contextUpdates == 0, "nothing moved, and the context is left alone");
    g_scaleNow = 1.0;
    runLoop(0.4);
    check(gl.renderingScale() == 1.0f && g_contextUpdates > 0,
          "on a screen of another scale the context follows");
    draws.asksCocoa = true;
    const int first = draws.frames;
    for (int i = 0; i < 100 && draws.frames - first < 100; ++i) runLoop(0.1);
    const int drawn = draws.frames - first;
    std::printf("       %d frames, %d objects left\n", drawn, g_alive.load());
    check(drawn >= 100 && g_alive < 10, "what a frame autoreleases goes with the frame");
    gl.detach();
  }
  method_setImplementation(update, g_realUpdate);
  peer.close();
  page.removeChild(&area);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
