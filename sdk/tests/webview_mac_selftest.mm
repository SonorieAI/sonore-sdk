// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the web view of webview_cocoa.h, run on THIS Mac.
//
// Which keys get past a page to the host's view, and what a page is served
// from its folder. The window is transparent, off the screen, never in front
// and takes no mouse; it only TELLS the page's view that it is the key window,
// without which AppKit gives a view no keys. Nothing is played: the sound is
// muted, and it is silence.
//
// Every wait is for something the page says, with a long limit: the first page
// of a busy Mac takes seconds to start.
//
// Exit code: non-zero when a check fails.
#if !defined(__APPLE__)
#error "webview_mac_selftest is for macOS"
#endif

#import <Cocoa/Cocoa.h>

#import <WebKit/WebKit.h>

#include <sonore/webview_cocoa.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace sonore;

static int failures = 0;
static std::string received; // the keys the host's view was given
static NSWindow* front = nil;

static void check(bool ok, const std::string& what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) ++failures;
}

@interface SelftestHostView : NSView
@end
@implementation SelftestHostView
- (BOOL)acceptsFirstResponder { return YES; }
- (void)keyDown:(NSEvent*)e { received += [[e charactersIgnoringModifiers] UTF8String]; }
- (void)keyUp:(NSEvent*)e { (void) e; }
@end

@interface SelftestWindow : NSWindow
@end
@implementation SelftestWindow
- (BOOL)isKeyWindow { return YES; }
- (BOOL)isMainWindow { return YES; }
- (BOOL)canBecomeKeyWindow { return YES; }
// It is transparent and off the screen, and a page no one can see is put to
// sleep by the system: on a slow machine, in the middle of a key.
- (NSWindowOcclusionState)occlusionState { return NSWindowOcclusionStateVisible; }
@end

// WebKit gives a key the page did not use back to the application, which
// hands it to the key window: the one above, as far as this one knows.
@interface SelftestApplication : NSApplication
@end
@implementation SelftestApplication
- (NSWindow*)keyWindow { return front; }
- (NSWindow*)mainWindow { return front; }
- (BOOL)isActive { return YES; }
- (void)sendEvent:(NSEvent*)e {
  if ([e type] == NSEventTypeKeyDown && ([e modifierFlags] & NSEventModifierFlagCommand)) {
    // As AppKit does: the views of the key window, and then the menu.
    if (![front performKeyEquivalent:e]) [[self mainMenu] performKeyEquivalent:e];
  } else if ([e type] == NSEventTypeKeyDown || [e type] == NSEventTypeKeyUp) [front sendEvent:e];
  else [super sendEvent:e];
}
@end

