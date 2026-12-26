// SPDX-License-Identifier: Apache-2.0
// An AAX's editor in the window Pro Tools gives it: opened, edited, resized,
// moved to a screen of another scale, closed and opened again. Built twice,
// for the native editor and for the page. The window is real and is never put
// on the screen. See aax_test.cpp for the rest of the format.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/gfx/plugin_editor.h>

#include <memory>

/** The host's half of the native editor, as the plugin's own face has it. */
static sonore::gfx::EditorHost g_face;
static int g_faces = 0;
static int g_downs = 0, g_ups = 0, g_menus = 0;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
#if !defined(SONORE_TEST_PAGE)
  /** A control over all of the editor, for "tone". */
  struct Knob : sonore::gfx::Widget {
    Knob() { setParameterIndex(1); }
    void mouseDown(const sonore::gfx::MouseEvent&) override { ++g_downs; }
    void mouseUp(const sonore::gfx::MouseEvent&) override { ++g_ups; }
    void contextMenu(const sonore::gfx::MouseEvent& e) override {
      ++g_menus;
      g_face.showContextMenu(1, (int) e.rootPosition.x, (int) e.rootPosition.y);
    }
  };
  struct Face : sonore::gfx::AudioProcessorEditor {
    Face() {
      ++g_faces;
      addChild(&knob);
    }
    ~Face() override { --g_faces; }
    void resized() override { knob.setBounds(localBounds()); }
    Knob knob;
  };
  std::unique_ptr<sonore::gfx::AudioProcessorEditor> createEditor(const sonore::gfx::EditorHost& host) {
    g_face = host;
    return std::make_unique<Face>();
  }
#endif
};

#define SONORE_NUM_PARAMS 2
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "", 0.0f, 1.0f, 1.0f, 0}, {"tone", "Tone", "", 0.0f, 1.0f, 0.5f, 0}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.aaxwindow";
  d.name = "AAX Window Test";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
#if defined(SONORE_TEST_PAGE)
  d.editor = sonore::EditorKind::Web;
#else
  d.editor = sonore::EditorKind::Native;
#endif
  d.editorLimits.minWidth = 300;
  d.editorLimits.minHeight = 200;
  d.editorLimits.maxWidth = 900;
  d.editorLimits.maxHeight = 700;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#if defined(SONORE_TEST_PAGE)
static const char kPage[] = R"HTML(<!doctype html><html><body><script>
addEventListener('sonore:ready', function () {
  sonore.set(0, 0.25);
  sonore.contextMenu(1, 5, 5);
});
</script></body></html>)HTML";
#define SONORE_UI_HTML kPage
#endif

#include <sonore/clap_wrapper.h>
#include <sonore/aax_wrapper.h>

#include "aax_host.h"

#include <AAX_IACFViewContainer.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

using namespace aaxhost;

