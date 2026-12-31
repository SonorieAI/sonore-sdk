// SPDX-License-Identifier: Apache-2.0
// The built plugins' faces, opened on a Mac the way a DAW opens them.
//
// host_x11_editor_test's mirror. The CLAP and the VST3 through this SDK's own
// host, and the Audio Unit through Apple's: its factory is given to the system,
// the system makes the unit, and the class it names makes the view. The synth
// brings the native editor and the saturator a page, which is a real WKWebView
// running real JavaScript.
//
// The window they are put in is real and never shown.
//
//   mac_editor_test <folder of plugins>
#include <cstdio>

#if !defined(__APPLE__)
int main() {
  std::printf("── editors on a Mac ──\n  ---- SKIPPED: not a Mac ----\n");
  return 0;
}
#else

#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AUCocoaUIView.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <sonore/host.h>

#include <functional>
#include <string>
#include <vector>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

struct Extent { double w, h; };
struct Rect4 { double x, y, w, h; };

template <typename Ret, typename... Args>
static Ret msg(id target, const char* selector, Args... args) {
  return reinterpret_cast<Ret (*)(id, SEL, Args...)>(objc_msgSend)(
      target, sel_registerName(selector), args...);
}
static id cls(const char* name) { return (id) objc_getClass(name); }
static id text(const std::string& s) {
  return msg<id>(cls("NSString"), "stringWithUTF8String:", s.c_str());
}
static Rect4 rectOf(id target, const char* selector) {
#if defined(__x86_64__)
  return reinterpret_cast<Rect4 (*)(id, SEL)>(objc_msgSend_stret)(target,
                                                                  sel_registerName(selector));
#else
  return reinterpret_cast<Rect4 (*)(id, SEL)>(objc_msgSend)(target, sel_registerName(selector));
#endif
}

/** Until `done`, or for as long as it is worth waiting. */
static bool wait(double seconds, const std::function<bool()>& done) {
  id until = msg<id>(cls("NSDate"), "dateWithTimeIntervalSinceNow:", seconds);
  while (msg<double>(until, "timeIntervalSinceNow") > 0.0) {
    if (done && done()) return true;
    msg<BOOL>(msg<id>(cls("NSRunLoop"), "currentRunLoop"), "runMode:beforeDate:",
              text("kCFRunLoopDefaultMode"),
              msg<id>(cls("NSDate"), "dateWithTimeIntervalSinceNow:", 0.02));
  }
  return done ? done() : true;
}

struct HostWindow {
  id window = nullptr, view = nullptr;
  HostWindow() {
    window = reinterpret_cast<id (*)(id, SEL, Rect4, unsigned long, unsigned long, BOOL)>(
        objc_msgSend)(msg<id>(cls("NSWindow"), "alloc"),
                      sel_registerName("initWithContentRect:styleMask:backing:defer:"),
                      Rect4{100, 100, 900, 700}, 1ul | 8ul, 2ul, NO);
    msg<void>(window, "setReleasedWhenClosed:", (BOOL) NO);
    view = msg<id>(window, "contentView");
  }
  ~HostWindow() { msg<void>(window, "release"); }
  unsigned long children() const { return msg<unsigned long>(msg<id>(view, "subviews"), "count"); }
};

/** The first view of a kind anywhere under this one. */
static id find(id view, const char* kind) {
  Class wanted = objc_getClass(kind);
  if (wanted && msg<BOOL>(view, "isKindOfClass:", wanted)) return view;
  if (std::string(object_getClassName(view)).find(kind) == 0) return view;
  id subviews = msg<id>(view, "subviews");
  const unsigned long count = msg<unsigned long>(subviews, "count");
  for (unsigned long i = 0; i < count; ++i)
    if (id found = find(msg<id>(subviews, "objectAtIndex:", i), kind)) return found;
  return nullptr;
}

static std::vector<unsigned char> picture(id view) {
  const Rect4 all = rectOf(view, "bounds");
  id rep = reinterpret_cast<id (*)(id, SEL, Rect4)>(objc_msgSend)(
      view, sel_registerName("bitmapImageRepForCachingDisplayInRect:"), all);
  reinterpret_cast<void (*)(id, SEL, Rect4, id)>(objc_msgSend)(
      view, sel_registerName("cacheDisplayInRect:toBitmapImageRep:"), all, rep);
  const auto* data = msg<const unsigned char*>(rep, "bitmapData");
  const size_t size = (size_t) (msg<long>(rep, "bytesPerRow") * msg<long>(rep, "pixelsHigh"));
  return data ? std::vector<unsigned char>(data, data + size) : std::vector<unsigned char>();
}

