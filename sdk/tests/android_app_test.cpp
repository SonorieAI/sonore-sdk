// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a plugin's Android app (standalone_android.h), taken through its
// activity's life: left and opened again at once, given another density, typed
// into, and its web page's process ended under it. And the generic editor under
// a finger: scrolled by one, and its menus kept on the screen there is.
//
// There is no Android here. The headers are compiled as an Android build reads
// them, against tests/android_shim, whose activity, looper, window, AAudio and
// Java do what the test says. It proves what the app does with what Android
// tells it; what Android tells it, and what the Java half does (SonoreBridge),
// is for a device: tests/android_app.cmake.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

// What Android's C library has and this one does not, and what this one minds.
static inline const char* getprogname() { return "android_app_test"; }
#pragma GCC diagnostic ignored "-Wunused-result"

#define __ANDROID__ 1
#define SONORE_BUILD_STANDALONE 1
#define SONORE_STANDALONE_NO_MAIN 1
#define SONORE_NUM_PARAMS 1
#define SONORE_UI_HTML "<!doctype html><html><head></head><body>the page</body></html>"
#include <sonore/dsp.h>
#include <sonore/gfx/plugin_editor.h>

using namespace sonore;

/** The plugin's own editor, for when there is no page: green, with a red
 *  corner at the bottom right, and it keeps what is typed. */
struct TypedEditor : gfx::AudioProcessorEditor {
  TypedEditor() { setWantsKeyboardFocus(true); }
  bool keyPressed(const gfx::KeyPress& k) override {
    if (!k.character) return false;
    typed += k.character < 128 ? std::string(1, (char) k.character) : "<" + std::to_string(k.character) + ">";
    if (k.ctrlDown) typed += "/ctrl";
    if (k.altDown) typed += "/alt";
    return true;
  }
  void editorTick(double now) override { time = now; }
  double time = 0.0;
  void mouseDown(const gfx::MouseEvent&) override { ++presses; }
  void mouseMove(const gfx::MouseEvent&) override { ++moves; }
  int presses = 0, moves = 0;
  void paint(gfx::Graphics& g) override {
    g.fillAll(gfx::Colour::fromRGB(0x00ff00));
    g.setColour(gfx::Colour::fromRGB(0xff0000));
    g.fillRect({localBounds().w - 8.0f, localBounds().h - 8.0f, 8.0f, 8.0f});
  }
  std::string typed;
};
static TypedEditor* g_editor = nullptr;
static gfx::EditorHost g_host;

static int g_began = 0, g_ended = 0, g_letGo = 0; // the notes the plugin was given, and "all notes off"

