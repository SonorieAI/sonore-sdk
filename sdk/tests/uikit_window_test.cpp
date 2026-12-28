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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <sonore/gfx/native_editor.h>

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

CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char*, CFStringEncoding) { return nullptr; }
CFTypeRef CFAutorelease(CFTypeRef object) { return object; }
void CFRelease(CFTypeRef) {}
CFDataRef CFDataCreate(CFAllocatorRef, const UInt8*, CFIndex) { return nullptr; }

// ── The test ─────────────────────────────────────────────────────────────────

static int g_failures = 0;
static void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

static id windowOf(void* view) { return view ? viewWindow((id) view, nullptr) : nullptr; }

int main() {
  std::printf("uikit window: two editors in one process\n");
  setUpUIKit();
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

  std::printf(g_failures == 0 ? "UIKIT WINDOW TEST PASSED\n" : "UIKIT WINDOW TEST FAILED\n");
  return g_failures == 0 ? 0 : 1;
}