static int coloursIn(const std::vector<unsigned char>& p) {
  std::vector<bool> seen(1u << 12);
  int n = 0;
  for (size_t i = 0; i + 3 < p.size(); i += 4) {
    const size_t c = ((size_t) (p[i] >> 4) << 8) | ((size_t) (p[i + 1] >> 4) << 4) | (p[i + 2] >> 4);
    if (!seen[c]) { seen[c] = true; ++n; }
  }
  return n;
}

static void drag(id window, id view, double x, double y) {
  const auto send = [&](unsigned long type, const char* selector, double px, double py) {
    // In the window's coordinates, which count from the bottom.
    id e = reinterpret_cast<id (*)(id, SEL, unsigned long, Extent, unsigned long, double, long, id,
                                   long, long, float)>(objc_msgSend)(
        cls("NSEvent"),
        sel_registerName("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:"
                         "context:eventNumber:clickCount:pressure:"),
        type, Extent{px, py}, 0ul, 0.0, msg<long>(window, "windowNumber"), nullptr, 0l, 1l, 1.0f);
    msg<void>(view, selector, e);
  };
  const Extent at = reinterpret_cast<Extent (*)(id, SEL, Extent, id)>(objc_msgSend)(
      view, sel_registerName("convertPoint:toView:"), Extent{x, y}, (id) nullptr);
  send(1, "mouseDown:", at.w, at.h);
  for (int i = 1; i <= 4; ++i) send(6, "mouseDragged:", at.w + i * 5, at.h + i * 5);
  send(2, "mouseUp:", at.w + 20, at.h + 20);
}

static std::string titleOf(id web) {
  id t = msg<id>(web, "title");
  const char* s = t ? msg<const char*>(t, "UTF8String") : nullptr;
  return s ? s : "";
}
static void run(id web, const std::string& js) {
  msg<void>(web, "evaluateJavaScript:completionHandler:", text(js), (id) nullptr);
}

/** The page is up, and both of its directions work. `value` and `set` are the
 *  host's own view of parameter 0. */
static void checkPage(id web, const std::function<double()>& value,
                      const std::function<void(double)>& set, double low, double high) {
  check(wait(20.0, [&] {
          run(web, "document.title='n'+(window.sonore?window.sonore.params.length:-1)");
          return titleOf(web).size() > 1 && titleOf(web)[0] == 'n' && titleOf(web) != "n-1";
        }),
        "the page loads and finds its bridge");
  const double wanted = low + (high - low) * 0.75;
  run(web, "sonore.set(0," + std::to_string(wanted) + ")");
  check(wait(5.0, [&] { return std::abs(value() - wanted) < (high - low) * 0.01; }),
        "the host hears the page turn a knob");
  if (!set) return;
  const double other = low + (high - low) * 0.25;
  set(other);
  const auto close = [&] {
    run(web, "document.title='v'+Math.round(sonore.get(0)*100)");
    const std::string t = titleOf(web);
    return t.size() > 1 && t[0] == 'v' &&
           std::abs(std::atof(t.c_str() + 1) / 100.0 - other) < (high - low) * 0.02;
  };
  check(wait(5.0, close), "and the page is told when the host does");
}

/** Somebody at the file dialog, who is quick: it is the system's own panel, set
 *  up as the plugin asks, and never put on the screen. */
static int g_asked = 0;
static bool g_takesFiles = false;
static const char* g_picks = nullptr; // null for one who changes their mind
static long panelRuns(id panel, SEL) {
  ++g_asked;
  g_takesFiles = msg<BOOL>(panel, "canChooseFiles") == YES &&
                 msg<BOOL>(panel, "canChooseDirectories") == NO;
  return g_picks ? 1 : 0;
}
static id panelUrl(id, SEL) { return msg<id>(cls("NSURL"), "fileURLWithPath:", text(g_picks)); }

static int g_changed = 0;
static void unitChanged(void*, AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement) {
  ++g_changed;
}