namespace {
#if defined(_WIN32)
using View = HWND;
View makeView() {
  return CreateWindowExW(0, L"STATIC", L"sonore aax", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 400, 300, nullptr, nullptr,
                         GetModuleHandleW(nullptr), nullptr);
}
void dropView(View v) { DestroyWindow(v); }
View editorIn(View v) { return GetWindow(v, GW_CHILD); }
/** Down and up of a button at a point of the editor. */
void click(View editor, bool right, bool) {
  const LPARAM at = MAKELPARAM(60, 60);
  SendMessageW(editor, right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN, right ? MK_RBUTTON : MK_LBUTTON, at);
  SendMessageW(editor, right ? WM_RBUTTONUP : WM_LBUTTONUP, 0, at);
}
void sizeOf(View v, int* w, int* h) {
  RECT r{};
  GetWindowRect(v, &r);
  *w = r.right - r.left;
  *h = r.bottom - r.top;
}
void turn() {
  MSG m;
  while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  Sleep(5);
}
#else
using View = id;
template <typename R, typename... A>
R msg(id to, const char* what, A... args) {
  return reinterpret_cast<R (*)(id, SEL, A...)>(objc_msgSend)(to, sel_registerName(what), args...);
}
View makeView() {
  msg<id>((id) objc_getClass("NSApplication"), "sharedApplication");
  return msg<id>(msg<id>((id) objc_getClass("NSView"), "alloc"), "init");
}
void dropView(View v) { msg<void>(v, "release"); }
View editorIn(View v) { return msg<id>(msg<id>(v, "subviews"), "lastObject"); }
void click(View editor, bool right, bool control) {
  struct At { double x, y; };
  const auto event = [&](unsigned long type) {
    using Make = id (*)(id, SEL, unsigned long, At, unsigned long, double, long, id, long, long, float);
    return reinterpret_cast<Make>(objc_msgSend)(
        (id) objc_getClass("NSEvent"),
        sel_registerName("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:"
                         "clickCount:pressure:"),
        type, At{60.0, 60.0}, control ? 1ul << 18 : 0ul, 0.0, 0l, nullptr, 0l, 1l, 1.0f);
  };
  msg<void, id>(editor, right ? "rightMouseDown:" : "mouseDown:", event(right ? 3ul : 1ul));
  if (!right) msg<void, id>(editor, "mouseUp:", event(2ul));
}
void sizeOf(View v, int* w, int* h) {
  const auto f = sonore::gfx::cocoa::msgRect<sonore::gfx::cocoa::CGRect2>(v, sel_registerName("frame"));
  *w = (int) f.size.width;
  *h = (int) f.size.height;
}
void turn() { CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false); }
#endif

/** Pro Tools' half of a plugin window. */
#if defined(AAX_SDK_2p10p0_REVISION)
using ContainerBase = AAX_IACFViewContainer_V4;
#else
using ContainerBase = AAX_IACFViewContainer_V3;
#endif
class Container : public ContainerBase {
public:
  explicit Container(View v) : view(v) {}
  AAXHOST_COUNTED
  ACFMETHOD(QueryInterface)(const acfIID& iid, void** out) ACF_OVERRIDE {
    *out = nullptr;
    if (same(iid, IID_IAAXViewContainerV1)) *out = static_cast<AAX_IACFViewContainer*>(this);
#if defined(AAX_SDK_2p10p0_REVISION)
    else if (same(iid, IID_IAAXViewContainerV4)) *out = static_cast<AAX_IACFViewContainer_V4*>(this);
#endif
    return *out ? ACF_OK : ACF_E_NOINTERFACE;
  }
  View view;
  int asked = 0, width = 0, height = 0;
  bool refuses = false;
  float scale = 1.0f;
  uint32_t keys = 0;
  std::vector<std::pair<std::string, uint32_t>> clicks;
  /** Its automation menu's three keys and the left button; nothing else. */
  static constexpr uint32_t kMenuKeys = AAX_eModifiers_Control | AAX_eModifiers_Option | AAX_eModifiers_Command;