static void turn(double seconds) {
  for (NSDate* end = [NSDate dateWithTimeIntervalSinceNow:seconds]; [end timeIntervalSinceNow] > 0;)
    @autoreleasepool {
      [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                               beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    }
}
static bool until(const std::function<bool()>& done, double limit) {
  for (double t = 0; t < limit && !done(); t += 0.05) turn(0.05);
  return done();
}

/** A page in a host's view. What it says is a parameter's value. */
struct Page {
  NSWindow* window = nil;
  NSView* host = nil;
  cocoa::WebViewHost view;
  std::vector<double> said;
  std::vector<BridgeMessage> files; // those it was given

  Page(const std::string& body, const std::string& bridge, const UiAssets* folder = nullptr) {
    window = [[SelftestWindow alloc] initWithContentRect:NSMakeRect(-4000, -4000, 300, 200)
                                               styleMask:0
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
    [window setReleasedWhenClosed:NO];
    [window setAlphaValue:0];
    [window setIgnoresMouseEvents:YES];
    front = window;
    host = [[SelftestHostView alloc] initWithFrame:NSMakeRect(0, 0, 300, 200)];
    [window setContentView:host];
    [window orderBack:nil];
    view.onMessage = [this](const BridgeMessage& m) {
      if (m.kind == BridgeMessage::Kind::Set) said.push_back(m.value);
      if (m.kind == BridgeMessage::Kind::CaptureKeys) view.captureKeys = m.value >= 0.5; // as a wrapper does
      if (m.kind == BridgeMessage::Kind::ChooseFile) files.push_back(m);
    };
    if (folder) view.setAssets(folder);
    const std::string page =
        "<!doctype html><body><script>function say(x){window.webkit.messageHandlers.sonore."
        "postMessage(JSON.stringify({type:'set',index:0,value:x}))}</script>" + body;
    check(view.create((void*) host, 300, 200, page, bridge, "com.sonorie.webviewselftest"), "a page opens");
  }
  ~Page() {
    view.destroy();
    [window close];
    [host release];
    [window release];
    front = nil;
  }
};

/** What AppKit hands a view about a drag. No drag is started: it is told of
 *  one, with a pasteboard of its own. */
@interface SelftestDrag : NSObject <NSDraggingInfo> {
@public
  NSPasteboard* board;
}
@end
@implementation SelftestDrag
- (NSPasteboard*)draggingPasteboard { return board; }
- (NSPoint)draggingLocation { return NSMakePoint(100, 100); }
- (NSPoint)draggedImageLocation { return NSMakePoint(100, 100); }
- (NSDragOperation)draggingSourceOperationMask { return NSDragOperationCopy; }
- (NSInteger)draggingSequenceNumber { return 1; }
- (NSInteger)numberOfValidItemsForDrop { return 2; }
- (void)setNumberOfValidItemsForDrop:(NSInteger)n { (void) n; }
- (NSWindow*)draggingDestinationWindow { return front; }
- (id)draggingSource { return nil; }
- (NSImage*)draggedImage { return nil; }
- (void)slideDraggedImageTo:(NSPoint)p { (void) p; }
- (NSArray<NSString*>*)namesOfPromisedFilesDroppedAtDestination:(NSURL*)u { (void) u; return nil; }
- (NSDraggingFormation)draggingFormation { return NSDraggingFormationNone; }
- (void)setDraggingFormation:(NSDraggingFormation)f { (void) f; }
- (BOOL)animatesToDestination { return NO; }
- (void)setAnimatesToDestination:(BOOL)a { (void) a; }
- (NSSpringLoadingHighlight)springLoadingHighlight { return NSSpringLoadingHighlightNone; }
- (void)resetSpringLoading {}
- (void)enumerateDraggingItemsWithOptions:(NSDraggingItemEnumerationOptions)o
                                  forView:(NSView*)v
                                  classes:(NSArray<Class>*)c
                            searchOptions:(NSDictionary<NSPasteboardReadingOptionKey, id>*)s
                               usingBlock:(void (^)(NSDraggingItem*, NSInteger, BOOL*))b {
  (void) o, (void) v, (void) c, (void) s, (void) b;
}
@end

static std::string bridgeOfOne() {
  static const ParamInfo params[] = {{"gain", "Gain", "", 0.f, 1.f, 0.5f}};
  PluginDescriptor d{};
  d.id = "com.sonorie.webviewselftest";
  d.name = "Selftest";
  d.params = params;
  d.numParams = 1;
  return bridgeScript(d);
}

static void key(const char* what, const char* body, NSString* character, unsigned short code, bool toHost) {
  @autoreleasepool {
    Page page(std::string(body) +
                  "<script>addEventListener('keydown',function(){say(1)},true);"
                  "addEventListener('load',function(){setTimeout(function(){say(9)},500)})</script>",
              bridgeOfOne());
    if (!until([&] { return !page.said.empty(); }, 60)) return check(false, std::string(what) + ": the page started");
    [page.window makeFirstResponder:[[page.host subviews] objectAtIndex:0]];
    received.clear();
    page.said.clear();
    for (const NSEventType type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
      [NSApp sendEvent:[NSEvent keyEventWithType:type
                                             location:NSZeroPoint
                                        modifierFlags:0
                                            timestamp:[[NSProcessInfo processInfo] systemUptime]
                                         windowNumber:[page.window windowNumber]
                                              context:nil
                                           characters:character
                          charactersIgnoringModifiers:character
                                            isARepeat:NO
                                              keyCode:code]];
      if (type == NSEventTypeKeyDown) until([&] { return !page.said.empty(); }, 20);
    }
    const bool saw = !page.said.empty();
    if (toHost) until([] { return !received.empty(); }, 10);
    else turn(1.0);
    check(saw && received == (toHost ? [character UTF8String] : ""), what);
  }
}

static void keys() {
  std::printf("keys the page is given, and the host after it\n");
  key("the spacebar, which no one used, goes on to the host", "<p>hi", @" ", 49, true);
  key("and a letter", "<p>hi", @"k", 40, true);
  key("and an arrow", "<p>hi", @"\uF703", 124, true);
  key("and Escape", "<p>hi", @"\x1b", 53, true);
  key("a key the page used does not",
      "<script>addEventListener('keydown',function(e){e.preventDefault()})</script>", @" ", 49, false);
  const char* field = "<input id=a><script>a.focus()</script>";
  key("nor a space typed in a text field", field, @" ", 49, false);
  key("nor Delete in an empty one", field, @"\uF728", 117, false);
  key("nor an arrow there", field, @"\uF703", 124, false);
  key("nor Escape", field, @"\x1b", 53, false);
  const char* asked = "<script>addEventListener('load',function(){sonore.captureKeys(true)})</script>";
  key("nor a letter when the page asked for the keyboard", asked, @"k", 40, false);
  key("nor an arrow", asked, @"\uF703", 124, false);
}

// ── Command and a key ──

static std::string took; // who, and what
@interface SelftestDaw : NSObject
- (void)menu:(NSMenuItem*)item;
@end
@implementation SelftestDaw
- (void)menu:(NSMenuItem*)item { took += "the host's " + std::string([[item title] UTF8String]); }
@end
// In the place of WKWebView's own, for as long as this runs: the clipboard is
// the user's, and nothing here reads it or writes to it.
static void instead(id, SEL selector, id) { took += std::string("the page's ") + sel_getName(selector); }

static void command(const char* what, const char* body, NSString* character, unsigned short code,
                    const std::string& wanted, NSEventModifierFlags also = 0) {
  @autoreleasepool {
    Page page(std::string(body) +
                  "<script>addEventListener('keydown',function(){say(1)},true);"
                  "addEventListener('load',function(){setTimeout(function(){say(9)},500)})</script>",
              bridgeOfOne());
    until([&] { return !page.said.empty(); }, 60);
    [page.window makeFirstResponder:[[page.host subviews] objectAtIndex:0]];
    page.said.clear();
    took.clear();
    [NSApp sendEvent:[NSEvent keyEventWithType:NSEventTypeKeyDown
                                           location:NSZeroPoint
                                      modifierFlags:NSEventModifierFlagCommand | also
                                          timestamp:[[NSProcessInfo processInfo] systemUptime]
                                       windowNumber:[page.window windowNumber]
                                            context:nil
                                         characters:character
                        charactersIgnoringModifiers:character
                                          isARepeat:NO
                                            keyCode:code]];
    until([&] { return !page.said.empty(); }, 20);
    if (wanted.empty()) turn(1.0);
    else until([] { return !took.empty(); }, 10);
    check(!page.said.empty() && took == wanted, std::string(what) + (took.empty() ? "" : " (" + took + ")"));
  }
}

static void commands() {
  std::printf("Command and a key, in a host whose Edit menu is its own\n");
  IMP kept[4];
  const SEL edits[4] = {@selector(copy:), @selector(cut:), @selector(paste:), @selector(selectAll:)};
  for (int i = 0; i < 4; ++i) kept[i] = class_replaceMethod([WKWebView class], edits[i], (IMP) instead, "v@:@");
  SelftestDaw* daw = [[SelftestDaw alloc] init];
  NSMenu* bar = [[NSMenu alloc] init];
  NSMenuItem* top = [[NSMenuItem alloc] init];
  NSMenu* edit = [[NSMenu alloc] initWithTitle:@"Edit"];
  for (NSString* item in @[ @"Copy c", @"Cut x", @"Paste v", @"All a", @"Undo z", @"Save s" ]) {
    NSArray* parts = [item componentsSeparatedByString:@" "];
    [[edit addItemWithTitle:parts[0] action:@selector(menu:) keyEquivalent:parts[1]] setTarget:daw];
  }
  [bar addItem:top];
  [top setSubmenu:edit];
  [NSApp setMainMenu:bar];
  const char* field = "<input id=a value=hello><script>a.focus()</script>";
  command("typing in a field, Command-C is the field's", field, @"c", 8, "the page's copy:");
  command("and X", field, @"x", 7, "the page's cut:");
  command("and V", field, @"v", 9, "the page's paste:");
  command("and A", field, @"a", 0, "the page's selectAll:");
  command("Undo with nothing typed is nobody's", field, @"z", 6, "");
  command("Save is the host's", field, @"s", 1, "the host's Save");
  command("with no field, Paste is the host's", "<p>hi", @"v", 9, "the host's Paste");
  command("a page that takes the key keeps it",
          "<input id=a><script>a.focus();addEventListener('keydown',function(e){e.preventDefault()})</script>", @"v", 9,
          "");

  // Something typed, undone and done again, all in the page.
  @autoreleasepool {
    Page page("<input id=a><script>a.focus();a.oninput=function(){say(a.value.length+100)};"
              "addEventListener('load',function(){setTimeout(function(){say(9)},500)})</script>",
              bridgeOfOne());
    until([&] { return !page.said.empty(); }, 60);
    [page.window makeFirstResponder:[[page.host subviews] objectAtIndex:0]];
    page.said.clear();
    took.clear();
    auto press = [&](NSString* c, unsigned short code, NSEventModifierFlags flags) {
      const size_t had = page.said.size();
      for (const NSEventType type : {NSEventTypeKeyDown, NSEventTypeKeyUp})
        [NSApp sendEvent:[NSEvent keyEventWithType:type
                                               location:NSZeroPoint
                                          modifierFlags:flags
                                              timestamp:[[NSProcessInfo processInfo] systemUptime]
                                           windowNumber:[page.window windowNumber]
                                                context:nil
                                             characters:c
                            charactersIgnoringModifiers:c
                                              isARepeat:NO
                                                keyCode:code]];
      until([&] { return page.said.size() > had; }, 20);
      return page.said.size() > had ? page.said.back() : -1.0;
    };
    check(press(@"k", 40, 0) == 101, "a letter is typed");
    check(![[page.window undoManager] canUndo], "which is not in the undo list of the host's window");
    check(press(@"z", 6, NSEventModifierFlagCommand) == 100, "Command-Z takes it back");
    check(press(@"Z", 6, NSEventModifierFlagCommand | NSEventModifierFlagShift) == 101, "and with Shift, puts it there");
    check(took.empty(), "and the host is asked to undo nothing");
  }
  [NSApp setMainMenu:nil];
  for (int i = 0; i < 4; ++i) class_replaceMethod([WKWebView class], edits[i], kept[i], "v@:@");
  [edit release], [top release], [bar release], [daw release];
}

static void sight() {
  std::printf("a page in a window that says it can be seen\n");
  @autoreleasepool {
    Page page("<script>say(document.visibilityState==='visible'?1:0)</script>", bridgeOfOne());
    until([&] { return !page.said.empty(); }, 60);
    check(!page.said.empty() && page.said[0] == 1, "the page takes itself for visible, and is not put to sleep");
  }
}

static void folder() {
  std::printf("a page's folder\n");
  const uint32_t seconds = 20, bytes = 8000 * seconds;
  std::vector<unsigned char> wav(44 + bytes, 128); // 8 bits: 128 is silence
  auto put = [&](size_t at, uint32_t v, int n) {
    for (int i = 0; i < n; ++i) wav[at + (size_t) i] = (unsigned char) (v >> (8 * i));
  };
  std::memcpy(&wav[0], "RIFF", 4), put(4, 36 + bytes, 4), std::memcpy(&wav[8], "WAVEfmt ", 8);
  put(16, 16, 4), put(20, 1, 2), put(22, 1, 2), put(24, 8000, 4), put(28, 8000, 4), put(32, 1, 2), put(34, 8, 2);
  std::memcpy(&wav[36], "data", 4), put(40, bytes, 4);
  static const unsigned char module[] = "export const x = 42;";
  const UiAsset items[] = {{"lib/m.js", module, sizeof(module) - 1}, {"t.wav", wav.data(), wav.size()}};
  const UiAssets files = {items, 2, nullptr};

  auto says = [&](const char* what, double wanted, const std::string& script) {
    @autoreleasepool {
      Page page(script, bridgeOfOne(), &files);
      until([&] { return !page.said.empty(); }, 60);
      const double said = page.said.empty() ? -1000.0 : page.said[0];
      check(std::fabs(said - wanted) < 0.01, std::string(what) + " (" + std::to_string(said) + ")");
    }
  };
  says("a module is imported by its relative address", 42,
       "<script type=module>import {x} from './lib/m.js';say(x)</script>");
  says("a file it does not hold is a 404", 404,
       "<script>fetch('none.js').then(function(r){say(r.status)})</script>");
  says("a part of a file is served when a part is asked for", 206.01,
       "<script>fetch('t.wav',{headers:{Range:'bytes=10-19'}}).then(function(r){return r.arrayBuffer().then("
       "function(b){say(r.status+b.byteLength/1000)})})</script>");
  // No a.load() after a.src: WebKit then forgets the sound one time in six,
  // wherever it comes from, before it asks anyone for it.
  const std::string sound = "<script>var a=new Audio();a.muted=true;a.preload='auto';"
                            "a.onerror=function(){say(-a.error.code)};a.onloadedmetadata=function(){";
  says("a sound loads", seconds, sound + "say(a.duration)};a.src='t.wav'</script>");
  // WebKit now and then ends a jump made this early at 0, a sound from any web
  // server too (3 in 120, macOS 15), and makes the next one. So it is asked again.
  says("and can be sought in", 15,
       sound + "var left=3;a.onseeked=function(){if(a.currentTime<1&&left--)setTimeout(function(){"
               "a.currentTime=15},200);else say(a.currentTime)};a.currentTime=15};a.src='t.wav'</script>");
}

/** The pasteboard spells an accent as a character of its own. It is the same
 *  file by either name. */
static std::string composed(const std::string& path) {
  return [[[NSString stringWithUTF8String:path.c_str()] precomposedStringWithCanonicalMapping] UTF8String];
}

static void drops() {
  std::printf("files dropped on a page\n");
  @autoreleasepool {
    NSMutableArray* urls = [NSMutableArray array];
    std::string paths[2];
    for (int i = 0; i < 2; ++i) {
      NSString* path = [NSTemporaryDirectory()
          stringByAppendingPathComponent:[NSString stringWithFormat:@"sonore caf\u00e9 %d.wav", i + 1]];
      [[NSData data] writeToFile:path atomically:NO];
      [urls addObject:[NSURL fileURLWithPath:path]];
      paths[i] = [path UTF8String];
    }
    SelftestDrag* drag = [[SelftestDrag alloc] init];
    drag->board = [NSPasteboard pasteboardWithUniqueName];
    [drag->board clearContents];
    [drag->board writeObjects:urls];
    {
      Page page("<script>addEventListener('dragover',function(e){e.preventDefault()});"
                "addEventListener('drop',function(e){say(sonore.loadDropped(e,['kick','snare','hat']));"
                "sonore.loadDropped({preventDefault:function(){},dataTransfer:{files:[1]}},'again')});"
                "addEventListener('load',function(){setTimeout(function(){say(9)},500)})</script>",
                bridgeOfOne());
      until([&] { return !page.said.empty(); }, 60);
      page.said.clear();
      NSView* web = [[page.host subviews] objectAtIndex:0];
      [web draggingEntered:(id) drag];
      turn(0.5);
      [web draggingUpdated:(id) drag];
      turn(0.5);
      [web performDragOperation:(id) drag];
      until([&] { return !page.said.empty(); }, 20);
      turn(0.5);
      check(!page.said.empty() && page.said[0] == 2, "two files dropped for three purposes are two files");
      check(page.files.size() == 2 && page.files[0].purpose == "kick" && composed(page.files[0].path) == paths[0] &&
                page.files[1].purpose == "snare" && composed(page.files[1].path) == paths[1],
            "each reaches the plugin with its path, once");
    }
    [drag->board releaseGlobally];
    [drag release];
    for (NSURL* url in urls) [[NSFileManager defaultManager] removeItemAtURL:url error:nil];
  }
}

/** A sheet on the page's window, which is off the screen, and made transparent
 *  like it at once. */
static NSWindow* sheetOf(Page& page) {
  until([&] { return [page.window attachedSheet] != nil; }, 60);
  NSWindow* sheet = [page.window attachedSheet];
  [sheet setAlphaValue:0];
  return sheet;
}

static void questions() {
  std::printf("what a page asks\n");
  const char* asks = "<script>addEventListener('load',function(){setTimeout(function(){"
                     "say(confirm('Delete the preset?')?1:0)},200)})</script>";
  for (const bool ok : {true, false})
    @autoreleasepool {
      Page page(asks, bridgeOfOne());
      NSWindow* sheet = sheetOf(page);
      check(sheet != nil && page.said.empty(), "confirm() is a sheet over the window, and the page waits");
      if (sheet) [page.window endSheet:sheet returnCode:ok ? NSAlertFirstButtonReturn : NSAlertSecondButtonReturn];
      until([&] { return !page.said.empty(); }, 20);
      check(!page.said.empty() && page.said[0] == (ok ? 1 : 0), ok ? "OK is yes" : "Cancel is no");
    }
  @autoreleasepool {
    Page page("<script>addEventListener('load',function(){setTimeout(function(){"
              "say(confirm('One?')&&confirm('Two?')?1:0)},200)})</script>",
              bridgeOfOne());
    for (int i = 0; i < 2; ++i)
      if (NSWindow* sheet = sheetOf(page)) {
        [page.window endSheet:sheet returnCode:NSAlertFirstButtonReturn];
        until([&] { return [page.window attachedSheet] != sheet; }, 20);
      }
    until([&] { return !page.said.empty(); }, 20);
    check(!page.said.empty() && page.said[0] == 1, "two asked one after the other are both asked");
  }
  @autoreleasepool {
    Page page(asks, bridgeOfOne());
    const bool up = sheetOf(page) != nil;
    page.view.destroy(); // WebKit throws if the page is not answered
    check(up && until([&] { return [page.window attachedSheet] == nil; }, 10), "the editor closed, the sheet goes too");
  }
}

extern "C" id objc_storeWeak(id* where, id what);
extern "C" id objc_loadWeakRetained(id* where);

/** What a page is made of goes with it: every editor opened used to leave the
 *  controller, the handler and the page's script behind. `byItself` is a page
 *  with a Close button, closed from inside its own message. */
static void gone(bool byItself) {
  id controller = nil;
  @autoreleasepool {
    Page page("<script>addEventListener('load',function(){say(1)})</script>", bridgeOfOne());
    WKWebView* web = [[page.host subviews] objectAtIndex:0];
    objc_storeWeak(&controller, [[web configuration] userContentController]);
    const bool there = objc_loadWeakRetained(&controller) != nil;
    if (there) [controller release];
    if (byItself) page.view.onMessage = [&page](const BridgeMessage& m) {
      if (m.kind != BridgeMessage::Kind::Set) return;
      page.said.push_back(m.value);
      page.view.destroy();
    };
    check(there && until([&] { return !page.said.empty(); }, 60), "it has said something");
  }
  const bool went = until([&] {
    id still = objc_loadWeakRetained(&controller);
    [still release];
    return still == nil;
  }, 20);
  check(went, byItself ? "closed by itself, it leaves nothing" : "closed, it leaves nothing");
  objc_storeWeak(&controller, nil);
}

int main() {
  @autoreleasepool {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    [SelftestApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    sight();
    keys();
    commands();
    folder();
    drops();
    questions();
    gone(false);
    gone(true);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
  }
}
