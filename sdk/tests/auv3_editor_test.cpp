// SPDX-License-Identifier: Apache-2.0
// The corner of an AUv3's native editor, dragged: what a host that watches the
// view controller's preferred size is told. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.auv3editor";
  d.name = "AUv3 Editor";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.editor = sonore::EditorKind::Native;
  d.editorLimits.minWidth = 400;
  d.editorLimits.minHeight = 300;
  d.editorLimits.maxWidth = 900;
  d.editorLimits.maxHeight = 700;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/auv3_wrapper.h>

namespace {
using namespace sonore;
int g_failures = 0;
void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
int g_told = 0;
void observed(id, SEL, id, id, id, void*) { ++g_told; }
} // namespace

int main() {
  std::printf("An AUv3's native editor, its corner dragged\n");
  id pool = auv3::send<id>(auv3::send<id>(auv3::classNamed("NSAutoreleasePool"), "alloc"), "init");
  auv3::send<id>(auv3::classNamed("NSApplication"), "sharedApplication");
  Class factory = auv3::viewControllerClass();
  id controller = factory ? auv3::send<id>(auv3::send<id>((id) factory, "alloc"), "init") : nil;
  check(controller != nil, "the view controller is made");
  if (!controller) return 1;

  AudioComponentDescription desc{};
  desc.componentType = kAudioUnitType_Effect;
  desc.componentSubType = 'Ed3t';
  desc.componentManufacturer = 'Sonr';
  id error = nil;
  id audioUnit = auv3::send<id>(controller, "createAudioUnitWithComponentDescription:error:", desc, &error);
  id view = auv3::send<id>(controller, "view");
  for (int i = 0; i < 10; ++i) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  auv3::Unit* unit = auv3::unitOf(audioUnit);
  check(unit && view && unit->shared.nativeEditor.isOpen(), "the native editor opens in its view");
  if (!unit) return 1;

  Class watcher = objc_allocateClassPair(objc_getClass("NSObject"), "SonoreSizeWatcher", 0);
  class_addMethod(watcher, sel_registerName("observeValueForKeyPath:ofObject:change:context:"), (IMP) observed, "v@:@@@^v");
  objc_registerClassPair(watcher);
  id host = auv3::send<id>(auv3::send<id>((id) watcher, "alloc"), "init");
  id key = auv3::string("preferredContentSize");
  auv3::send<void>(controller, "addObserver:forKeyPath:options:context:", host, key, (unsigned long) 0, (void*) nullptr);

  const auto prefers = [&](double w, double h) {
    const auto s = auv3::send<cocoa::CGSizeStruct>(controller, "preferredContentSize");
    std::printf("  ---- prefers %.0f x %.0f, host told %d time(s) ----\n", s.width, s.height, g_told);
    return s.width == w && s.height == h;
  };
  const auto drag = [&](int w, int h) {
    if (unit->shared.nativeEditor.onRequestResize) unit->shared.nativeEditor.onRequestResize(w, h);
  };
  drag(800, 650);
  check(prefers(800, 650) && g_told == 1, "its corner dragged, the host hears the size it wants");
  drag(5000, 5000);
  check(prefers(900, 700) && g_told == 2, "...up to the most the plugin allows");
  drag(10, 10);
  check(prefers(400, 300) && g_told == 3, "...and down to the least");

  auv3::send<void>(controller, "removeObserver:forKeyPath:", host, key);
  auv3::release(host);
  auv3::release(controller);
  auv3::send<void>(pool, "drain");
  std::printf(g_failures ? "AUV3 EDITOR TEST FAILED\n" : "AUV3 EDITOR TEST PASSED\n");
  return g_failures ? 1 : 0;
}
