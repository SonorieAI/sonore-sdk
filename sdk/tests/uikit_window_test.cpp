// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: two iOS editors in one process, each with its menus in its own
// window.
//
// iOS runs every instance a host has of an AUv3 in one process, and a menu is
// a view in its editor's UIWindow. Which one was a single "main" window for the
// whole process: with two editors open the first one's menus came up in the
// second's window, and once that had closed they did not come up at all.
//
// There is no iPhone here. gfx/window_uikit.h is compiled as the iOS syntax
// check compiles it, against tests/au_shim, and run on the few Objective-C
// calls below: views that know their superview and their window, and nothing
// else. It proves which window a menu is put in; that UIKit shows it there is
// for a device. x86-64 Linux only: objc_msgSend hands its arguments on
// untouched, which takes a few lines of assembly.
//
// And the standalone app's life cycle (standalone_ios.h), told in the order
// UIKit's documentation gives: launched, in front, in the background, its
// scene taken away and another connected. It proves what the app does when
// it is told those things, with scenes and without; that UIKit tells it them
// is for a simulator. And what a call does to its sound: over, over while the
// session still refuses, and never said to be over; and to what is played
// while it lasts.
//
// And what a web page asks with alert, confirm and prompt (webview_cocoa.h), on
// an iPhone and on a Mac: that it is asked, that the page is answered once
// whatever becomes of the dialog, and that nothing stays up when the editor
// goes. How it looks is for the two of them.
#include <sys/wait.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <sonore/gfx/native_editor.h>

