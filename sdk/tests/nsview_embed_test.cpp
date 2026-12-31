// SPDX-License-Identifier: Apache-2.0
// NSViewComponent against AppKit: somebody else's view at a component's place.
// The Mac's part of what xembed_test and app_windows_test check elsewhere.
//
// No window here is ever shown: a view is where it is in its window whether or
// not the window is on the screen.
#include <sonore/gfx/document_window.h>
#include <sonore/gfx/native_embed.h>
#include <sonore/gfx/window_cocoa.h>

#include <cmath>
#include <cstdio>
#include <memory>

using namespace sonore::gfx;

using Box = sonore::gfx::Rect; // the system has a Rect and a Point too

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static SEL sel(const char* name) { return sel_registerName(name); }

static id make(const char* cls, double x, double y, double w, double h) {
  id made = cocoa::msg<id>((id) objc_getClass(cls), sel("alloc"));
  using Init = id (*)(id, SEL, cocoa::CGRect2);
  return reinterpret_cast<Init>(objc_msgSend)(made, sel("initWithFrame:"), cocoa::CGRect2{{x, y}, {w, h}});
}
static id superview(id v) { return cocoa::msg<id>(v, sel("superview")); }
static bool hidden(id v) { return cocoa::msg<BOOL>(v, sel("isHidden")) != NO; }
static unsigned long retains(id v) { return cocoa::msg<unsigned long>(v, sel("retainCount")); }
static cocoa::CGRect2 frame(id v) { return cocoa::msgRect<cocoa::CGRect2>(v, sel("frame")); }
static bool at(id v, double x, double y, double w, double h) {
  const cocoa::CGRect2 f = frame(v);
  const bool ok = std::fabs(f.origin.x - x) < 0.51 && std::fabs(f.origin.y - y) < 0.51 &&
                  std::fabs(f.size.width - w) < 0.51 && std::fabs(f.size.height - h) < 0.51;
  if (!ok) std::printf("       it is at %g, %g, %g x %g\n", f.origin.x, f.origin.y, f.size.width, f.size.height);
  return ok;
}

struct Host {
  DocumentWindow window{"NSView host", Colour(0, 0, 0), DocumentWindow::allButtons};
  Component content;
  Host() {
    window.setContentNonOwned(&content, false);
    window.setWindowBounds(Box(50.0f, 50.0f, 400.0f, 300.0f));
  }
  id peer() { return (id) window.getContentHandle(); }
};

/** Command and a key, as AppKit offers it down a window: a view inside an
 *  editor hears it as it would in any other window. */
static int g_offered = 0;
static BOOL offered(id, SEL, id) {
  ++g_offered;
  return YES;
}
static void testShortcut() {
  std::printf("-- the shortcuts of a view in an editor --\n");
  Class wants = objc_allocateClassPair(objc_getClass("NSView"), "SonoreTestWantsKeys", 0);
  class_addMethod(wants, sel("performKeyEquivalent:"), (IMP) offered, "c@:@");
  objc_registerClassPair(wants);
  using Init = id (*)(id, SEL, cocoa::CGRect2, unsigned long, unsigned long, BOOL);
  id window = reinterpret_cast<Init>(objc_msgSend)(
      cocoa::msg<id>((id) objc_getClass("NSWindow"), sel("alloc")),
      sel("initWithContentRect:styleMask:backing:defer:"), cocoa::CGRect2{{100.0, 100.0}, {300.0, 200.0}}, 1ul, 2ul,
      NO);
  cocoa::msg<void>(window, sel("setReleasedWhenClosed:"), (BOOL) NO);
  struct Page : Component {
    int keys = 0;
    bool uses = false;
    Page() { setWantsKeyboardFocus(true); }
    bool keyPressed(const KeyPress&) override {
      ++keys;
      return uses;
    }
  } page;
  NSViewComponent inside;
  page.addChild(&inside);
  inside.setBounds(Box(10.0f, 10.0f, 80.0f, 30.0f));
  NativeWindowCocoa editor;
  editor.open(cocoa::msg<id>(window, sel("contentView")), page, 300, 200);
  inside.setParentView(editor.handle());
  id view = make("SonoreTestWantsKeys", 0, 0, 80, 30);
  inside.setView((void*) view);
  const auto press = [&] {
    using Make = id (*)(id, SEL, unsigned long, cocoa::CGPoint2, unsigned long, double, long, id, id, id, BOOL,
                        unsigned short);
    id k = nsax::string("k");
    id event = reinterpret_cast<Make>(objc_msgSend)(
        (id) objc_getClass("NSEvent"),
        sel("keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:"
            "charactersIgnoringModifiers:isARepeat:keyCode:"),
        10ul, cocoa::CGPoint2{0.0, 0.0}, 1ul << 20, 0.0, cocoa::msg<long>(window, sel("windowNumber")), nullptr, k, k,
        NO, 40);
    g_offered = page.keys = 0;
    return cocoa::msg<BOOL>(window, sel("performKeyEquivalent:"), event) != NO;
  };
  cocoa::msg<BOOL>(window, sel("makeFirstResponder:"), view);
  check(press() && g_offered == 1, "with the keyboard in it, Command-K is offered to it");
  cocoa::msg<BOOL>(window, sel("makeFirstResponder:"), (id) editor.handle());
  editor.router()->setFocus(&page);
  check(press() && g_offered == 1 && page.keys == 1, "and in an editor that has no use for it");
  page.uses = true;
  check(press() && g_offered == 0 && page.keys == 1, "one the editor uses is the editor's");
  // The editor closes with the view still in it, and its own view may outlive
  // the closing.
  id editorView = (id) editor.handle();
  cocoa::msg<id>(editorView, sel("retain"));
  editor.close();
  check(superview(view) == nullptr, "an editor that closes lets the view in it out");
  cocoa::msg<void>(editorView, sel("release"));
  inside.setView(nullptr);
  cocoa::msg<void>(view, sel("release"));
  page.removeChild(&inside);
  cocoa::msg<void>(window, sel("release"));
}