  int32_t GetType() override {
#if defined(_WIN32)
    return AAX_eViewContainer_Type_HWND;
#else
    return AAX_eViewContainer_Type_NSView;
#endif
  }
  void* GetPtr() override { return (void*) view; }
  AAX_Result GetModifiers(uint32_t* m) override { *m = keys; return AAX_SUCCESS; }
  AAX_Result SetViewSize(AAX_Point& size) override {
    if (refuses) return AAX_ERROR_UNIMPLEMENTED;
    ++asked;
    width = (int) size.horz;
    height = (int) size.vert;
    return AAX_SUCCESS;
  }
  AAX_Result HandleParameterMouseDown(AAX_CParamID id, uint32_t m) override { clicks.push_back({id, m}); return m == kMenuKeys ? AAX_SUCCESS : AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleParameterMouseDrag(AAX_CParamID, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleParameterMouseUp(AAX_CParamID, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleMultipleParametersMouseDown(const AAX_CParamID*, uint32_t, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleMultipleParametersMouseDrag(const AAX_CParamID*, uint32_t, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleMultipleParametersMouseUp(const AAX_CParamID*, uint32_t, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleParameterMouseEnter(AAX_CParamID, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result HandleParameterMouseExit(AAX_CParamID, uint32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
#if defined(AAX_SDK_2p10p0_REVISION)
  AAX_Result GetScalingFactor(float* s) const override { *s = scale; return AAX_SUCCESS; }
#endif
};

/** What a plugin's window is given at start: the way to its data model. */
class WindowController : public Controller {
public:
  sonore::aax::Effect* effect = nullptr;
  ACFMETHOD(QueryInterface)(const acfIID& iid, void** out) ACF_OVERRIDE {
    if (same(iid, IID_IAAXEffectParametersV1)) return effect->QueryInterface(iid, out);
    return Controller::QueryInterface(iid, out);
  }
};

bool isSize(View v, int w, int h) {
  int gotW = 0, gotH = 0;
  if (v) sizeOf(v, &gotW, &gotH);
  if (gotW != w || gotH != h) std::printf("  ---- %d x %d, wanted %d x %d\n", gotW, gotH, w, h);
  return gotW == w && gotH == h;
}
template <typename F>
bool within(int ms, F&& done) {
  for (int i = 0; i < ms / 5 && !done(); ++i) turn();
  return done();
}
} // namespace

int main() {
#if defined(_WIN32)
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
  const int W = SONORE_UI_WIDTH, H = SONORE_UI_HEIGHT;
  WindowController controller;
  auto* effect = static_cast<sonore::aax::Effect*>(sonore::aax::Effect::create());
  effect->AddRef();
  controller.effect = effect;
  effect->Initialize(&controller);
  auto* gui = static_cast<sonore::aax::Gui*>(sonore::aax::Gui::create());
  gui->AddRef();
  check(gui->Initialize(&controller) == AAX_SUCCESS, "the window's object starts");
  AAX_Point size;
  gui->GetViewSize(&size);
  check(size.horz == (float) W && size.vert == (float) H, "and says how big it wants to be");

  View view = makeView();
  Container container(view);
  check(gui->SetViewContainer(&container) == AAX_SUCCESS && editorIn(view) != nullptr, "the editor opens in the host's window");
  check(isSize(editorIn(view), W, H), "at that size");

#if defined(SONORE_TEST_PAGE)
  const bool told = within(20000, [] { return !g_automation.waiting.empty(); });
  check(told && g_automation.waiting[0].id == "p0" && near2(g_automation.waiting[0].value, 0.25), "an edit on the page is told to the host");
  check(within(2000, [&] { return !container.clicks.empty(); }) && container.clicks[0].first == "p1" &&
            container.clicks[0].second == (uint32_t) AAX_eModifiers_SecondaryButton,
        "and a right click on a control");
  container.keys = Container::kMenuKeys;
  container.clicks.clear();
  effect->shared.webview.eval("sonore.begin(1);sonore.set(1,0.9);");
  check(within(2000, [&] { return !container.clicks.empty(); }) && container.clicks[0].first == "p1" &&
            container.clicks[0].second == Container::kMenuKeys,
        "a press with the keys of the host's menu goes to the host");
  within(300, [] { return false; });
  check(effect->shared.params[1] == 0.5f, "which takes it: the page's drag moves nothing");
  container.keys = 0;
  effect->shared.webview.eval("if(Math.abs(sonore.get(1)-0.5)<1e-3){sonore.end(1);sonore.begin(1);sonore.set(1,0.75);sonore.end(1);}");
  check(within(2000, [&] { return effect->shared.params[1] == 0.75f; }), "its control is put back, and the next drag is its own");
#else
  g_face.setParameter(0, 0.25f);
  check(effect->shared.params[0] == 0.25f && g_automation.waiting.size() == 1 && near2(g_automation.waiting[0].value, 0.25),
        "an edit is told to the host");
  container.keys = AAX_eModifiers_Control;
  g_face.showContextMenu(1, 5, 5);
  check(container.clicks.size() == 1 && container.clicks[0].first == "p1" &&
            container.clicks[0].second == (uint32_t) (AAX_eModifiers_Control | AAX_eModifiers_SecondaryButton),
        "and a right click on a control, with the keys held");

  std::printf("presses on a control\n");
  container.clicks.clear();
  container.keys = 0;
  click(editorIn(view), false, false);
  check(g_downs == 1 && g_ups == 1 && container.clicks.empty(), "a plain one is the control's, and the host is not asked");
  container.keys = AAX_eModifiers_Command;
  click(editorIn(view), false, false);
  check(g_downs == 2 && container.clicks.size() == 1 && container.clicks[0].second == (uint32_t) AAX_eModifiers_Command,
        "with a key held the host is asked first, and leaves it to the control");
  container.keys = Container::kMenuKeys;
#if defined(__APPLE__)
  const bool control = true;
#else
  const bool control = false;
#endif
  click(editorIn(view), false, control);
  check(container.clicks.size() == 2 && container.clicks[1].first == "p1" && container.clicks[1].second == Container::kMenuKeys &&
            g_downs == 2 && g_ups == 2 && g_menus == 0,
        "the keys of its menu are the host's, and the control hears nothing");
  container.keys = AAX_eModifiers_Control;
  click(editorIn(view), true, control);
  check(g_menus == 1 && container.clicks.size() == 3 &&
            container.clicks[2].second == (uint32_t) (AAX_eModifiers_Control | AAX_eModifiers_SecondaryButton),
        "Control and the right button is its other shortcut");
#if defined(__APPLE__)
  click(editorIn(view), false, true);
  check(g_menus == 2 && container.clicks.size() == 5 && container.clicks[3].second == (uint32_t) AAX_eModifiers_Control &&
            container.clicks[4].second == (uint32_t) AAX_eModifiers_SecondaryButton,
        "a Control-click is a right click, and not that shortcut");
#endif
  container.keys = 0;

  std::printf("its corner dragged\n");
  const auto drag = [&](int w, int h) { effect->shared.nativeEditor.onRequestResize(w, h); };
  drag(700, 500);
  check(container.asked == 1 && container.width == 700 && container.height == 500 && isSize(editorIn(view), 700, 500),
        "the host's window and the editor follow");
  drag(5000, 5000);
  check(container.width == 900 && container.height == 700 && isSize(editorIn(view), 900, 700), "up to the most it allows");
  container.refuses = true;
  drag(400, 300);
  check(isSize(editorIn(view), 900, 700), "and not where the host refuses");
  container.refuses = false;
  drag(W, H);
#endif

#if defined(_WIN32) && defined(AAX_SDK_2p10p0_REVISION)
  std::printf("a screen of another scale\n");
  gui->UpdateScalingFactor(&container, 1.5f);
  check(container.width == W * 3 / 2 && container.height == H * 3 / 2, "the window is asked to hold it");
  check(isSize(editorIn(view), W * 3 / 2, H * 3 / 2), "and the editor is drawn at it");
  gui->GetViewSize(&size);
  check(size.horz == (float) (W * 3 / 2), "and says so");
  check(effect->shared.guiWidth == (uint32_t) W, "without the session's size changing");
  container.scale = 2.0f;
#endif

  std::printf("closed and opened again\n");
  gui->SetViewContainer(nullptr);
  check(editorIn(view) == nullptr && g_faces == 0, "closed, it leaves nothing in the host's window");
  gui->SetViewContainer(&container);
#if defined(_WIN32) && defined(AAX_SDK_2p10p0_REVISION)
  check(isSize(editorIn(view), W * 2, H * 2), "opened again, it takes the scale the host names");
#else
  check(editorIn(view) != nullptr, "opened again");
#endif
  // A host that drops the window's object with its window still open.
  gui->Uninitialize();
  check(editorIn(view) == nullptr && g_faces == 0, "taken down with its window open, it closes it");
  if (gui->Release() != 0) check(false, "the window's object is let go");
  effect->Uninitialize();
  check(effect->Release() == 0, "and the data model has nobody holding it");
  for (int i = 0; i < 20; ++i) turn();
  dropView(view);
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