// The app is an instrument: an effect asks for the microphone first.
#define SONORE_BUILD_STANDALONE 1
#define SONORE_STANDALONE_NO_MAIN 1
#include <sonore/audio.h>
#define SONORE_NUM_PARAMS 1
static int g_began = 0, g_ended = 0, g_letGo = 0; // the notes the plugin was given, and "all notes off"
struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*, sonore::MidiBuffer& midi) {
    for (const auto m : midi) {
      g_began += m.getMessage().isNoteOn();
      g_ended += m.getMessage().isNoteOff();
      g_letGo += m.getMessage().isController() && m.getMessage().getControllerNumber() == 123;
    }
  }
};
#include <sonore/plugin.h>
static const sonore::ParamInfo kAppParams[1] = {{"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0}};
static const sonore::PluginDescriptor kDesc = [] {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.app";
  d.name = "Sonore App";
  d.vendor = "Sonorie";
  d.params = kAppParams;
  d.numParams = 1;
  d.isInstrument = true;
  return d;
}();
#include <sonore/formats.h>

#include "temp_path.h"

using namespace sonore::gfx;
using uikit::CGPoint2;
using uikit::CGRect2;

// ── The least of an Objective-C runtime ──────────────────────────────────────

struct objc_class {
  Class isa = nullptr;
  std::string name;
  Class parent = nullptr;
  std::map<std::string, void*> methods;
};
struct objc_selector {
  std::string name;
};

namespace {

struct View : objc_object {
  View* superview = nullptr;
  void* owner = nullptr;
  CGRect2 frame{};
  // Of a window, its controller and its scene; of a controller, its view; of a
  // scene's configuration, the class of its delegate.
  View* content = nullptr;
  id scene = nullptr;
  Class delegateClass = nullptr;
  std::string text;
};

std::vector<std::unique_ptr<View>> g_views; // kept to the end: release is not counted here

std::map<std::string, std::unique_ptr<objc_class>>& classes() {
  static std::map<std::string, std::unique_ptr<objc_class>> all;
  return all;
}

Class makeClass(const char* name, Class parent) {
  std::unique_ptr<objc_class>& c = classes()[name];
  c.reset(new objc_class());
  c->name = name;
  c->parent = parent;
  return c.get();
}

View* newView(Class c) {
  g_views.emplace_back(new View());
  g_views.back()->isa = c;
  return g_views.back().get();
}

id viewAlloc(id c, SEL) { return newView((Class) c); }
id viewInit(id self, SEL, CGRect2 frame) {
  static_cast<View*>(self)->frame = frame;
  return self;
}
CGRect2 viewFrame(id self, SEL) { return static_cast<View*>(self)->frame; }
void viewSetFrame(id self, SEL, CGRect2 frame) { static_cast<View*>(self)->frame = frame; }
void viewAdd(id self, SEL, id child) { static_cast<View*>(child)->superview = static_cast<View*>(self); }
void viewRemove(id self, SEL) { static_cast<View*>(self)->superview = nullptr; }
id viewWindow(id self, SEL) {
  View* v = static_cast<View*>(self);
  while (v && v->isa->name != "UIWindow") v = v->superview;
  return v;
}

void setUpUIKit() {
  Class view = makeClass("UIView", nullptr);
  view->methods["alloc"] = (void*) &viewAlloc;
  view->methods["initWithFrame:"] = (void*) &viewInit;
  view->methods["frame"] = view->methods["bounds"] = (void*) &viewFrame;
  view->methods["setFrame:"] = (void*) &viewSetFrame;
  view->methods["addSubview:"] = (void*) &viewAdd;
  view->methods["removeFromSuperview"] = (void*) &viewRemove;
  view->methods["window"] = (void*) &viewWindow;
  makeClass("UIWindow", view);
}

// ── And of the rest of UIKit, for the app ──

struct Insets { double top, left, bottom, right; };

id self_(id self, SEL) { return self; }
Insets notch(id, SEL) { return {47.0, 0.0, 34.0, 0.0}; }
id sharedScreen(id, SEL) {
  static View* screen = [] {
    View* s = newView(objc_getClass("UIScreen"));
    s->frame = CGRect2{{0.0, 0.0}, {390.0, 844.0}};
    return s;
  }();
  return screen;
}
id initOnScene(id self, SEL, id scene) {
  static_cast<View*>(self)->scene = scene;
  static_cast<View*>(self)->frame = static_cast<View*>(scene)->frame;
  return self;
}
void setScene(id self, SEL, id scene) { static_cast<View*>(self)->scene = scene; }
id sceneOf(id self, SEL) { return static_cast<View*>(self)->scene; }
void setContent(id self, SEL, id content) { static_cast<View*>(self)->content = static_cast<View*>(content); }
id contentOf(id self, SEL) { return static_cast<View*>(self)->content; }
/** On screen: the controller makes its view, and lays it out at the window's size. */
void showOnScreen(id self, SEL) {
  View* window = static_cast<View*>(self);
  View* controller = window->content;
  if (!controller) return;
  if (!controller->content) uikit::send<void>(controller, "loadView");
  controller->content->superview = window;
  controller->content->frame = CGRect2{{0.0, 0.0}, window->frame.size};
  uikit::send<void>(controller, "viewDidLayoutSubviews");
}
id makeConfiguration(id c, SEL, id, id) { return newView((Class) c); }
void setDelegateClass(id self, SEL, Class c) { static_cast<View*>(self)->delegateClass = c; }
id roleOf(id self, SEL) { return static_cast<View*>(self)->scene; }
BOOL yes(id, SEL) { return YES; }
bool g_sessionRefuses = false; // somebody else has the audio session still
BOOL activate(id, SEL) { return g_sessionRefuses ? NO : YES; }

void setUpApp() {
  Class view = objc_getClass("UIView");
  view->methods["safeAreaInsets"] = (void*) &notch;
  Class window = objc_getClass("UIWindow");
  window->methods["initWithWindowScene:"] = (void*) &initOnScene;
  window->methods["setWindowScene:"] = (void*) &setScene;
  window->methods["windowScene"] = (void*) &sceneOf;
  window->methods["setRootViewController:"] = (void*) &setContent;
  window->methods["makeKeyAndVisible"] = (void*) &showOnScreen;
  Class responder = makeClass("UIResponder", nullptr);
  responder->methods["alloc"] = (void*) &viewAlloc;
  responder->methods["init"] = (void*) &self_;
  Class controller = makeClass("UIViewController", responder);
  controller->methods["setView:"] = (void*) &setContent;
  controller->methods["view"] = (void*) &contentOf;
  Class screen = makeClass("UIScreen", nullptr);
  screen->methods["mainScreen"] = (void*) &sharedScreen;
  screen->methods["bounds"] = (void*) &viewFrame;
  Class scene = makeClass("UIWindowScene", nullptr);
  scene->methods["coordinateSpace"] = (void*) &self_;
  scene->methods["bounds"] = (void*) &viewFrame;
  makeClass("UISceneSession", nullptr)->methods["role"] = (void*) &roleOf;
  Class configuration = makeClass("UISceneConfiguration", nullptr);
  configuration->methods["configurationWithName:sessionRole:"] = (void*) &makeConfiguration;
  configuration->methods["setDelegateClass:"] = (void*) &setDelegateClass;
  Class session = makeClass("AVAudioSession", nullptr);
  session->methods["sharedInstance"] = (void*) &viewAlloc;
  session->methods["setCategory:mode:options:error:"] = (void*) &yes;
  session->methods["setActive:error:"] = (void*) &activate;
}

} // namespace

extern "C" {
void answerNothing(); // zero, whatever the caller expects of it
void* findMethod(id self, SEL op) {
  if (!self) return (void*) &answerNothing;
  // A message to a class, or to an object of one.
  Class c = self->isa ? self->isa : (Class) self;
  for (; c; c = c->parent) {
    const auto found = c->methods.find(op->name);
    if (found != c->methods.end()) return found->second;
  }
  return (void*) &answerNothing;
}

#define SAVE_ARGUMENTS                                                                                  \
  "  pushq %rbp\n  movq %rsp, %rbp\n  subq $192, %rsp\n"                                                \
  "  movq %rdi, -8(%rbp)\n  movq %rsi, -16(%rbp)\n  movq %rdx, -24(%rbp)\n"                             \
  "  movq %rcx, -32(%rbp)\n  movq %r8, -40(%rbp)\n  movq %r9, -48(%rbp)\n"                              \
  "  movups %xmm0, -64(%rbp)\n  movups %xmm1, -80(%rbp)\n  movups %xmm2, -96(%rbp)\n"                   \
  "  movups %xmm3, -112(%rbp)\n  movups %xmm4, -128(%rbp)\n  movups %xmm5, -144(%rbp)\n"
#define CALL_IT                                                                                         \
  "  call findMethod@PLT\n  movq %rax, %r11\n"                                                          \
  "  movq -8(%rbp), %rdi\n  movq -16(%rbp), %rsi\n  movq -24(%rbp), %rdx\n"                             \
  "  movq -32(%rbp), %rcx\n  movq -40(%rbp), %r8\n  movq -48(%rbp), %r9\n"                              \
  "  movups -64(%rbp), %xmm0\n  movups -80(%rbp), %xmm1\n  movups -96(%rbp), %xmm2\n"                   \
  "  movups -112(%rbp), %xmm3\n  movups -128(%rbp), %xmm4\n  movups -144(%rbp), %xmm5\n"                \
  "  leave\n  jmp *%r11\n"

__asm__(".text\n"
        ".globl objc_msgSend\n.type objc_msgSend, @function\nobjc_msgSend:\n" SAVE_ARGUMENTS CALL_IT
        // The struct's address first, and everything else one along.
        ".globl objc_msgSend_stret\n.type objc_msgSend_stret, @function\nobjc_msgSend_stret:\n" SAVE_ARGUMENTS
        "  movq %rsi, %rdi\n  movq %rdx, %rsi\n" CALL_IT
        ".globl answerNothing\n.type answerNothing, @function\nanswerNothing:\n"
        "  xorl %eax, %eax\n  xorps %xmm0, %xmm0\n  xorps %xmm1, %xmm1\n  ret\n"
        ".section .note.GNU-stack,\"\",@progbits\n.text\n");

Class objc_getClass(const char* name) {
  const auto found = classes().find(name);
  return found == classes().end() ? nullptr : found->second.get();
}
Class objc_allocateClassPair(Class parent, const char* name, size_t) { return makeClass(name, parent); }
void objc_registerClassPair(Class) {}
SEL sel_registerName(const char* name) {
  static std::map<std::string, std::unique_ptr<objc_selector>> all;
  std::unique_ptr<objc_selector>& s = all[name];
  if (!s) s.reset(new objc_selector{name});
  return s.get();
}
BOOL class_addMethod(Class c, SEL name, IMP method, const char*) {
  c->methods[name->name] = (void*) method;
  return YES;
}
BOOL class_addIvar(Class, const char*, size_t, uint8_t, const char*) { return YES; }
Ivar object_getInstanceVariable(id object, const char*, void** value) {
  *value = static_cast<View*>(object)->owner;
  return nullptr;
}
Ivar object_setInstanceVariable(id object, const char*, void* value) {
  static_cast<View*>(object)->owner = value;
  return nullptr;
}

// Found by name (dlsym), and never called: there is no data to draw from.
void CGColorSpaceCreateDeviceRGB() {}
void CGColorSpaceRelease() {}
void CGDataProviderCreateWithCFData() {}
void CGDataProviderRelease() {}
void CGImageCreate() {}
void CGImageRelease() {}
}

// A CFString is its text, as the shim's CFSTR has it.
CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char* text, CFStringEncoding) {
  static std::deque<std::string> kept;
  kept.emplace_back(text);
  return CFSTR(kept.back().c_str());
}
Boolean CFStringGetCString(CFStringRef s, char* out, CFIndex size, CFStringEncoding) {
  std::snprintf(out, (size_t) size, "%s", (const char*) (const void*) s);
  return 1;
}
CFIndex CFStringGetLength(CFStringRef s) { return (CFIndex) std::strlen((const char*) (const void*) s); }
CFIndex CFStringGetMaximumSizeForEncoding(CFIndex length, CFStringEncoding) { return 4 * length; }
CFTypeRef CFAutorelease(CFTypeRef object) { return object; }
void CFRelease(CFTypeRef) {}
CFDataRef CFDataCreate(CFAllocatorRef, const UInt8*, CFIndex) { return nullptr; }


// ── What the app calls beside UIKit: a RemoteIO that counts, and no keyboard ──

namespace {
bool g_infoPlistHasScenes = false; // UIApplicationSceneManifest is in the app's Info.plist
bool g_playing = false;            // RemoteIO is running
CFNotificationCallback g_sessionNews = nullptr; // who hears of interruptions
void* g_sessionListener = nullptr;
std::function<void(id app)> g_life; // what happens to the app after it was made
} // namespace

extern "C" {
Method class_getInstanceMethod(Class, SEL) { return nullptr; }
IMP method_getImplementation(Method) { return nullptr; }
BOOL class_addProtocol(Class, Protocol*) { return YES; }
Protocol* objc_getProtocol(const char*) { return nullptr; }
const char* class_getName(Class c) { return c->name.c_str(); }
int UIApplicationMain(int, char*[], void*, void* delegateName) {
  g_life(newView(objc_getClass((const char*) delegateName)));
  return 0;
}
}
const CFRunLoopMode kCFRunLoopDefaultMode = CFSTR("kCFRunLoopDefaultMode");
const CFRunLoopMode kCFRunLoopCommonModes = CFSTR("kCFRunLoopCommonModes");
const CFStringRef kMIDIPropertyDisplayName = CFSTR("displayName");
CFBundleRef CFBundleGetMainBundle() { return (CFBundleRef) (void*) &g_infoPlistHasScenes; }
CFTypeRef CFBundleGetValueForInfoDictionaryKey(CFBundleRef, CFStringRef key) {
  const bool scenes = std::strcmp((const char*) (const void*) key, "UIApplicationSceneManifest") == 0;
  return scenes && g_infoPlistHasScenes ? key : nullptr;
}
// The one dictionary there is, an interruption's, holds one number, its type.
CFTypeID CFGetTypeID(CFTypeRef) { return 1; }
CFTypeID CFNumberGetTypeID() { return 1; }
Boolean CFNumberGetValue(CFNumberRef number, CFNumberType, void* out) {
  *(long*) out = *(const long*) (const void*) number;
  return 1;
}
const void* CFDictionaryGetValue(CFDictionaryRef d, const void*) { return (const void*) d; }
CFNotificationCenterRef CFNotificationCenterGetLocalCenter() { return (CFNotificationCenterRef) (void*) &g_playing; }
void CFNotificationCenterAddObserver(CFNotificationCenterRef, const void* listener, CFNotificationCallback callback,
                                     CFStringRef, const void*, CFNotificationSuspensionBehavior) {
  g_sessionNews = callback;
  g_sessionListener = const_cast<void*>(listener);
}
void CFNotificationCenterRemoveEveryObserver(CFNotificationCenterRef, const void*) { g_sessionNews = nullptr; }
CFAbsoluteTime CFAbsoluteTimeGetCurrent() { return 0.0; }
CFRunLoopRef CFRunLoopGetMain() { return nullptr; }
CFRunLoopRunResult CFRunLoopRunInMode(CFRunLoopMode, CFTimeInterval, Boolean) { return 0; }
CFRunLoopTimerRef CFRunLoopTimerCreate(CFAllocatorRef, CFAbsoluteTime, CFTimeInterval, CFOptionFlags, CFIndex,
                                       CFRunLoopTimerCallBack, CFRunLoopTimerContext*) {
  return nullptr;
}
void CFRunLoopAddTimer(CFRunLoopRef, CFRunLoopTimerRef, CFRunLoopMode) {}
AudioComponent AudioComponentFindNext(AudioComponent, const AudioComponentDescription*) {
  return (AudioComponent) (void*) &g_playing;
}
OSStatus AudioComponentInstanceNew(AudioComponent, AudioComponentInstance* out) {
  *out = (AudioComponentInstance) (void*) &g_playing;
  return noErr;
}
OSStatus AudioComponentInstanceDispose(AudioComponentInstance) { return noErr; }
OSStatus AudioUnitSetProperty(AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement, const void*, UInt32) {
  return noErr;
}
OSStatus AudioUnitInitialize(AudioUnit) { return noErr; }
OSStatus AudioUnitUninitialize(AudioUnit) { return noErr; }
OSStatus AudioUnitRender(AudioUnit, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32,
                         AudioBufferList*) {
  return noErr;
}
OSStatus AudioOutputUnitStart(AudioUnit) {
  g_playing = true;
  return noErr;
}
OSStatus AudioOutputUnitStop(AudioUnit) {
  g_playing = false;
  return noErr;
}
OSStatus MIDIClientCreate(CFStringRef, MIDINotifyProc, void*, MIDIClientRef*) { return -1; }
OSStatus MIDIClientDispose(MIDIClientRef) { return noErr; }
OSStatus MIDIInputPortCreate(MIDIClientRef, CFStringRef, MIDIReadProc, void*, MIDIPortRef*) { return -1; }
OSStatus MIDIPortConnectSource(MIDIPortRef, MIDIEndpointRef, void*) { return -1; }
OSStatus MIDIPortDispose(MIDIPortRef) { return noErr; }
ItemCount MIDIGetNumberOfSources() { return 0; }
MIDIEndpointRef MIDIGetSource(ItemCount) { return 0; }
OSStatus MIDIObjectGetStringProperty(MIDIObjectRef, CFStringRef, CFStringRef*) { return -1; }

// ── The test ─────────────────────────────────────────────────────────────────

static int g_failures = 0;
static void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

static id windowOf(void* view) { return view ? viewWindow((id) view, nullptr) : nullptr; }

// ── The app ──────────────────────────────────────────────────────────────────

namespace app = sonore::standalone::iosapp;

/** The app from its first call to `life`, in a process of its own: there is one
 *  app to a process, and it keeps what it makes. */
static void runTheApp(bool scenesInInfoPlist, const std::function<void(id)>& life) {
  std::fflush(stdout);
  const pid_t child = fork();
  if (child == 0) {
    g_failures = 0;
    setUpApp();
    g_infoPlistHasScenes = scenesInInfoPlist;
    g_life = life;
    static sonore::standalone::App theApp;
    sonore::standalone::Options opt;
    opt.fresh = true;
    app::runApp(theApp, opt);
    std::fflush(stdout);
    _exit(g_failures < 100 ? g_failures : 100);
  }
  int status = 0;
  waitpid(child, &status, 0);
  const bool ended = child > 0 && WIFEXITED(status);
  check(ended, "the app ran to its end");
  if (ended) g_failures += WEXITSTATUS(status);
}

static View* theWindow() { return static_cast<View*>(app::rt().window); }
static bool editorIn(View* window) {
  sonore::clapwrap::Instance& inst = app::rt().app->instance;
  return window && inst.guiCreated && inst.guiIsNative && windowOf(inst.nativeEditor.handle()) == window;
}
/** The gain is moved: is it in the session's file, which held another before? */
static bool keeps(float gain, const std::function<void()>& what) {
  app::rt().app->instance.params[0] = gain;
  what();
  std::vector<uint8_t> file, now;
  return sonore::standalone::readSession(sonore::standalone::sessionPath(), file) &&
         sonore::clapwrap::captureStateBlob(&app::rt().app->instance, now) && !file.empty() && file == now;
}
static View* newScene(double width, double height) {
  View* scene = newView(objc_getClass("UIWindowScene"));
  scene->frame = CGRect2{{0.0, 0.0}, {width, height}};
  return scene;
}
static void launch(id delegate) {
  uikit::send<BOOL>(delegate, "application:didFinishLaunchingWithOptions:", (id) nil, (id) nil);
}
/** The delegate UIKit makes for a new scene of `role`: the class the app names. */
static View* delegateFor(id appDelegate, const char* role) {
  View* session = newView(objc_getClass("UISceneSession"));
  session->scene = (id) CFSTR(role);
  View* configuration = static_cast<View*>(uikit::send<id>(
      appDelegate, "application:configurationForConnectingSceneSession:options:", (id) nil, (id) session, (id) nil));
  return configuration && configuration->delegateClass ? newView(configuration->delegateClass) : nullptr;
}

/** The session says that an interruption began, which stops RemoteIO, or ended. */
static void interruption(bool began) {
  static long type;
  type = began ? 1 : 0;
  if (began) g_playing = false;
  if (g_sessionNews)
    g_sessionNews(nullptr, g_sessionListener, CFSTR("AVAudioSessionInterruptionNotification"), nullptr,
                  (CFDictionaryRef) (void*) &type);
}
static void clock(int ticks) {
  for (int i = 0; i < ticks; ++i) app::clockTick(nullptr, nullptr);
}

static void testInterruptions() {
  std::printf("ios app: a call takes the sound away\n");
  runTheApp(false, [](id delegate) {
    const auto toFront = [&] { uikit::send<void>(delegate, "applicationDidBecomeActive:", (id) nil); };
    launch(delegate);
    interruption(true);
    clock(4);
    check(!g_playing, "during the call it is silent");
    interruption(false);
    check(g_playing, "the call over, it sounds");

    interruption(true);
    g_sessionRefuses = true;
    interruption(false);
    clock(4);
    check(!g_playing, "over, with the session still refusing, it is silent");
    g_sessionRefuses = false;
    clock(4);
    check(g_playing, "and sounds once it does not");

    interruption(true);
    toFront();
    check(g_playing, "nobody said that it was over: in front again, it sounds");
    interruption(true);
    g_sessionRefuses = true;
    toFront();
    check(!g_playing, "in front while the call goes on, it is silent");
    g_sessionRefuses = false;
    clock(4);
    check(g_playing, "and sounds once the session lets it");
  });
}

static void testPlayedDuringACall() {
  std::printf("ios app: what is played while a call has the sound\n");
  runTheApp(false, [](id delegate) {
    launch(delegate);
    sonore::standalone::App& a = *app::rt().app;
    a.midiOpen = true; // a keyboard; the CoreMIDI there is here has none
    const auto host = sonore::clapwrap::makeEditorHost(&a.instance);
    // RemoteIO asks for a block, if it is running: what the plugin was given.
    const auto block = [&] {
      static float out[512];
      g_began = g_ended = g_letGo = 0;
      if (g_playing) sonore::standalone::renderInterleaved(a, out, 256, 2);
    };
    const auto keys = [&](int n) { // on the keyboard and on the screen
      for (int i = 0; i < n; ++i) {
        a.midiQueue.push(0x90, (uint8_t) (40 + i), 100);
        a.midiQueue.push(0x80, (uint8_t) (40 + i), 0);
        host.noteOn(60 + i, 0.8f);
        host.noteOff(60 + i);
      }
    };
    block();

    interruption(true);
    keys(10);
    clock(4);
    interruption(false);
    block();
    std::printf("       the first block: %d notes, %d ends\n", g_began, g_ended);
    check(g_playing && g_began == 0 && g_ended == 0, "the call over, it does not sound all at once");
    check(g_letGo == 16, "and what was held is let go of");
    keys(1);
    block();
    check(g_began == 2 && g_ended == 2 && g_letGo == 0, "what is played next is heard");

    // Three minutes of a keyboard saying that it is there, and a chord whose
    // end found the queue full.
    interruption(true);
    for (int i = 0; i < 508; ++i) a.midiQueue.push(0xFE, 0, 0);
    for (const int status : {0x90, 0x80})
      for (const int note : {48, 52, 55}) a.midiQueue.push((uint8_t) status, (uint8_t) note, 100);
    interruption(false);
    block();
    check(g_began == 0 && g_letGo == 16, "nor does a chord begin that would never end");

    // A key that is down when the call comes, and a call nothing is played in.
    interruption(true);
    interruption(false);
    block();
    check(g_playing && g_letGo == 0, "with nothing played, nothing is let go of");

    // In front again before iOS says that the call is over: it plays by then.
    interruption(true);
    uikit::send<void>(delegate, "applicationDidBecomeActive:", (id) nil);
    block();
    keys(1);
    interruption(false);
    block();
    check(g_playing && g_began == 2 && g_ended == 2, "told late, what was played since is all heard");

    // The session refuses, and lets it a while later.
    interruption(true);
    g_sessionRefuses = true;
    interruption(false);
    clock(2);
    keys(10);
    g_sessionRefuses = false;
    clock(4);
    block();
    std::printf("       the first block: %d notes, %d ends\n", g_began, g_ended);
    check(g_playing && g_began == 0 && g_ended == 0 && g_letGo == 16, "nor when it was a while before it opened");
  });
}

static void testTheApp() {
  std::printf("ios app: launch, background, and a scene taken away\n");
  setenv("HOME", sonoretest::tempDir().c_str(), 1);
  static const char* const kWindowRole = "UIWindowSceneSessionRoleApplication";

  // The Info.plist sonore_add_standalone writes names the scene's delegate,
  // and iOS keeps that name with the scene: it is one the app registers.
  std::ifstream plistFile(SONORE_TEST_IOS_PLIST);
  std::stringstream plist;
  plist << plistFile.rdbuf();
  const std::string text = plist.str();
  check(text.find("<key>UIApplicationSceneManifest</key>") != std::string::npos &&
            text.find(std::string("<key>") + kWindowRole + "</key>") != std::string::npos &&
            text.find("<key>UISceneDelegateClassName</key>\n          <string>SonoreSceneDelegate</string>") !=
                std::string::npos,
        "the app's Info.plist declares its scene");

  runTheApp(true, [](id delegate) {
    check(objc_getClass("SonoreSceneDelegate") != nullptr, "the class it names is there when UIKit starts");
    launch(delegate);
    check(!theWindow() && !g_playing, "launched, it waits for its scene");
    check(!delegateFor(delegate, "UIWindowSceneSessionRoleExternalDisplay"), "an external display is left to iOS");
    id scenes = delegateFor(delegate, kWindowRole);
    check(scenes && ((View*) scenes)->isa == objc_getClass("SonoreSceneDelegate"), "a new scene gets that delegate");
    View* first = newScene(390.0, 844.0);
    uikit::send<void>(scenes, "scene:willConnectToSession:options:", (id) first, (id) nil, (id) nil);
    View* const window = theWindow();
    check(window && window->scene == first && editorIn(window), "its window is the scene's, with the editor in it");
    check(!g_playing, "and nothing sounds before it is in front");
    uikit::send<void>(scenes, "sceneDidBecomeActive:", (id) first);
    check(g_playing, "in front, it sounds");
    check(keeps(-6.0f, [&] { uikit::send<void>(scenes, "sceneDidEnterBackground:", (id) first); }),
          "in the background the sound is saved");
    check(!g_playing, "and stops");
    uikit::send<void>(scenes, "sceneDidBecomeActive:", (id) first);
    check(g_playing && theWindow() == window && editorIn(window), "in front again, it sounds");

    check(keeps(-12.0f, [&] { uikit::send<void>(scenes, "sceneDidDisconnect:", (id) first); }),
          "swiped away from the front, it is saved too");
    check(!g_playing && window && !window->scene, "is silent, and lets go of the scene");
    View* second = newScene(844.0, 390.0);
    id again = delegateFor(delegate, kWindowRole);
    uikit::send<void>(again, "scene:willConnectToSession:options:", (id) second, (id) nil, (id) nil);
    uikit::send<void>(again, "sceneDidBecomeActive:", (id) second);
    check(g_playing && theWindow() == window && window && window->scene == second && editorIn(window),
          "come back to in another scene, the editor is in that one");
    check(window && window->frame.size.width == 844.0 && window->frame.size.height == 390.0, "at its size");
    uikit::send<void>(scenes, "sceneDidDisconnect:", (id) first);
    check(g_playing && window && window->scene == second, "a scene that goes late takes nothing from it");
  });

  // An Info.plist of the developer's own, from before scenes.
  runTheApp(false, [](id delegate) {
    launch(delegate);
    View* const window = theWindow();
    check(editorIn(window) && window && !window->scene && g_playing, "with no scene declared it is up once launched");
    uikit::send<void>(delegate, "applicationDidBecomeActive:", (id) nil);
    check(theWindow() == window && g_playing, "and stays so in front");
    check(keeps(-18.0f, [&] { uikit::send<void>(delegate, "applicationDidEnterBackground:", (id) nil); }) && !g_playing,
          "in the background it is saved and silent");
    View* scene = newScene(390.0, 844.0);
    uikit::send<void>((id) delegateFor(delegate, kWindowRole), "scene:willConnectToSession:options:", (id) scene,
                      (id) nil, (id) nil);
    check(theWindow() == window && window && window->scene == scene && editorIn(window),
          "and where UIKit connects one all the same, the window moves to it");
  });
}

/** The generic editor on a phone, beside another in a window of another size. */
CGPoint2 toWindow(id self, SEL, CGPoint2 at, id) {
  for (View* v = static_cast<View*>(self); v; v = v->superview) at = {at.x + v->frame.origin.x, at.y + v->frame.origin.y};
  return at;
}

void testOnAPhone() {
  Class view = objc_getClass("UIView");
  view->methods["convertPoint:toView:"] = (void*) &toWindow;
  view->methods["safeAreaInsets"] = (void*) &notch;
  View* phone = newView(objc_getClass("UIWindow"));
  View* wide = newView(objc_getClass("UIWindow"));
  phone->frame = CGRect2{{0.0, 0.0}, {390.0, 844.0}};
  wide->frame = CGRect2{{0.0, 0.0}, {1000.0, 1300.0}};
  View* place = newView(view);
  place->frame = CGRect2{{0.0, 47.0}, {390.0, 763.0}};
  place->superview = phone;

  std::vector<sonore::ParamInfo> params(40, sonore::ParamInfo{"p", "Parameter", "", 0.0f, 1.0f, 0.5f, 0});
  std::vector<float> values(40, 0.5f);
  EditorHost host;
  host.getParameter = [&](int i) { return values[(size_t) i]; };
  host.setParameter = [&](int i, float v) { values[(size_t) i] = v; };
  NativeEditor editor, other;
  check(editor.open(place, params.data(), 40, host, 390, 763) && other.open(wide, params.data(), 40, host, 1000, 1300),
        "an editor opens on a phone, and another in a larger window");

  ComboBox box;
  box.setItems({"Sine", "Saw", "Square", "Triangle", "Noise", "Off", "On"});
  box.setBounds({150.0f, 700.0f, 200.0f, 24.0f});
  editor.content()->onOpenComboMenu(box);
  const auto menu = [&] { return editor.popup().isOpen() ? ((View*) editor.popup().handle())->frame : CGRect2{}; };
  check(menu().size.height > 0.0 && menu().origin.y + menu().size.height <= 747.0,
        "near the bottom of the phone a menu opens upwards");
  box.setItems(std::vector<std::string>(60, "Item"));
  editor.content()->onOpenComboMenu(box);
  check(menu().size.height > 500.0 && menu().origin.y >= 47.0 && menu().origin.y + menu().size.height <= 810.0,
        "and a long one stays between the notch and the home indicator");
  editor.popup().close();

  const auto finger = [&](PointerSample::Phase phase, float x, float y) {
    PointerSample s;
    s.phase = phase;
    s.rootPosition = {x, y};
    s.input.type = MouseInputSourceType::Touch;
    s.primary = true;
    MouseInputSources::instance().handle(*editor.window()->router(), s);
  };
  const auto drag = [&](float x, float from, float to) {
    finger(PointerSample::Phase::Down, x, from);
    for (int i = 1; i <= 10; ++i) finger(PointerSample::Phase::Move, x, from + (to - from) * (float) i / 10.0f);
    finger(PointerSample::Phase::Up, x, to);
    return -editor.content()->bounds().y;
  };
  check(drag(387.0f, 20.0f, 220.0f) > 50.0f, "a finger on the scroll bar, at the very edge, moves it");
  drag(387.0f, 220.0f, 0.0f);
  const float byName = drag(30.0f, 500.0f, 380.0f);
  check(byName > 100.0f && byName < 140.0f, "and one on a name moves the rows as far as it goes");
}

// ── What a page asks ─────────────────────────────────────────────────────────

namespace pagetest {

using HeapBlock = sonore::detail::BlockLiteral<void*, void (*)(void*, void*)>;

/** The dialog that is up: an alert of UIKit's, or a sheet of AppKit's. */
struct Shown {
  bool up = false;
  bool attached = false; // a sheet, answered or not, until it is taken off its window
  std::string message;
  std::vector<std::string> buttons;
  std::vector<HeapBlock*> pressed; // a button's block; a sheet has one for all
  View* field = nullptr;
  View* over = nullptr;
};
Shown g_shown;
bool g_uikitRefuses = false;
HeapBlock* g_clock = nullptr;

/** As the frameworks do: a copy of a block is a reference to it. */
HeapBlock* keep(void* block) {
  static_cast<HeapBlock*>(block)->flags += sonore::detail::kBlockOneReference;
  return static_cast<HeapBlock*>(block);
}
void gone() {
  for (HeapBlock* b : g_shown.pressed) sonore::detail::blockReleaseFunction()(b);
  g_shown.pressed.clear();
  g_shown.up = false;
}

const char* textOf(id self, SEL) { return static_cast<View*>(self)->text.c_str(); }
id newText(id, SEL, const char* text) {
  View* v = newView(objc_getClass("NSString"));
  v->text = text;
  return v;
}
void setText(id self, SEL, id text) { static_cast<View*>(self)->text = static_cast<View*>(text)->text; }
id contentText(id self, SEL) { return newText(nullptr, nullptr, static_cast<View*>(self)->text.c_str()); }
BOOL isKind(id self, SEL, Class wanted) {
  for (Class c = self->isa; c; c = c->parent)
    if (c == wanted) return YES;
  return NO;
}
id superviewOf(id self, SEL) {
  View* v = static_cast<View*>(self);
  return v->content ? v->content : v->superview; // a controller's view has it as its content
}
id initWeb(id self, SEL, CGRect2, id) { return self; }
id newTimer(id, SEL, double, BOOL, id block) {
  g_clock = reinterpret_cast<HeapBlock*>(block);
  return newView(objc_getClass("NSObject"));
}

id newAlert(id c, SEL, id, id message, long) {
  g_shown = Shown();
  g_shown.message = static_cast<View*>(message)->text;
  return newView((Class) c);
}
void addField(id, SEL, id) { g_shown.field = newView(objc_getClass("UITextField")); }
id fields(id, SEL) { return g_shown.field; }
id newAction(id c, SEL, id title, long, id block) {
  View* action = newView((Class) c);
  action->text = static_cast<View*>(title)->text;
  action->owner = keep(block);
  return action;
}
void addAction(id, SEL, id action) {
  g_shown.buttons.push_back(static_cast<View*>(action)->text);
  g_shown.pressed.push_back(static_cast<HeapBlock*>(static_cast<View*>(action)->owner));
}
void present(id self, SEL, id, BOOL, id) {
  if (g_uikitRefuses) return;
  g_shown.over = static_cast<View*>(self);
  g_shown.up = true;
}
id presenting(id, SEL) { return g_shown.up ? g_shown.over : nullptr; }
void dismiss(id, SEL, BOOL, id) { gone(); }

id newSheet(id self, SEL) {
  g_shown = Shown();
  return self;
}
void setMessage(id, SEL, id message) { g_shown.message = static_cast<View*>(message)->text; }
id addButton(id, SEL, id title) {
  g_shown.buttons.push_back(static_cast<View*>(title)->text);
  return nullptr;
}
void setAccessory(id, SEL, id field) { g_shown.field = static_cast<View*>(field); }
id initField(id self, SEL, CGRect2) { return self; }
void beginSheet(id, SEL, id window, id block) {
  g_shown.over = static_cast<View*>(window);
  g_shown.pressed.push_back(keep(block));
  g_shown.up = g_shown.attached = true;
}
id attachedSheet(id self, SEL) { return g_shown.attached ? self : nullptr; }
void orderOut(id, SEL, id) { g_shown.attached = false; }
void endSheet(id, SEL, id) { // and AppKit tells the one that began it
  if (g_shown.up) g_shown.pressed[0]->invoke(g_shown.pressed[0], (void*) -1000);
  gone();
}

void setUpWebKit() {
  Class object = makeClass("NSObject", nullptr);
  object->methods["alloc"] = (void*) &viewAlloc;
  object->methods["init"] = (void*) &self_;
  Class string = makeClass("NSString", object);
  string->methods["stringWithUTF8String:"] = (void*) &newText;
  string->methods["UTF8String"] = (void*) &textOf;
  makeClass("WKWebViewConfiguration", object);
  makeClass("WKUserContentController", object);
  makeClass("WKUserScript", object);
  makeClass("NSTimer", object)->methods["scheduledTimerWithTimeInterval:repeats:block:"] = (void*) &newTimer;
  Class view = objc_getClass("UIView");
  view->methods["nextResponder"] = (void*) &superviewOf;
  view->methods["isKindOfClass:"] = (void*) &isKind;
  Class web = makeClass("WKWebView", view);
  web->methods["initWithFrame:configuration:"] = (void*) &initWeb;
  web->methods["setUIDelegate:"] = (void*) &setScene;
  makeClass("NSBlock", object)->methods["copy"] = (void*) &self_;

  Class controller = makeClass("UIViewController", object);
  controller->methods["isKindOfClass:"] = (void*) &isKind;
  controller->methods["presentViewController:animated:completion:"] = (void*) &present;
  Class alert = makeClass("UIAlertController", controller);
  alert->methods["alertControllerWithTitle:message:preferredStyle:"] = (void*) &newAlert;
  alert->methods["addTextFieldWithConfigurationHandler:"] = (void*) &addField;
  alert->methods["textFields"] = (void*) &fields;
  alert->methods["addAction:"] = (void*) &addAction;
  alert->methods["presentingViewController"] = (void*) &presenting;
  alert->methods["dismissViewControllerAnimated:completion:"] = (void*) &dismiss;
  makeClass("UIAlertAction", object)->methods["actionWithTitle:style:handler:"] = (void*) &newAction;
  Class field = makeClass("UITextField", view);
  field->methods["firstObject"] = (void*) &self_;
  field->methods["setText:"] = (void*) &setText;
  field->methods["text"] = (void*) &contentText;
}

/** AppKit, where there was UIKit. */
void setUpAppKit() {
  Class alert = makeClass("NSAlert", objc_getClass("NSObject"));
  alert->methods["init"] = (void*) &newSheet;
  alert->methods["setMessageText:"] = (void*) &setMessage;
  alert->methods["addButtonWithTitle:"] = (void*) &addButton;
  alert->methods["setAccessoryView:"] = (void*) &setAccessory;
  alert->methods["window"] = (void*) &self_;
  alert->methods["orderOut:"] = (void*) &orderOut;
  alert->methods["sheetParent"] = (void*) &presenting;
  alert->methods["beginSheetModalForWindow:completionHandler:"] = (void*) &beginSheet;
  Class window = objc_getClass("UIWindow");
  window->methods["isVisible"] = (void*) &yes;
  window->methods["attachedSheet"] = (void*) &attachedSheet;
  window->methods["endSheet:"] = (void*) &endSheet;
  Class field = makeClass("NSTextField", objc_getClass("UIView"));
  field->methods["initWithFrame:"] = (void*) &initField;
  field->methods["setStringValue:"] = (void*) &setText;
  field->methods["stringValue"] = (void*) &contentText;
}

/** The block WebKit has the answer in. */
struct Answer {
  Class isa = objc_getClass("NSBlock");
  int flags = 0, reserved = 0;
  void (*invoke)(Answer*, uintptr_t) = [](Answer* self, uintptr_t with) {
    ++self->times;
    self->with = with;
  };
  int times = 0;
  uintptr_t with = 0;
  bool yes() const { return times == 1 && (with & 0xff) == 1; }
  bool no() const { return times == 1 && (with & 0xff) == 0; }
  std::string text() const { return times == 1 && with ? reinterpret_cast<View*>(with)->text : "nothing"; }
};

void press(size_t button, bool mac) {
  if (!g_shown.up || g_shown.pressed.empty()) return;
  g_shown.up = false; // it goes, and then says which
  if (mac) g_shown.pressed[0]->invoke(g_shown.pressed[0], (void*) (1000 + button));
  else if (button < g_shown.pressed.size()) g_shown.pressed[button]->invoke(g_shown.pressed[button], nullptr);
  gone();
}

void testPage(bool mac) {
  std::printf(mac ? "a page asks something, on a Mac\n" : "a page asks something, on an iPhone\n");
  if (mac) setUpAppKit();
  View* window = newView(objc_getClass("UIWindow"));
  View* hostView = newView(objc_getClass("UIView"));
  View* controller = newView(objc_getClass("UIViewController"));
  hostView->superview = window;
  hostView->content = controller;
  sonore::cocoa::WebViewHost page;
  int ticks = 0;
  page.onTick = [&] { ++ticks; };
  const auto open = [&] { return page.create(hostView, 400, 200, "<p>hi", "", "com.sonorie.test.page"); };
  check(open(), "a page opens");
  const auto asks = [&](const char* what, Answer& answer, const char* message, const char* text = nullptr) {
    id web = (id) page.handle();
    id delegate = static_cast<View*>(web)->scene;
    if (text)
      uikit::send<void>(delegate, what, web, newText(nullptr, nullptr, message), newText(nullptr, nullptr, text),
                        (id) nil, (id) (void*) &answer);
    else uikit::send<void>(delegate, what, web, newText(nullptr, nullptr, message), (id) nil, (id) (void*) &answer);
  };
  const char* kAlert = "webView:runJavaScriptAlertPanelWithMessage:initiatedByFrame:completionHandler:";
  const char* kConfirm = "webView:runJavaScriptConfirmPanelWithMessage:initiatedByFrame:completionHandler:";
  const char* kPrompt = "webView:runJavaScriptTextInputPanelWithPrompt:defaultText:initiatedByFrame:completionHandler:";
  const size_t kOk = mac ? 0 : 1, kCancel = mac ? 1 : 0; // UIKit's Cancel is on the left

  Answer yes, no;
  asks(kConfirm, yes, "Delete the preset?");
  check(g_shown.up && g_shown.message == "Delete the preset?" && g_shown.buttons.size() == 2 &&
            g_shown.over == (mac ? window : controller) && yes.times == 0,
        "confirm() asks over the editor, and the page waits");
  press(kOk, mac);
  check(yes.yes(), "OK is yes");
  asks(kConfirm, no, "Delete the preset?");
  check(g_shown.up && no.times == 0, "what it asks straight after is asked too");
  press(kCancel, mac);
  check(no.no(), "and Cancel is no");

  Answer told, named, unnamed;
  asks(kAlert, told, "Saved");
  check(g_shown.up && g_shown.buttons.size() == 1 && told.times == 0, "alert() has one button");
  press(0, mac);
  check(told.times == 1, "and lets the page go on");
  asks(kPrompt, named, "Name?", "Lead");
  check(g_shown.up && g_shown.field && g_shown.field->text == "Lead", "prompt() has a field with what the page put there");
  if (g_shown.field) g_shown.field->text = "Bass";
  press(kOk, mac);
  check(named.text() == "Bass", "and gives what was typed");
  asks(kPrompt, unnamed, "Name?", "Lead");
  press(kCancel, mac);
  check(unnamed.times == 1 && unnamed.with == 0, "or nothing");

  Answer closed, hidden, dead, moved, late;
  asks(kConfirm, closed, "Delete the preset?");
  page.destroy();
  check(closed.no() && !g_shown.up, "the editor closed, the dialog is gone and the page was told no");
  open();
  asks(kConfirm, hidden, "Delete the preset?");
  page.setVisible(false);
  check(hidden.no() && !g_shown.up, "hidden, the same");
  page.setVisible(true);
  asks(kConfirm, dead, "Delete the preset?");
  page.pageDied();
  check(dead.no() && !g_shown.up, "and when the page's process ends");
  asks(kConfirm, moved, "Delete the preset?");
  g_clock->invoke(g_clock, nullptr);
  check(ticks == 1 && moved.times == 0 && g_shown.up, "the editor's clock goes on under it");
  hostView->superview = nullptr;
  g_clock->invoke(g_clock, nullptr);
  check(moved.no() && !g_shown.up, "the window gone from under it, it is gone too");
  asks(kConfirm, late, "Delete the preset?");
  check(late.no() && !g_shown.up, "with no window there is nowhere to ask: no, at once");
  hostView->superview = window;
  if (!mac) {
    Answer refused;
    g_uikitRefuses = true;
    asks(kConfirm, refused, "Delete the preset?");
    g_uikitRefuses = false;
    gone();
    check(refused.no(), "and so where UIKit will not show it");
  }
}

} // namespace pagetest

extern "C" {
// What apple_block.h finds in the C library by name.
void* _NSConcreteGlobalBlock[32];
void* _NSConcreteMallocBlock[32];
void _Block_release(const void* block) {
  auto* b = static_cast<pagetest::HeapBlock*>(const_cast<void*>(block));
  b->flags -= sonore::detail::kBlockOneReference;
  if ((b->flags & 0xfffe) == 0) std::free(b);
}
}

int main() {
  std::printf("uikit window: two editors in one process\n");
  setUpUIKit();
  testTheApp();
  testInterruptions();
  testPlayedDuringACall();
  View* first = newView(objc_getClass("UIWindow"));
  View* second = newView(objc_getClass("UIWindow"));
  first->frame = second->frame = CGRect2{{0.0, 0.0}, {800.0, 600.0}};

  static const sonore::ParamInfo kParams[1] = {{"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0}};
  EditorHost host;
  host.getParameter = [](int) { return 0.0f; };
  host.setParameter = [](int, float) {};
  NativeEditor a, b;
  check(a.open(first, kParams, 1, host, 400, 200) && b.open(second, kParams, 1, host, 400, 200),
        "an editor opens in each of two windows");
  check(windowOf(a.handle()) == first && windowOf(b.handle()) == second, "and each is in its own");

  ComboBox box;
  box.setItems({"Sine", "Saw", "Square"});
  const auto menuOf = [&](NativeEditor& editor) {
    editor.popup().close();
    editor.content()->onOpenComboMenu(box);
    return editor.popup().isOpen() ? windowOf(editor.popup().handle()) : nullptr;
  };
  check(menuOf(b) == second, "the second's drop-down opens in the second's window");
  check(menuOf(a) == first, "and the first's in the first's");

  Label words("Gain");
  TooltipWindow hint;
  hint.setOwner(a.handle());
  check(hint.show(words, 10, 10, 80, 20) && windowOf(hint.handle()) == first, "as does a tooltip of the first's");
  hint.setOwner(nullptr);
  check(hint.show(words, 10, 10, 80, 20) && windowOf(hint.handle()) == second,
        "one that names no editor is in the newest's");

  a.popup().close();
  hint.close();
  b.close();
  check(menuOf(a) == first, "with the second closed the first's still opens");
  check(hint.show(words, 10, 10, 80, 20) && windowOf(hint.handle()) == first, "and nobody's is in what is left");
  hint.close();
  a.close();
  check(!hint.show(words, 10, 10, 80, 20), "with no editor open there is nowhere for one");
  testOnAPhone();

  pagetest::setUpWebKit();
  pagetest::testPage(false);
  pagetest::testPage(true);

  std::printf(g_failures == 0 ? "UIKIT WINDOW TEST PASSED\n" : "UIKIT WINDOW TEST FAILED\n");
  return g_failures == 0 ? 0 : 1;
}