int main() {
  id pool = cocoa::msg<id>(cocoa::msg<id>((id) objc_getClass("NSAutoreleasePool"), sel("alloc")), sel("init"));
  cocoa::msg<id>((id) objc_getClass("NSApplication"), sel("sharedApplication"));
  std::printf("-- NSViewComponent --\n");
  id view = make("NSView", 0, 0, 70, 40);
  const unsigned long before = retains(view);
  {
    Host first, second;
    if (!first.peer() || !second.peer()) {
      std::printf("---- SKIPPED: no window server ----\n");
      return 0;
    }
    Component panel;
    first.content.addChild(&panel);
    panel.setBounds(Box(20.0f, 30.0f, 300.0f, 200.0f));
    NSViewComponent c;
    panel.addChild(&c);
    c.setView((void*) view);
    c.resizeToFitView();
    check(c.bounds().w == 70.0f && c.bounds().h == 40.0f, "resizeToFitView() takes the view's size");
    c.setBounds(Box(10.0f, 10.0f, 120.0f, 60.0f));
    const auto o = c.localToRoot(sonore::gfx::Point(0.0f, 0.0f));
    check(superview(view) == first.peer(), "the view goes into the window's own view");
    check(at(view, o.x, o.y, 120, 60) && !hidden(view), "at the component's place and size, and shows");
    c.setBounds(Box(40.0f, 50.0f, 90.0f, 30.0f));
    check(at(view, o.x + 30, o.y + 40, 90, 30), "and follows it");
    panel.setVisible(false);
    detail::embed::Embedded::syncTree(*c.root());
    check(hidden(view), "hidden with an ancestor");
    panel.setVisible(true);
    detail::embed::Embedded::syncTree(*c.root());
    check(!hidden(view), "and shown with it");

    first.content.removeChild(&panel);
    second.content.addChild(&panel);
    detail::embed::Embedded::syncTree(*c.root());
    check(superview(view) == second.peer() && !hidden(view), "taken along to another window");

    {
      auto third = std::make_unique<Host>();
      second.content.removeChild(&panel);
      third->content.addChild(&panel);
      detail::embed::Embedded::syncTree(*c.root());
      check(superview(view) == third->peer(), "and to a third");
      third->content.removeChild(&panel);
    }
    check(superview(view) == nullptr, "out of a window that closes");
    first.content.addChild(&panel);
    detail::embed::Embedded::syncTree(*c.root());
    check(superview(view) == first.peer(), "and into the next one");

    // A parent by hand: a plugin editor's view, which may count from the
    // bottom, as a plain NSView does, or from the top.
    first.content.removeChild(&panel);
    id plain = make("NSView", 0, 0, 500, 400);
    c.setParentView((void*) plain);
    const auto p = c.localToRoot(sonore::gfx::Point(0.0f, 0.0f));
    check(superview(view) == plain, "setParentView() puts it into that view");
    check(at(view, p.x, 400 - p.y - 30, 90, 30), "at its place from the TOP of a view that counts from the bottom");
    using SetSize = void (*)(id, SEL, cocoa::CGSize2);
    cocoa::msg<void>(plain, sel("setAutoresizesSubviews:"), (BOOL) NO);
    reinterpret_cast<SetSize>(objc_msgSend)(plain, sel("setFrameSize:"), cocoa::CGSize2{500, 450});
    c.updateBounds();
    check(at(view, p.x, 450 - p.y - 30, 90, 30), "still so after that view changed its height");
    c.setParentView(nullptr);
    check(hidden(view), "without a parent or a window it does not show");
    cocoa::msg<void>(plain, sel("release"));
  }
  testShortcut();
  cocoa::msg<void>(pool, sel("drain"));
  check(superview(view) == nullptr, "a destroyed NSViewComponent takes the view out");
  check(retains(view) == before, "and lets go of it");
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