static void checkFileDialog(id web, AudioUnit unit) {
  Class panel = object_getClass(msg<id>(cls("NSOpenPanel"), "openPanel"));
  class_replaceMethod(panel, sel_registerName("runModal"), (IMP) panelRuns, "q@:");
  class_replaceMethod(panel, sel_registerName("URL"), (IMP) panelUrl, "@@:");
  AudioUnitAddPropertyListener(unit, kAudioUnitProperty_ClassInfo, unitChanged, nullptr);
  run(web, "sonore.onFile(function(p,f){document.title='file '+p+' '+f})");
  g_picks = "/tmp/a \"b\".wav";
  run(web, "sonore.chooseFile('kick','open')");
  check(wait(5.0, [&] { return titleOf(web) == "file kick /tmp/a \"b\".wav"; }) && g_asked == 1 &&
            g_takesFiles,
        "a file is asked for, and the page is told which");
  check(wait(1.0, [] { return g_changed > 0; }), "and the host that there is something to save");
  g_picks = nullptr;
  g_changed = 0;
  run(web, "sonore.chooseFile('kick','open')");
  check(wait(5.0, [&] { return titleOf(web) == "file kick"; }) && g_asked == 2 && g_changed == 0,
        "or that nobody chose one");
  AudioUnitRemovePropertyListenerWithUserData(unit, kAudioUnitProperty_ClassInfo, unitChanged,
                                              nullptr);
}

static void testHosted(const std::string& folder) {
  const auto found = sonore::host::scanDirectory(folder);
  for (const char* format : {"CLAP", "VST3", "AU"}) {
    for (const bool page : {false, true}) {
      std::printf("\n-- %s, %s --\n", format, page ? "a page" : "the native editor");
      const sonore::host::PluginDescription* pick = nullptr;
      for (const auto& p : found)
        if (p.format == format &&
            p.name.find(page ? "Saturator" : "Synth") != std::string::npos)
          pick = &p;
      auto plugin = pick ? sonore::host::loadPlugin(*pick) : nullptr;
      const bool isUnit = std::string(format) == "AU";
      check(plugin && plugin->hasEditor(), "the plugin loads and has an editor");
      if (!plugin) continue;
      plugin->prepare(48000.0, 64);
      const auto block = [&] {
        std::vector<float> l(64), r(64);
        float* out[2] = {l.data(), r.data()};
        sonore::AudioBlock<float> io(out, 2, 64);
        plugin->process(io);
      };
      uint32_t keptW = 0, keptH = 0;
      for (int round = 0; round < 2; ++round) {
        HostWindow host;
        const bool opened = plugin->openEditor(host.view);
        check(opened && host.children() == 1, round == 0 ? "which opens" : "and opens again");
        if (!opened) break;
        uint32_t width = 0, height = 0;
        check(plugin->editorSize(width, height) && width > 100 && height > 100,
              "and says how big it is");
        if (round > 0) check(width == keptW && height == keptH, "as large as it was closed");
        wait(0.2, nullptr);
        const double low = plugin->parameter(0).minValue, high = plugin->parameter(0).maxValue;
        if (page && round == 0) {
          id web = find(host.view, "WKWebView");
          check(web != nullptr, "in a web view");
          if (web)
            checkPage(web, [&] { block(); return plugin->parameterValue(0); },
                      [&](double v) { plugin->setParameterValue(0, v); block(); }, low, high);
        } else if (!page && round == 0) {
          id view = find(host.view, "SonoreNativeView");
          check(view != nullptr, "in a view of ours");
          if (view) {
            const auto before = picture(view);
            check(coloursIn(before) > 8, "with something drawn in it");
            plugin->setParameterValue(0, high);
            block();
            wait(0.3, nullptr);
            check(picture(view) != before, "a knob follows the host with the mouse still");
            std::vector<sonore::host::ParamEdit> edits;
            plugin->drainParameterEdits(edits);
            bool moved = false;
            // From the bottom up, which meets a slider before the heading over
            // it: a press on a heading folds away what is under it.
            for (const int x : {(int) width / 2, (int) width / 4, (int) width * 3 / 4})
              for (int y = (int) height - 10; !moved && y > 20; y -= 8) {
                drag(host.window, view, x, y);
                block();
                if (isUnit) wait(0.05, nullptr); // its moves come by the run loop
                edits.clear();
                plugin->drainParameterEdits(edits);
                for (const auto& e : edits)
                  if (e.kind == sonore::host::ParamEdit::Kind::kValue) moved = true;
              }
            check(moved, "and the host hears a drag");
          }
        }
        if (round == 0) {
          const bool took = plugin->setEditorSize(width + 40, height + 30);
          wait(0.3, [&] { plugin->idleEditor(); return false; });
          plugin->editorSize(keptW, keptH);
          std::printf("  ---- %ux%u, then %ux%u ----\n", width, height, keptW, keptH);
          check(took && keptW == width + 40 && keptH == height + 30, "made larger by its host, it is");
          // An Audio Unit's view is placed by its host, the others place theirs.
          const Rect4 placed = rectOf(msg<id>(msg<id>(host.view, "subviews"), "lastObject"), "frame");
          if (isUnit)
            check(placed.w == (double) keptW && placed.h == (double) keptH && placed.x == 0.0 &&
                      placed.y + placed.h == rectOf(host.view, "bounds").h,
                  "and still at the top left");
        }
        plugin->closeEditor();
        check(host.children() == 0, "closing leaves the window as empty as it was");
      }
    }
  }
}

