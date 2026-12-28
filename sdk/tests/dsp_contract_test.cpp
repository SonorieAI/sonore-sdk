// SPDX-License-Identifier: Apache-2.0
// What a DSP asks of the wrapper round it, and whether it gets it: an instance
// at the address its members need, and a tail as long as it says.
//
// malloc() promises sixteen bytes. A DSP with an alignas(64) member was
// wherever that fell -- right by luck three times in four at best -- and the
// first aligned load from it ended the host.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdint>
#include <cstdio>

#if defined(_MSC_VER)
#pragma warning(disable : 4324) // padded for its alignment, which is the point
#endif

static int g_made = 0, g_misplaced = 0;

struct SonoreDsp {
  alignas(64) float lanes[16] = {}; // as somebody with AVX-512 would have it
  SonoreDsp() {
    ++g_made;
    // Through a volatile, or the compiler answers from the type.
    const volatile uintptr_t at = (uintptr_t) (void*) this;
    if (at % 64 != 0) ++g_misplaced;
  }
  void prepare(const sonore::ProcessSpec&) {}
  uint32_t tailSamples() const { return 0xFFFFFFFFu; } // it never ends
  void process(sonore::ProcessContext& ctx, const float*) { ctx.main.clear(); }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.alignment";
  d.name = "Alignment";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>
#define SONORE_BUILD_LV2
#include <sonore/lv2_wrapper.h>
#if defined(__APPLE__)
#define SONORE_BUILD_AU
#include <sonore/au_wrapper.h>
#endif

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}
static void checkPlaced(const char* what) {
  const bool ok = g_made > 0 && g_misplaced == 0;
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s (%d of %d misplaced)\n", ok ? "ok  " : "FAIL", what, g_misplaced, g_made);
  g_made = g_misplaced = 0;
}

int main() {
  std::printf("-- a DSP is aligned as it asked to be --\n");
  // Several at once, as a session has them: one is often right by luck.
  constexpr int kMany = 32;
  g_made = g_misplaced = 0;
  {
    clap_host_t host{};
    host.clap_version = CLAP_VERSION;
    host.name = "test";
    host.get_extension = [](const clap_host_t*, const char*) -> const void* { return nullptr; };
    const clap_plugin_t* plugins[kMany];
    for (auto& p : plugins) p = sonore::clapwrap::factoryCreate(nullptr, &host, kDesc.id);
    for (auto* p : plugins) p->destroy(p);
    checkPlaced("CLAP");
  }
  {
    Steinberg_IPluginFactory* factory = GetPluginFactory();
    Steinberg_PClassInfo info{};
    factory->lpVtbl->getClassInfo(factory, 0, &info);
    Steinberg_Vst_IComponent* components[kMany] = {};
    for (auto& c : components)
      factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                      (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &c);
    for (auto* c : components)
      if (c) c->lpVtbl->release(c);
    checkPlaced("VST3");
  }
  {
    LV2_URID_Map map{nullptr, [](LV2_URID_Map_Handle, const char*) -> LV2_URID { return 1; }};
    const LV2_Feature feature{LV2_URID__map, &map};
    const LV2_Feature* const features[] = {&feature, nullptr};
    const LV2_Descriptor* d = lv2_descriptor(0);
    LV2_Handle handles[kMany];
    for (auto& h : handles) h = d->instantiate(d, 48000.0, "", features);
    for (auto h : handles)
      if (h) d->cleanup(h);
    checkPlaced("LV2");
  }
#if defined(__APPLE__)
  {
    AudioComponentPlugInInterface* units[kMany];
    for (auto& u : units) {
      u = SonoreAUFactory(nullptr);
      u->Open(u, nullptr);
    }
    for (auto* u : units) u->Close(u);
    checkPlaced("Audio Unit");
  }
#endif
  std::printf("-- and has the tail it says --\n");
  {
    struct Drone { uint32_t tailSamples() const { return 0xFFFFFFFFu; } };
    struct Frozen { int tailSamples() const { return 0x7FFFFFFF; } };
    struct Long { int64_t tailSamples() const { return (int64_t) 1 << 40; } };
    struct Second { int tailSamples() const { return 48000; } };
    struct Wrong { int tailSamples() const { return -5; } };
    using sonore::clapwrap::dspTail;
    check(dspTail(Drone()) == 0x7FFFFFFFu && dspTail(Frozen()) == 0x7FFFFFFFu && dspTail(Long()) == 0x7FFFFFFFu,
          "one that never ends does not, in whatever type it is said");
    check(dspTail(Second()) == 48000u && dspTail(Wrong()) == 0u, "a second is a second, and less than none is none");

    Steinberg_IPluginFactory* factory = GetPluginFactory();
    Steinberg_PClassInfo info{};
    factory->lpVtbl->getClassInfo(factory, 0, &info);
    Steinberg_Vst_IComponent* component = nullptr;
    Steinberg_Vst_IAudioProcessor* processor = nullptr;
    factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                    (Steinberg_FIDString) Steinberg_Vst_IComponent_iid, (void**) &component);
    if (component)
      component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid, (void**) &processor);
    check(processor && processor->lpVtbl->getTailSamples(processor) == 0xFFFFFFFFu,
          "and a VST3 host hears its own word for it");
    if (processor) processor->lpVtbl->release(processor);
    if (component) component->lpVtbl->release(component);
  }
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
