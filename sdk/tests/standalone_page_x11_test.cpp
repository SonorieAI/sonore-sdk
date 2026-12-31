// SPDX-License-Identifier: Apache-2.0
// Sonore SDK — the page a program of its own shows, in the engine that shows it.
//
// The plain panel and the device picker over it are HTML, so a compiler has no
// opinion of them and neither had any test: the menus were pale words on a pale
// ground, a program with no audio device said it was playing through one, and a
// wider window left the sliders behind. This opens the real page and asks it.
//
// Skips loudly without X11's headers, a display, or WebKitGTK.
#include <cstdio>

#if !defined(__linux__) || !__has_include(<X11/Xlib.h>)
int main() {
  std::printf("── the standalone's page ──\n  ---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <chrono>
#include <functional>
#include <string>
#include <thread>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) { ctx.main.clear(); }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.page", "Page", "Sonorie", "1.0.0", "Shows its page.", "https://sonorie.com",
    true, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr, nullptr, 2, 2,
};

#include <sonore/clap_wrapper.h>
#define main standaloneMain
#include <sonore/standalone.h>
#undef main

// Last: Xlib calls a macro None, and the SDK has things of that name.
#include <X11/Xlib.h>
#include <X11/Xutil.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/** How light most of a rectangle is, 0 to 255. Most, so that words do not count. */
static int ground(::Display* d, Window w, int x, int y, int width, int height) {
  XImage* image = XGetImage(d, w, x, y, (unsigned) width, (unsigned) height, AllPlanes, ZPixmap);
  if (!image) return -1;
  int count[256] = {};
  for (int row = 0; row < height; ++row)
    for (int column = 0; column < width; ++column)
      ++count[(XGetPixel(image, column, row) >> 8) & 255];
  XDestroyImage(image);
  int most = 0;
  for (int i = 1; i < 256; ++i)
    if (count[i] > count[most]) most = i;
  return most;
}

int main() {
  std::printf("── the standalone's page ──\n");
  auto& a = sonore::gtk::api();
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) return std::printf("  ---- SKIPPED: no display ----\n"), 0;
  if (!a.ok || !sonore::gtk::start(a.library, false))
    return std::printf("  ---- SKIPPED: %s ----\n", a.error.c_str()), 0;

  sonore::standalone::App app;
  sonore::standalone::PlatformAudio audio;
  sonore::standalone::DeviceHub hub{app, audio};
  const std::string closed = hub.json();
  check(closed.find("sampleRate:0,bufferFrames:0") != std::string::npos &&
            closed.find("index:-1") != std::string::npos,
        "with no device open, none is said to be, nor how fast it runs");

  void* window = a.gtk_window_new(0);
  a.gtk_window_set_default_size(window, 700, 420);
  sonore::gtk::WebViewHost view;
  double said = 0.0;
  bool heard = false;
  int midi = 99;
  view.onMessage = [&](const sonore::BridgeMessage& m) {
    if (m.kind == sonore::BridgeMessage::Kind::SelectDevice && m.backend == "midi") midi = m.index;
    if (m.kind != sonore::BridgeMessage::Kind::Set) return;
    said = m.value;
    heard = true;
  };
  view.createInContainer(window, 700, 420, sonore::fallbackHtml(kDesc),
                         sonore::standalone::standaloneBridge(), "t");
  a.gtk_widget_show_all(window);
  const auto until = [&](double seconds, const std::function<bool()>& done) {
    for (const double stop = now() + seconds; now() < stop;) {
      view.pump();
      if (done()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return false;
  };
  /** What an expression comes to in the page. */
  const auto ask = [&](const std::string& what) {
    heard = false;
    view.eval("window.webkit.messageHandlers.sonore.postMessage(JSON.stringify("
              "{type:'set',index:0,value:Number(" + what + ")}))");
    // Not long: a question put before there is a page is never answered.
    return until(1.0, [&] { return heard; }) ? said : -1000.0;
  };
  const auto becomes = [&](const std::string& what, double wanted) {
    return until(20.0, [&] { return ask(what) == wanted; });
  };
  const std::string id = "document.getElementById";
  if (!becomes("!!document.querySelector('#sh-out')&&!!" + id + "('rows').firstChild", 1.0)) {
    check(false, "the page opens");
    return 1;
  }

  // ── Two outputs and a keyboard, and nothing open ──
  view.eval("sonore.__devices({system:['One','Two'],asio:[],midi:['Keys'],inputs:[],"
            "currentInput:-1,testSignal:false,currentMidi:-1,"
            "current:{backend:'',index:-1,name:''},sampleRate:0,bufferFrames:0})");
  check(becomes(id + "('devsel').options.length", 2.0) && ask(id + "('devsel').selectedIndex") == -1.0,
        "no output is shown as chosen, so any of them can be");
  check(ask(id + "('devinfo').textContent==='no audio device'") == 1.0, "and it says why");
  check(ask(id + "('midisel').value") == -1.0, "no keyboard is shown as connected either");
  view.eval("(function(){var m=" + id + "('midisel');m.value='0';m.onchange();})()");
  check(until(5.0, [&] { return midi == 0; }), "one can be chosen");
  view.eval("(function(){var m=" + id + "('midisel');m.value='-1';m.onchange();})()");
  check(until(5.0, [&] { return midi == -1; }), "and let go again");

  // ── And playing ──
  view.eval("sonore.__devices({system:['One','Two'],asio:[],midi:['Keys'],inputs:[],"
            "currentInput:-1,testSignal:false,currentMidi:0,"
            "current:{backend:'system',index:1,name:'Two'},sampleRate:44100,bufferFrames:256})");
  check(becomes(id + "('devsel').selectedIndex", 1.0) && ask(id + "('midisel').value") == 0.0 &&
            ask(id + "('devinfo').textContent==='44100 Hz, 256 frames'") == 1.0,
        "what is open is what is shown");

  // ── Legible: the words are pale, so what they stand on must not be ──
  view.eval("document.querySelector('#sonore-host button').click()");
  const Window shown = (Window) a.gdk_x11_window_get_xid(a.gtk_widget_get_window(window));
  for (const char* menu : {"devsel", "sh-out", "sh-in", "sh-midi"}) {
    const std::string box = id + "('" + menu + "').getBoundingClientRect()";
    const int x = (int) ask(box + ".left"), y = (int) ask(box + ".top");
    const int w = (int) ask(box + ".width"), h = (int) ask(box + ".height");
    const bool dark = w > 20 && h > 10 && until(5.0, [&] {
      const int light = ground(d, shown, x + 4, y + 4, w - 8, h - 8);
      return light >= 0 && light < 100;
    });
    check(dark, (std::string("the words in a menu can be read: ") + menu).c_str());
  }
  view.eval("document.querySelector('#sonore-host button').click()");
  check(ask(id + "('midisel').getBoundingClientRect().right<="
                 "document.querySelector('#sonore-host').getBoundingClientRect().left") == 1.0,
        "and the button is not on top of them");

  XResizeWindow(d, shown, 1000, 600);
  XFlush(d);
  check(becomes("innerWidth", 1000.0) && becomes(id + "('rows').offsetWidth", 1000.0),
        "a wider window has wider sliders");


  // A faceplate that is one panel is another matter: the size it was made for.
  view.destroy();
  a.gtk_widget_destroy(window);
  window = a.gtk_window_new(0);
  a.gtk_window_set_default_size(window, 700, 420);
  view.createInContainer(window, 700, 420,
                         "<!doctype html><body style='padding:24px'>"
                         "<div id='panel' style='width:min(1120px,96vw);height:300px'></div></body>",
                         sonore::standalone::standaloneBridge(), "t");
  a.gtk_widget_show_all(window);
  check(becomes("panel.offsetWidth", 700.0), "a panel fills the window it opens in");
  XResizeWindow(d, (Window) a.gdk_x11_window_get_xid(a.gtk_widget_get_window(window)), 1000, 600);
  XFlush(d);
  check(becomes("innerWidth", 1000.0) && ask("panel.offsetWidth") == 700.0,
        "and is not stretched by a wider one");

  // A page with files of its own is served, and an answer of ours does not say
  // how it is written. This one does not either; every page here is UTF-8.
  view.destroy();
  a.gtk_widget_destroy(window);
  window = a.gtk_window_new(0);
  a.gtk_window_set_default_size(window, 700, 420);
  static const unsigned char kNote[] = "x";
  static const sonore::UiAsset kFiles[] = {{"note.txt", kNote, 1}};
  static const sonore::UiAssets kFolder{kFiles, 1};
  view.setAssets(&kFolder);
  view.createInContainer(window, 700, 420, "<!doctype html><body><p id='word'>caf\xC3\xA9</p></body>",
                         sonore::standalone::standaloneBridge(), "t");
  a.gtk_widget_show_all(window);
  check(becomes("word.textContent.length", 4.0) && ask("document.characterSet==='UTF-8'") == 1.0,
        "a served page that names no character set is read as UTF-8");

  view.destroy();
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
#endif