/** The way Logic does it, all but the scan of the plug-ins folder. */
static void testAudioUnit(const std::string& folder, const char* name, UInt32 type, UInt32 subtype,
                          bool page, Extent designed, const char* title) {
  std::printf("\n-- Audio Unit, %s --\n", page ? "a page" : "the native editor");
  const std::string binary =
      folder + "/" + name + ".component/Contents/MacOS/" + name;
  void* lib = dlopen(binary.c_str(), RTLD_NOW | RTLD_LOCAL);
  auto factory = lib ? (AudioComponentFactoryFunction) dlsym(lib, "SonoreAUFactory") : nullptr;
  check(factory != nullptr, std::string(name) + " loads");
  if (!factory) return;
  AudioComponentDescription desc{type, subtype, 'SnTs', 0, 0};
  AudioComponent component = AudioComponentRegister(&desc, CFSTR("Sonore: test"), 1, factory);
  AudioUnit unit = nullptr;
  check(component && AudioComponentInstanceNew(component, &unit) == noErr && unit,
        "and the system makes one");
  if (!unit) return;
  AudioUnitInitialize(unit);

  AudioUnitCocoaViewInfo info{};
  UInt32 size = sizeof(info);
  check(AudioUnitGetProperty(unit, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &info,
                             &size) == noErr &&
            info.mCocoaAUViewBundleLocation && info.mCocoaAUViewClass[0],
        "it says which class makes its view");
  if (!info.mCocoaAUViewClass[0]) return;
  id bundle = msg<id>(cls("NSBundle"), "bundleWithURL:", (id) info.mCocoaAUViewBundleLocation);
  Class factoryClass = bundle ? msg<Class>(bundle, "classNamed:", (id) info.mCocoaAUViewClass[0])
                              : (Class) nullptr;
  check(factoryClass != nullptr, "which its own bundle has");
  if (!factoryClass) factoryClass = objc_getClass(msg<const char*>((id) info.mCocoaAUViewClass[0],
                                                                   "UTF8String"));
  if (!factoryClass) return;

  AudioUnitParameterInfo p{};
  size = sizeof(p);
  AudioUnitGetProperty(unit, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global, 0, &p, &size);
  const auto value = [&] {
    AudioUnitParameterValue v = 0.0f;
    AudioUnitGetParameter(unit, 0, kAudioUnitScope_Global, 0, &v);
    return (double) v;
  };
  for (int round = 0; round < 2; ++round) {
    HostWindow host;
    id maker = msg<id>(msg<id>((id) factoryClass, "alloc"), "init");
    if (round == 0) {
      // Logic's View menu shows this: it read "<SonoreAUView_...: 0x600000a23680>".
      const char* called = msg<const char*>(msg<id>(maker, "description"), "UTF8String");
      check(called && std::string(called) == title, "called by the plugin's name in a host's menu of views");
    }
    id view = reinterpret_cast<id (*)(id, SEL, AudioUnit, Extent)>(objc_msgSend)(
        maker, sel_registerName("uiViewForAudioUnit:withSize:"), unit, Extent{400.0, 300.0});
    check(view != nullptr, round == 0 ? "a view comes back" : "and another, the next time");
    if (!view) break;
    const Rect4 frame = rectOf(view, "frame");
    // 400 x 300 is what hosts say who have no better idea.
    const double more = round > 0 ? 1.0 : 0.0;
    check(frame.w == designed.w + 90.0 * more && frame.h == designed.h + 60.0 * more,
          round == 0 ? "of the size it was designed at" : "as large as the last was left");
    if (round > 0)
      check(find(view, page ? "WKWebView" : "SonoreNativeView") != nullptr, "with the editor in it");
    msg<void>(host.view, "addSubview:", view);
    wait(0.2, nullptr);
    if (page && round == 0) {
      id web = find(view, "WKWebView");
      check(web != nullptr, "in a web view");
      if (web)
        checkPage(web, value,
                  [&](double v) {
                    AudioUnitSetParameter(unit, 0, kAudioUnitScope_Global, 0, (float) v, 0);
                  },
                  p.minValue, p.maxValue);
      if (web) checkFileDialog(web, unit);
    } else if (!page && round == 0) {
      id ours = find(view, "SonoreNativeView");
      check(ours != nullptr, "in a view of ours");
      if (ours) {
        check(coloursIn(picture(ours)) > 8, "with something drawn in it");
        const auto before = picture(ours);
        AudioUnitSetParameter(unit, 0, kAudioUnitScope_Global, 0, p.maxValue, 0);
        wait(0.3, nullptr);
        check(picture(ours) != before, "a knob follows the host with the mouse still");
      }
    }
    if (round == 0) {
      // A host that makes the view bigger tells it nothing else.
      reinterpret_cast<void (*)(id, SEL, Extent)>(objc_msgSend)(
          view, sel_registerName("setFrameSize:"), Extent{frame.w + 90.0, frame.h + 60.0});
      if (id ours = find(view, page ? "WKWebView" : "SonoreNativeView")) {
        const Rect4 grown = rectOf(ours, "frame");
        check(grown.w == frame.w + 90.0 && grown.h == frame.h + 60.0, "and grows with its frame");
      }
      wait(0.3, nullptr);
    }
    msg<void>(view, "removeFromSuperview");
    msg<void>(maker, "release");
  }
  // And Apple's own hosting, start to finish.
  dlopen("/System/Library/Frameworks/CoreAudioKit.framework/CoreAudioKit", RTLD_NOW);
  id hosted = reinterpret_cast<id (*)(id, SEL, AudioComponentDescription, id*)>(objc_msgSend)(
      msg<id>(cls("AUAudioUnit"), "alloc"), sel_registerName("initWithComponentDescription:error:"),
      desc, nullptr);
  __block bool answered = false, shown = false;
  msg<void>(hosted, "requestViewControllerWithCompletionHandler:", ^(id controller) {
    answered = true;
    shown = controller &&
            find(msg<id>(controller, "view"), page ? "WKWebView" : "SonoreNativeView") != nullptr;
  });
  bool* const done = &answered;
  check(wait(5.0, [done] { return *done; }) && shown, "the system's own host shows it too");
  msg<void>(hosted, "release");
  CFRelease(info.mCocoaAUViewBundleLocation);
  CFRelease(info.mCocoaAUViewClass[0]);
  AudioUnitUninitialize(unit);
  check(AudioComponentInstanceDispose(unit) == noErr, "and the unit goes");
  wait(0.2, nullptr); // whatever it left on the run loop has its chance to be a mistake
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── editors on a Mac ──\n");
  if (argc < 2) return 2;
  dlopen("/System/Library/Frameworks/Cocoa.framework/Cocoa", RTLD_NOW);
  id pool = msg<id>(msg<id>(cls("NSAutoreleasePool"), "alloc"), "init");
  id screens = msg<id>(cls("NSScreen"), "screens");
  if (!screens || msg<unsigned long>(screens, "count") == 0) {
    std::printf("  ---- SKIPPED: no desktop to be a window on ----\n");
    return 0;
  }
  msg<BOOL>(msg<id>(cls("NSApplication"), "sharedApplication"), "setActivationPolicy:", 2l);
  // Each in a program of its own. The first is given the units by the system,
  // which are the installed ones where there are any, and the second would meet
  // the same classes twice.
  if (argc < 3) testHosted(argv[1]);
  else testAudioUnit(argv[1], "SonoreSynthAU", kAudioUnitType_MusicDevice, 'Tst1', false, Extent{700.0, 640.0},
                     "Sonore Synth");
  if (argc >= 3) testAudioUnit(argv[1], "SonoreSaturatorAU", kAudioUnitType_Effect, 'Tst2', true, Extent{620.0, 300.0},
                                "Sonore Saturator");
  msg<void>(pool, "drain");
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE MAC EDITOR TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
#endif
