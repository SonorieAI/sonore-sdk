// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a plugin's own editor is ticked once a frame by a CLAP host on X11.
//
// The host owns the loop there, and its timer is the editor's only clock. It
// gave each frame twice, so what an editor counted in frames -- a meter's fall
// -- ran at twice its speed in this one format. The wrapper is compiled into
// this test, which is the host, and says when the timer goes off.
//
// And what such an editor puts in its window -- an OpenGL picture, somebody
// else's window -- goes into the one nativeWindow() names.
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("SKIPPED: built without <X11/Xlib.h>\n");
  return 0;
}
#else

#define SONORE_NUM_PARAMS 1

#include <sonore/dsp.h>
#include <sonore/gfx/native_embed.h>
#include <sonore/gfx/opengl.h>
#include <sonore/gfx/plugin_editor.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

static std::vector<double> g_times;
static std::function<void()> g_inTick;
static unsigned long g_guest = 0;
static int g_tooSoonOrLate = 0; // a window named where the editor has none

struct ClockEditor : sonore::gfx::AudioProcessorEditor, sonore::gfx::OpenGLRenderer {
  ClockEditor() {
    if (nativeWindow()) ++g_tooSoonOrLate;
    addChild(&scope);
    addChild(&guest);
    gl.setRenderer(this);
  }
  ~ClockEditor() override {
    if (nativeWindow()) ++g_tooSoonOrLate;
    gl.detach();
  }
  void resized() override {
    scope.setBounds({10.0f, 10.0f, 80.0f, 60.0f});
    guest.setBounds({100.0f, 10.0f, 50.0f, 40.0f});
  }
  void editorTick(double now) override {
    if (!asked && nativeWindow()) {
      asked = true;
      gl.attachTo(scope, nativeWindow());
    }
    gl.tick();
    guest.setParentWindow(nativeWindow());
    guest.updateBounds();
    g_times.push_back(now);
    if (g_inTick) g_inTick();
  }
  void newOpenGLContextCreated() override {}
  void renderOpenGL() override { ++frames; }
  void openGLContextClosing() override {}

  sonore::gfx::Component scope;
  sonore::gfx::XEmbedComponent guest{g_guest};
  sonore::gfx::OpenGLContext gl;
  bool asked = false;
  std::atomic<int> frames{0};
  void paint(sonore::gfx::Graphics& g) override { g.fillAll(sonore::gfx::Colour::fromRGB(0x203040)); }
};

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
  std::unique_ptr<sonore::gfx::AudioProcessorEditor> createEditor(const sonore::gfx::EditorHost&) {
    editor = new ClockEditor();
    return std::unique_ptr<sonore::gfx::AudioProcessorEditor>(editor);
  }
  static ClockEditor* editor;
};

ClockEditor* SonoreDsp::editor = nullptr;

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"x", "X", "", 0.0f, 1.0f, 0.0f, 0}};
static sonore::PluginDescriptor makeDesc() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.editorclock";
  d.name = "Sonore Editor Clock Probe";
  d.vendor = "Sonorie";
  d.description = "Counts its editor's frames.";
  d.url = "https://sonorie.com";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "utility";
  return d;
}
static const sonore::PluginDescriptor kDesc = makeDesc();

#include <sonore/clap_wrapper.h>

#include <X11/Xlib.h> // after the SDK, whose names its macros would eat

#include <unistd.h>

#include <cmath>
#include <cstring>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static clap_id g_timer = CLAP_INVALID_ID;
static const clap_host_timer_support_t kTimers = {
    [](const clap_host_t*, uint32_t, clap_id* id) { *id = g_timer = 7; return true; },
    [](const clap_host_t*, clap_id) { g_timer = CLAP_INVALID_ID; return true; }};
static const void* hostExtension(const clap_host_t*, const char* id) {
  return std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0 ? &kTimers : nullptr;
}
static void hostNothing(const clap_host_t*) {}
static const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "editor-clock-test", "Sonorie", "", "1.0",
                                  hostExtension, hostNothing, hostNothing, hostNothing};

/** The window `w` is in; 0 when there is no such window. */
static Window parentOf(::Display* d, Window w) {
  Window root = 0, up = 0, *children = nullptr;
  unsigned n = 0;
  if (!XQueryTree(d, w, &root, &up, &children, &n)) return 0;
  if (children) XFree(children);
  return up;
}

int main() {
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) {
    std::printf("SKIPPED: no X display\n");
    return 0;
  }
  const Window parent = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 400, 300, 0, 0, 0);
  XMapWindow(d, parent);
  g_guest = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 50, 40, 0, 0, 0);
  XSync(d, 0);

  const auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, kDesc.id);
  check(plugin && plugin->init(plugin), "the plugin is made");
  const auto* gui = static_cast<const clap_plugin_gui_t*>(plugin->get_extension(plugin, CLAP_EXT_GUI));
  const auto* timer =
      static_cast<const clap_plugin_timer_support_t*>(plugin->get_extension(plugin, CLAP_EXT_TIMER_SUPPORT));
  clap_window_t window{};
  window.api = CLAP_WINDOW_API_X11;
  window.x11 = parent;
  check(gui && timer && gui->create(plugin, CLAP_WINDOW_API_X11, false) && gui->set_parent(plugin, &window) &&
            gui->show(plugin) && g_timer != CLAP_INVALID_ID,
        "its editor is open, on the host's timer");
  if (g_failures) return 1;

  g_times.clear();
  for (int i = 0; i < 10; ++i) timer->on_timer(plugin, g_timer);
  std::printf("  ---- %d ticks for 10 timer calls ----\n", (int) g_times.size());
  check(g_times.size() == 10, "each call of the timer is one frame");
  bool rising = true;
  for (size_t i = 1; i < g_times.size(); ++i) rising = rising && std::fabs(g_times[i] - g_times[i - 1] - 0.033) < 1e-9;
  check(rising, "and its time goes up by a frame each");

  ClockEditor& editor = *SonoreDsp::editor;
  const Window own = (Window) (uintptr_t) editor.nativeWindow();
  check(own != 0 && parentOf(d, own) == parent, "the editor knows its window, which is in the host's");
  if (!editor.gl.isAttached()) {
    std::printf("  skipped: no OpenGL here: %s\n", editor.gl.lastError().c_str());
  } else {
    for (int i = 0; i < 200 && editor.frames == 0; ++i) {
      timer->on_timer(plugin, g_timer);
      usleep(10000);
    }
    check(editor.frames > 0 && parentOf(d, (Window) (uintptr_t) editor.gl.nativeSurfaceHandle()) == own,
          "an OpenGL picture attached from its tick is drawn there");
  }
  check(parentOf(d, parentOf(d, g_guest)) == own, "and a window embedded in the editor is in there");

  // An editor that closes itself, in the middle of its frame.
  g_times.clear();
  g_inTick = [&] { gui->destroy(plugin); };
  timer->on_timer(plugin, g_timer);
  g_inTick = nullptr;
  check(g_times.size() == 1 && g_timer == CLAP_INVALID_ID, "one that closes itself then is closed, and not ticked again");
  check(g_tooSoonOrLate == 0, "it names no window before it has one, nor once that has gone");
  check(parentOf(d, g_guest) == DefaultRootWindow(d), "and gives back the one embedded in it");

  plugin->destroy(plugin);
  XDestroyWindow(d, parent);
  XCloseDisplay(d);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
#endif
