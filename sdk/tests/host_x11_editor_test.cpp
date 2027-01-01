// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: our own host, showing our own plugins' faces on Linux.
//
// host_test does this on Windows, where the system delivers a window's messages
// whoever made it. X11 calls nobody: the plugin has a socket and wants the time,
// and only the host can bring it either. A host that does not is told there is
// no editor, which is what this SDK's host was told by this SDK's plugins.
//
//   host_x11_editor_test <folder of plugins>
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("── hosted editors on x11 ──\n  ---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <unistd.h>

#include <sonore/host.h>

#include <string>
#include <vector>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout); // an X error ends the process, and this is what is left
}

static Window childOf(::Display* d, Window parent) {
  Window root = 0, up = 0, *children = nullptr, first = 0;
  unsigned count = 0;
  XSync(d, 0);
  XQueryTree(d, parent, &root, &up, &children, &count);
  if (count > 0) first = children[0];
  if (children) XFree(children);
  return first;
}

/** What is on the screen, read back from the server. */
static std::vector<unsigned long> picture(::Display* d, Window w, unsigned width, unsigned height) {
  std::vector<unsigned long> out;
  XSync(d, 0);
  XImage* image = XGetImage(d, w, 0, 0, width, height, AllPlanes, ZPixmap);
  if (!image) return out;
  for (unsigned y = 0; y < height; ++y)
    for (unsigned x = 0; x < width; ++x) out.push_back(XGetPixel(image, (int) x, (int) y));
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

static void idle(sonore::host::HostedPlugin& plugin, int ms) {
  for (int i = 0; i < ms / 5; ++i) {
    plugin.idleEditor();
    usleep(5000);
  }
}

// The host's window, which holds the synth's editor and what it is enlarged by.
static constexpr int kParentW = 1000, kParentH = 760;

int main(int argc, char** argv) {
  std::printf("── hosted editors on x11 ──\n");
  if (argc < 2) return 2;
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) {
    std::printf("  ---- SKIPPED: no X display ----\n");
    return 0;
  }
  const auto found = sonore::host::scanDirectory(argv[1]);
  for (const char* format : {"CLAP", "VST3", "LV2"}) {
    std::printf("\n-- %s --\n", format);
    // The synth: it asks for the native editor, so whether this machine has a
    // WebKitGTK does not come into it.
    const sonore::host::PluginDescription* pick = nullptr;
    for (const auto& p : found)
      if (p.format == format && p.name.find("Synth") != std::string::npos) pick = &p;
    auto plugin = pick ? sonore::host::loadPlugin(*pick) : nullptr;
    check(plugin && plugin->hasEditor(), "the plugin loads and has an editor");
    if (!plugin) continue;

    // Twice: what is registered for the first must be gone before the second.
    // And a third time where a pixel is worth two.
    uint32_t keptW = 0, keptH = 0;
    for (int round = 0; round < 3; ++round) {
      if (round == 2) check(plugin->setEditorScale(2.0), "told of a display at 200%");
      const Window parent = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, kParentW, kParentH, 0, 0, 0);
      XMapWindow(d, parent);
      XSync(d, 0);
      const bool opened = plugin->openEditor((void*) (uintptr_t) parent);
      check(opened, round == 0 ? "which opens" : "and opens again");
      if (!opened) {
        XDestroyWindow(d, parent);
        break;
      }
      idle(*plugin, 100);
      const Window child = childOf(d, parent);
      check(child != 0, "in the window it was given");
      uint32_t width = 0, height = 0;
      const bool sized = plugin->editorSize(width, height);
      const auto drawn = [&] {
        XWindowAttributes a{};
        XSync(d, 0);
        return child != 0 && XGetWindowAttributes(d, child, &a) != 0 && (uint32_t) a.width == width &&
               (uint32_t) a.height == height;
      };
      std::printf("  ---- %ux%u ----\n", width, height);
      check(sized && width > 100 && height > 100 && (round == 2 || (width <= kParentW && height <= kParentH)) && drawn(),
            "and says how big it is, which is how big its window is");
      if (round > 0)
        check(width == keptW * (uint32_t) round && height == keptH * (uint32_t) round,
              round == 1 ? "as large as it was closed" : "and twice as large as it was closed");

      if (child && round == 0) {
        std::vector<sonore::host::ParamEdit> edits;
        plugin->drainParameterEdits(edits);
        edits.clear();
        // Time, with the mouse still: a parameter the HOST moved is redrawn.
        const auto before = picture(d, parent, kParentW, kParentH);
        plugin->setParameterValue(0, plugin->parameter(0).maxValue);
        std::vector<float> l(64), r(64);
        float* out[2] = {l.data(), r.data()};
        plugin->prepare(48000.0, 64);
        sonore::AudioBlock<float> block(out, 2, 64);
        plugin->process(block);
        idle(*plugin, 200);
        check(!before.empty() && picture(d, parent, kParentW, kParentH) != before,
              "a knob follows the host with the mouse still");
        // Input, wherever a slider is: that is the layout's business.
        // From the bottom up and in small steps, which meets it before the
        // heading over it. A press on a heading folds what is under it, and a
        // sweep from the top on a slow machine folded everything away and then
        // found nothing to drag.
        plugin->drainParameterEdits(edits);
        edits.clear();
        bool moved = false;
        const auto heard = [&](int ms) {
          idle(*plugin, ms);
          plugin->drainParameterEdits(edits);
          for (const auto& e : edits)
            if (e.kind == sonore::host::ParamEdit::Kind::kValue) moved = true;
        };
        for (const int x : {(int) width / 2, (int) width / 4, (int) width * 3 / 4})
          for (int y = (int) height - 10; !moved && y > 20; y -= 8) {
            mouse(d, child, ButtonPress, x, y);
            for (int i = 1; i <= 4; ++i) mouse(d, child, MotionNotify, x + i * 5, y - i * 5);
            mouse(d, child, ButtonRelease, x + 20, y - 20);
            heard(15);
          }
        // A CLAP plugin that was playing a moment ago is asked a little later.
        for (int i = 0; !moved && i < 20; ++i) heard(50);
        check(moved, "and the host hears a drag");
      }
      if (round == 0) {
        const uint32_t wantW = width + 40, wantH = height + 30;
        const bool took = plugin->setEditorSize(wantW, wantH);
        idle(*plugin, 100);
        plugin->editorSize(width, height);
        check(took && width == wantW && height == wantH && drawn(), "made larger by its host, it is");
        // Lower than the plugin lets it be, which takes the nearest it does.
        // An LV2 host cannot ask the window: it said 40, of one 200 high.
        const bool nearest = plugin->setEditorSize(wantW, 40);
        idle(*plugin, 100);
        plugin->editorSize(width, height);
        std::printf("  ---- asked for %ux40, it is %ux%u ----\n", wantW, width, height);
        check(nearest && width == wantW && height > 40 && drawn(),
              "asked for less than it can be, it says the size it took");
        keptW = width;
        keptH = height;
      }
      plugin->closeEditor();
      check(childOf(d, parent) == 0, "closing leaves the window as empty as it was");
      check(!plugin->editorSize(width, height), "with no size to report");
      plugin->idleEditor();
      XDestroyWindow(d, parent);
      XSync(d, 0);
    }
  }
  XCloseDisplay(d);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE HOSTED X11 EDITOR TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
#endif