struct SonoreDsp {
  void prepare(const ProcessSpec&) {}
  void process(AudioBlock<float>&, const float*, MidiBuffer& midi) {
    for (const auto m : midi) {
      g_began += m.getMessage().isNoteOn();
      g_ended += m.getMessage().isNoteOff();
      g_letGo += m.getMessage().isController() && m.getMessage().getControllerNumber() == 123;
    }
  }
  std::unique_ptr<gfx::AudioProcessorEditor> createEditor(const gfx::EditorHost& host) {
    g_host = host;
    g_editor = new TypedEditor();
    return std::unique_ptr<gfx::AudioProcessorEditor>(g_editor);
  }
};
#include <sonore/plugin.h>
static const ParamInfo kParamTable[1] = {{"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0}};
static const PluginDescriptor kDesc = [] {
  PluginDescriptor d;
  d.id = "com.sonorie.test.androidapp";
  d.name = "Sonore App";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = 1;
  d.isInstrument = true; // an effect asks for the microphone first
  return d;
}();
#include <sonore/formats.h>

#include "temp_path.h"

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

// ── The phone ────────────────────────────────────────────────────────────────

static JNIEnv g_java;
static int g_dpi = 420, g_barAtBottom = 0;
static bool g_pagesOpen = false; // whether Java makes a WebView; if not, the native editor opens
static bool g_russian = false;   // the keyboard's letters are Cyrillic
static int g_viewsMade = 0, g_viewsDestroyed = 0;
static std::string g_page;
static int64_t g_owner = 0;

/** What the framework and SonoreBridge answer. */
static bool answers(const std::string& method, const JNIEnv::Arguments& with, int64_t* result) {
  if (method == "densityDpi") *result = g_dpi;
  else if (method == "bottom") *result = g_barAtBottom;
  else if (method == "createWebView") {
    if (!g_pagesOpen) *result = 0;
    else ++g_viewsMade, g_owner = with[1], g_page = (const char*) (intptr_t) with[3];
  } else if (method == "destroyWebView") ++g_viewsDestroyed;
  else if (method == "get") { // KeyCharacterMap's, of a German keyboard
    const int code = (int) with[0], meta = (int) with[1];
    const bool shift = (meta & AMETA_SHIFT_ON) != 0, right = (meta & AMETA_ALT_RIGHT_ON) != 0;
    const bool other = (meta & ~(AMETA_SHIFT_ON | AMETA_NUM_LOCK_ON)) != 0;
    if (right && code == AKEYCODE_Q) *result = '@';
    else if (other) *result = 0;
    else if (code == AKEYCODE_MINUS) *result = shift ? '_' : '-';
    else if (code == AKEYCODE_PERIOD) *result = shift ? ':' : '.';
    else if (code == AKEYCODE_COMMA) *result = shift ? ';' : ',';
    else if (code == AKEYCODE_2) *result = shift ? '"' : '2';
    else if (code == AKEYCODE_1 || code == AKEYCODE_5) *result = '0' + (code - AKEYCODE_0);
    else if (code == AKEYCODE_NUMPAD_7) *result = (meta & AMETA_NUM_LOCK_ON) ? '7' : 0;
    else if (code == 74) *result = 0xf6;                   // the key right of L
    else if (code == 70) *result = (int32_t) 0x800000b4u;  // the acute accent, which waits for a letter
    else if (g_russian && code == AKEYCODE_A) *result = 0x444;
    else if (code >= AKEYCODE_A && code <= AKEYCODE_Z) *result = (shift ? 'A' : 'a') + (code - AKEYCODE_A);
  } else return false;
  return true;
}

/** One activity, and the news of it. */
struct Activity {
  JavaVM vm;
  ANativeActivityCallbacks on;
  ANativeActivity a;
  ANativeWindow window{1080, 2400};
  AInputQueue queue;

  explicit Activity(int queueFd) {
    vm.env = &g_java;
    a.vm = &vm;
    a.env = &g_java;
    a.clazz = JNIEnv::some();
    a.callbacks = &on;
    a.internalDataPath = sonoretest::tempDir().c_str();
    queue.fd = queueFd;
  }
  void toFront() {
    on.onStart(&a);
    on.onResume(&a);
    on.onInputQueueCreated(&a, &queue);
    on.onNativeWindowCreated(&a, &window);
  }
  /** What comes once another activity covers it, or late, once it is done with. */
  void stop() {
    on.onNativeWindowDestroyed(&a, &window);
    on.onStop(&a);
  }
  void destroy() {
    on.onInputQueueDestroyed(&a, &queue);
    on.onDestroy(&a);
  }
  /** The events so far, read as the looper has them read. */
  void readInput() {
    const auto& fds = ALooper_forThread()->fds;
    const auto found = fds.find(queue.fd);
    if (found != fds.end()) found->second.callback(queue.fd, ALOOPER_EVENT_INPUT, found->second.data);
  }
  void key(int code, int meta = 0) {
    AInputEvent e;
    e.code = code;
    e.meta = meta;
    queue.events.push_back(e);
    readInput();
  }
  void tap(float x, float y) {
    AInputEvent e;
    e.type = AINPUT_EVENT_TYPE_MOTION;
    e.x = x;
    e.y = y;
    queue.events.push_back(e);
    e.action = AMOTION_EVENT_ACTION_UP;
    queue.events.push_back(e);
    readInput();
  }
  /** A finger put down at one place and moved to another, not yet lifted. */
  void press(float x0, float y0, float x1, float y1) {
    AInputEvent e;
    e.type = AINPUT_EVENT_TYPE_MOTION;
    e.x = x0;
    e.y = y0;
    queue.events.push_back(e);
    e.action = AMOTION_EVENT_ACTION_MOVE;
    for (int i = 1; i <= 10; ++i) {
      e.x = x0 + (x1 - x0) * (float) i / 10.0f;
      e.y = y0 + (y1 - y0) * (float) i / 10.0f;
      queue.events.push_back(e);
      readInput();
      usleep(6000); // the speed of a finger is read off the clock
    }
    fingerX = x1;
    fingerY = y1;
  }
  void lift() {
    AInputEvent e;
    e.type = AINPUT_EVENT_TYPE_MOTION;
    e.action = AMOTION_EVENT_ACTION_UP;
    e.x = fingerX;
    e.y = fingerY;
    queue.events.push_back(e);
    readInput();
  }
  float fingerX = 0.0f, fingerY = 0.0f;
  uint32_t pixel(int x, int y) const {
    return window.pixels.empty() ? 0 : window.pixels[(size_t) y * (size_t) window.width + (size_t) x];
  }
  /** The editor's last corner is the free part's: all of it is on the screen,
   *  and it reaches the edges. */
  bool fits(int bar = 0) const { return (pixel(1070, 2390 - bar) & 0xffffffu) == 0x0000ffu; }
};

/** The frame clock, `n` times. */
static void frames(int n) {
  for (int i = 0; i < n; ++i) {
    const auto fds = ALooper_forThread()->fds;
    const auto found = fds.find(android::state().frameTimer);
    if (found != fds.end()) found->second.callback(found->first, ALOOPER_EVENT_INPUT, found->second.data);
  }
}

// ── The app ──────────────────────────────────────────────────────────────────

/** An app that says what it hears. */
struct Told : android::ActivityHooks {
  explicit Told(const char* n, std::string* to) : name(n), said(to) {}
  ~Told() override { say("deleted"); }
  void say(const char* what) { *said += std::string(name) + " " + what + ", "; }
  void created(ANativeActivity*) override { say("created"); }
  void started() override { say("started"); }
  void stopped() override { say("stopped"); }
  void windowReady(int, int, float) override { say("window"); }
  void windowLost() override { say("lost"); }
  void destroyed() override { say("destroyed"); }
  const char* name;
  std::string* said;
};

static void testLeftAndOpenedAtOnce() {
  std::printf("-- left, and opened again before Android has stopped and destroyed the old activity --\n");
  std::string said;
  {
    Activity a(1001), b(1002);
    android::run(&a.a, new Told("A", &said));
    a.toFront();
    a.on.onPause(&a.a); // Back
    said.clear();
    android::run(&b.a, new Told("B", &said));
    check(said == "A stopped, A lost, A destroyed, A deleted, B created, ", "the old app ends before the new one is made");
    b.toFront();
    said.clear();
    a.stop();
    a.on.onNativeWindowResized(&a.a, &a.window);
    a.on.onContentRectChanged(&a.a, nullptr);
    a.on.onConfigurationChanged(&a.a);
    a.destroy();
    check(said.empty() && android::state().hooks && android::state().visible, "what the old one is told late is not the new one's");
    check(android::currentActivity() == &b.a && gfx::AndroidSurface::instance().attached() &&
              android::state().frameTimer >= 0,
          "which keeps its window and its clock");
    b.key(AKEYCODE_BACK);
    check(b.queue.events.empty() && b.queue.unhandled == 1, "and is the one whose input is read");
    said.clear();
    b.stop();
    b.destroy();
    check(said == "B lost, B stopped, B destroyed, B deleted, " && !android::state().activity,
          "it ends as it always did");
  }

  Activity a(1001), b(1002);
  android::run(&a.a, new standalone::AndroidApp());
  a.toFront();
  check(fakeAAudioRunning() == 1 && g_host.setParameter, "the plugin's app plays, with its editor open");
  if (!g_host.setParameter) return;
  g_host.setParameter(0, -20.0f);
  a.on.onPause(&a.a);
  android::run(&b.a, new standalone::AndroidApp());
  b.toFront();
  check(std::abs(g_host.getParameter(0) + 20.0f) < 0.01f, "opened again at once, it has the sound it was left with");
  a.stop();
  a.destroy();
  frames(2);
  check(fakeAAudioRunning() == 1, "and one output plays: the new one's");
  g_host.setParameter(0, 0.0f);
  b.stop();
  b.destroy();
  check(fakeAAudioRunning() == 0, "and none once it is gone");
}

static void testPlayedIntoSilence() {
  std::printf("-- the on-screen keys, while the output will not open --\n");
  Activity a(1003);
  android::run(&a.a, new standalone::AndroidApp());
  fakeAAudioRefuses() = true;
  a.toFront();
  check(fakeAAudioRunning() == 0 && g_host.noteOn, "in front, and silent");
  for (int i = 0; i < 12; ++i) {
    g_host.noteOn(60 + i, 0.8f);
    g_host.noteOff(60 + i);
  }
  fakeAAudioRefuses() = false;
  frames(120); // asked for again about once a second
  g_began = g_ended = g_letGo = 0;
  fakeAAudioBlock();
  std::printf("       the first block: %d notes, %d ends\n", g_began, g_ended);
  check(fakeAAudioRunning() == 1 && g_began == 0 && g_ended == 0, "what was played meanwhile does not sound all at once");
  check(g_letGo == 16, "and nothing of it is left holding");
  g_host.noteOn(60, 0.8f);
  fakeAAudioBlock();
  check(g_began == 1, "what is played next is heard");
  a.stop();
  a.destroy();
}

static void testDensity() {
  std::printf("-- the density changes under the plugin's own editor --\n");
  Activity a(1001);
  android::run(&a.a, new standalone::AndroidApp());
  a.toFront();
  frames(2);
  check(g_editor && (int) g_editor->localBounds().w == 411 && a.fits(), "it opens over the whole screen");
  for (const int dpi : {540, 340}) {
    g_dpi = dpi;
    a.on.onConfigurationChanged(&a.a);
    frames(2);
    const int wide = (int) (1080.0f / ((float) dpi / 160.0f));
    check((int) g_editor->localBounds().w == wide && a.fits(),
          dpi == 540 ? "larger: its controls grow, and all of it is on the screen"
                     : "smaller: they shrink, and it reaches the edges");
  }
  // The bars have their new size later than the density is told.
  g_barAtBottom = 100;
  frames(31);
  check(a.fits(100), "a bar that grows afterwards is not drawn under");
  g_barAtBottom = 0;
  g_dpi = 420;
  a.stop();
  a.destroy();
}

static void testKeyboard() {
  std::printf("-- a hardware keyboard --\n");
  Activity a(1001);
  android::run(&a.a, new standalone::AndroidApp());
  a.toFront();
  a.tap(100.0f, 100.0f);
  const auto typing = [&](std::initializer_list<std::pair<int, int>> keys) {
    g_editor->typed.clear();
    for (const auto& k : keys) a.key(k.first, k.second);
    return g_editor->typed;
  };
  const std::string value = typing({{AKEYCODE_MINUS, 0}, {AKEYCODE_1, 0}, {AKEYCODE_2, 0}, {AKEYCODE_PERIOD, 0}, {AKEYCODE_5, 0}});
  check(value == "-12.5", "-12.5 is typed whole");
  check(typing({{AKEYCODE_NUMPAD_7, AMETA_NUM_LOCK_ON}}) == "7", "the number pad's digits are digits");
  a.queue.unhandled = 0;
  check(typing({{AKEYCODE_NUMPAD_7, 0}, {70, 0}}).empty() && a.queue.unhandled == 2,
        "without Num Lock, and for an accent alone, the key goes back to the system");
  check(typing({{AKEYCODE_2, AMETA_SHIFT_ON}, {74, 0}, {AKEYCODE_E, AMETA_SHIFT_ON}}) == "\"<246>E",
        "Shift and the letters are the layout's");
  check(typing({{AKEYCODE_Q, AMETA_ALT_ON | AMETA_ALT_RIGHT_ON}}) == "@", "a character AltGr chose is no shortcut");
  check(typing({{AKEYCODE_A, AMETA_CTRL_ON | AMETA_CTRL_LEFT_ON}, {AKEYCODE_A, AMETA_ALT_ON | AMETA_ALT_LEFT_ON}}) ==
            "a/ctrla/alt",
        "and a shortcut keeps its letter");
  g_russian = true;
  check(typing({{AKEYCODE_A, 0}, {AKEYCODE_A, AMETA_CTRL_ON | AMETA_CTRL_LEFT_ON}}) == "<1092>a/ctrl",
        "the Latin one, on a keyboard that types Cyrillic");
  g_russian = false;
  check(typing({{AKEYCODE_Q, AMETA_CTRL_ON | AMETA_ALT_ON | AMETA_ALT_RIGHT_ON}}) == "q/ctrl/alt",
        "and Alt beside Ctrl is part of the shortcut");
  a.stop();
  a.destroy();
}

/** The screen calls 60 or 120 times a second, not 30. */
static void testTheEditorsClock() {
  std::printf("-- the editor's clock --\n");
  Activity a(1001);
  android::run(&a.a, new standalone::AndroidApp());
  a.toFront();
  frames(1);
  const auto began = std::chrono::steady_clock::now();
  const double from = g_editor->time;
  for (int i = 0; i < 40; ++i) {
    usleep(5000);
    frames(1);
  }
  const double real = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
  const double told = g_editor->time - from;
  std::printf("   %.3f s passed, the editor was told %.3f\n", real, told);
  check(told > 0.0 && told <= real * 1.05, "it goes no faster than time, however often the screen calls");
  a.stop();
  a.destroy();
}

static void testTooltip() {
  std::printf("-- a tooltip over the editor --\n");
  Activity a(1001);
  android::run(&a.a, new standalone::AndroidApp());
  a.toFront();
  a.tap(100.0f, 100.0f);
  gfx::Label words("Gain");
  gfx::TooltipWindow tip;
  check(tip.show(words, 50, 50, 100, 100), "it shows where the pointer is");
  g_editor->typed.clear();
  g_editor->presses = g_editor->moves = 0;
  a.key(AKEYCODE_1);
  check(g_editor->typed == "1", "what is typed while it shows reaches the editor");
  a.tap(100.0f, 100.0f);
  check(g_editor->presses == 1, "and so does a click on it");
  AInputEvent hover;
  hover.type = AINPUT_EVENT_TYPE_MOTION;
  hover.action = AMOTION_EVENT_ACTION_HOVER_MOVE;
  hover.x = hover.y = 110.0f;
  a.queue.events.push_back(hover);
  a.readInput();
  check(g_editor->moves == 1, "and the pointer that moves over it");
  tip.close();
  a.stop();
  a.destroy();
}

static void testPageDies() {
  std::printf("-- the web page's process is ended --\n");
  g_pagesOpen = true;
  Activity a(1001);
  android::run(&a.a, new standalone::AndroidApp());
  a.toFront();
  check(g_viewsMade == 1 && g_page.find("the page") != std::string::npos, "the page opens");
  const std::string first = g_page;
  using Gone = void (*)(JNIEnv*, jclass, jlong);
  Gone gone = nullptr;
  for (const JNINativeMethod& m : g_java.natives)
    if (std::string(m.name) == "pageGone") gone = (Gone) m.fnPtr;
  check(gone != nullptr, "Java can say that its process has gone");
  if (gone) {
    a.stop(); // in the background, where Android ends it first
    gone(&g_java, nullptr, g_owner);
    check(g_viewsMade == 1, "in the background no other is made");
    a.on.onStart(&a.a);
    a.on.onNativeWindowCreated(&a.a, &a.window);
    frames(4);
    check(g_viewsMade == 2 && g_page == first, "back in front, the page is loaded again, once");
    check(g_viewsDestroyed == 0 && fakeAAudioRunning() == 1, "and it plays");
    gone(&g_java, nullptr, g_owner);
    frames(1);
    gone(&g_java, nullptr, g_owner);
    frames(1);
    check(g_viewsMade == 4 && g_page == first, "and again");
    gone(&g_java, nullptr, g_owner);
    frames(1);
    check(g_viewsMade == 5 && g_page.find("keeps stopping") != std::string::npos,
          "one that keeps stopping is not loaded for ever, and says so");
    const int64_t owner = g_owner;
    a.stop();
    a.destroy();
    check(g_viewsDestroyed == 1, "the app's end takes the view there is");
    gone(&g_java, nullptr, owner);
  } else {
    a.stop();
    a.destroy();
  }
}

static void testPageOpenedAgain() {
  std::printf("-- a page closed after it kept stopping, and opened again --\n");
  std::string said;
  Activity a(1001);
  android::run(&a.a, new Told("A", &said));
  a.toFront();
  {
    android::WebViewHost host;
    const auto die = [&] {
      for (const JNINativeMethod& m : g_java.natives)
        if (std::string(m.name) == "pageGone") ((void (*)(JNIEnv*, jclass, jlong)) m.fnPtr)(&g_java, nullptr, g_owner);
      host.tick();
    };
    host.create(nullptr, 100, 100, "<head></head>of its own", "", "");
    for (int i = 0; i < 4; ++i) die();
    const bool gaveUp = g_page.find("keeps stopping") != std::string::npos;
    host.destroy();
    host.create(nullptr, 100, 100, "<head></head>of its own", "", "");
    die();
    check(gaveUp && g_page.find("of its own") != std::string::npos, "it is loaded again when it stops, as at first");
  }
  a.stop();
  a.destroy();
}

/** The generic editor of forty parameters, over the whole of `a`'s surface. */
struct Generic {
  explicit Generic(Activity& a, const char* group = nullptr) {
    static const char* const kSteps[7] = {"Off", "LFO", "Mod Env", "Velocity", "Key", "Pressure", "Mod Wheel"};
    for (int i = 0; i < 40; ++i) {
      ParamInfo p{"p", "Parameter", "", 0.0f, 1.0f, 0.5f, 0};
      if (i % 2) p = ParamInfo{"s", "Steps", "", 0.0f, 6.0f, 0.0f, 7, nullptr, kSteps, 7};
      p.group = group;
      params.push_back(p);
      values.push_back(p.defaultValue);
    }
    gfx::EditorHost host;
    host.getParameter = [this](int i) { return values[(size_t) i]; };
    host.setParameter = [this](int i, float v) { values[(size_t) i] = v; };
    s = gfx::AndroidSurface::instance().densityScale();
    editor.open(nullptr, params.data(), 40, host, (int) ((float) a.window.width / s), (int) ((float) a.window.height / s));
  }
  /** Where the rows have been scrolled to, in device pixels. */
  float scrolled() { return -editor.content()->bounds().y * s; }
  std::vector<ParamInfo> params;
  std::vector<float> values;
  gfx::NativeEditor editor;
  float s = 1.0f;
};

static void testScrolledByAFinger() {
  std::printf("-- the generic editor, taller than the screen, under a finger --\n");
  std::string said;
  Activity a(1001);
  android::run(&a.a, new Told("A", &said));
  a.toFront();
  {
    Generic g(a);
    check(g.editor.isOpen() && g.editor.content()->bounds().h * g.s > 2400.0f, "it opens, with more rows than fit");
    a.press(1070.0f, 100.0f, 1070.0f, 400.0f);
    a.lift();
    const float byBar = g.scrolled();
    check(byBar > 100.0f, "a finger on the scroll bar, at the screen's very edge, moves it");
    a.press(1070.0f, 500.0f, 1070.0f, 0.0f);
    a.lift();
    a.press(60.0f, 1500.0f, 60.0f, 1200.0f);
    check(g.scrolled() > 250.0f && g.scrolled() < 350.0f, "one on a name moves the rows as far as it goes");
    a.lift();
    bool coasted = false;
    for (int tries = 0; tries < 5 && !coasted; ++tries) { // a machine that stalls stops the finger
      a.press(60.0f, 1500.0f, 60.0f, 1200.0f);
      const float let = g.scrolled();
      a.lift();
      for (int i = 0; i < 5; ++i) {
        usleep(10000);
        frames(1);
      }
      coasted = g.scrolled() > let + 2.0f;
    }
    check(coasted, "and they run on when it lets go");
  }
  {
    Generic g(a);
    const gfx::Component& slider = *g.editor.content()->slider(6);
    const gfx::Point at = slider.localToRoot(slider.localBounds().centre());
    a.press(at.x * g.s, at.y * g.s, at.x * g.s + 200.0f, at.y * g.s + 60.0f);
    a.lift();
    check(g.scrolled() == 0.0f && g.values[6] > 0.6f, "one on a slider moves the slider, and nothing else");
  }
  {
    Generic g(a, "Filter");
    gfx::ConcertinaPanel& sections = *g.editor.content()->sections();
    const gfx::Point at = sections.localToRoot({60.0f, sections.headerHeight() * 0.5f});
    a.press(at.x * g.s, at.y * g.s, at.x * g.s, at.y * g.s - 40.0f);
    a.lift();
    check(sections.isSectionOpen(0) && g.scrolled() > 20.0f, "one on a section's header scrolls and does not close it");
  }
  {
    Generic g(a, "Filter");
    gfx::ConcertinaPanel& sections = *g.editor.content()->sections();
    const gfx::Point at = sections.localToRoot({60.0f, sections.headerHeight() * 0.5f});
    a.press(at.x * g.s, at.y * g.s, at.x * g.s, at.y * g.s);
    a.lift();
    check(!sections.isSectionOpen(0), "which a tap does");
  }
  a.stop();
  a.destroy();
}

static void testMenusStayOnTheScreen() {
  std::printf("-- its menus, on screens that are not 1920 by 1080 --\n");
  std::string said;
  Activity a(1001);
  a.window.width = 1600;
  a.window.height = 720;
  g_dpi = 280;
  g_barAtBottom = 48;
  android::run(&a.a, new Told("A", &said));
  a.toFront();
  const auto place = [](gfx::NativeEditor& e, int* y, int* bottom) {
    auto* menu = (gfx::NativeWindowAndroid*) e.popup().handle();
    if (!menu) return false;
    menu->desktopOrigin(nullptr, y);
    *bottom = *y + (int) (menu->logicalHeight() * menu->scale());
    return true;
  };
  int y = 0, bottom = 0;
  gfx::ComboBox box;
  box.setItems({"Off", "LFO", "Mod Env", "Velocity", "Key", "Pressure", "Mod Wheel"});
  {
    Generic g(a);
    box.setBounds({150.0f, 320.0f, 200.0f, 24.0f});
    g.editor.content()->onOpenComboMenu(box);
    check(place(g.editor, &y, &bottom) && y >= 0 && bottom <= 320 * g.s, "near the bottom of a low one a menu opens upwards");
    g.editor.popup().close();
    box.setItems(std::vector<std::string>(60, "Item"));
    g.editor.content()->onOpenComboMenu(box);
    check(place(g.editor, &y, &bottom) && y >= 0 && bottom <= 720 - 48, "and a long one ends above the system's bar");
    g.editor.popup().close();
  }
  a.stop();
  a.window.width = 1080;
  a.window.height = 2400;
  g_dpi = 420;
  g_barAtBottom = 0;
  a.on.onConfigurationChanged(&a.a);
  a.on.onStart(&a.a);
  a.on.onNativeWindowCreated(&a.a, &a.window);
  {
    Generic g(a);
    box.setItems({"Off", "LFO", "Mod Env"});
    box.setBounds({150.0f, 600.0f, 200.0f, 24.0f});
    g.editor.content()->onOpenComboMenu(box);
    check(place(g.editor, &y, &bottom) && y >= (int) (624.0f * g.s), "on a tall one it opens downwards where there is room");
  }
  a.stop();
  a.destroy();
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("-- android app --\n");
  g_java.answer = &answers;
  testLeftAndOpenedAtOnce();
  testPlayedIntoSilence();
  testDensity();
  testKeyboard();
  testScrolledByAFinger();
  testMenusStayOnTheScreen();
  testTheEditorsClock();
  testTooltip();
  testPageDies();
  testPageOpenedAgain();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
