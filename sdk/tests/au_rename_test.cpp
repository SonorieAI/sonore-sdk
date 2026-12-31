// SPDX-License-Identifier: Apache-2.0
// An Audio Unit that renames its parameters while a host holds it: the macro
// named for what it now drives. host_au.h listened for a new parameter LIST and
// not for new parameter INFO, so the first names were the ones shown for good.
// The unit is this SDK's own, opened in this process through Apple's calls, and
// says what changed as AUBase does, to its property listeners. A latency it says
// is heard the same way, and is a reason to restart it only when it is another
// than prepare() left. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <string>
#include <vector>

static int g_late = 0;
struct SonoreDsp {
  int latencySamples() const { return g_late; }
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext&, const float*) {}
};

#define SONORE_NUM_PARAMS 2
static sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"macro", "Macro 1", "", 0.0f, 1.0f, 0.5f, 0},
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.aurename", "AU Rename", "Sonorie", "1.0.0",
    "Its first parameter is renamed while it runs.", "https://sonorie.com",
    false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility",
};

#include <sonore/clap_wrapper.h>
#include <sonore/au_wrapper.h>
#include <sonore/host_au.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static sonore::au::Unit* g_unit = nullptr;
static AudioComponentPlugInInterface* remember(const AudioComponentDescription* desc) {
  auto* made = (AudioComponentPlugInInterface*) SonoreAUFactory(desc);
  g_unit = sonore::au::unitOf(made);
  return made;
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  AudioComponentDescription desc{};
  desc.componentType = kAudioUnitType_Effect;
  desc.componentSubType = 'Rnmt';
  desc.componentManufacturer = 'Sonr';
  AudioComponentRegister(&desc, CFSTR("Sonorie: AU Rename"), 0x10000, &remember);

  sonore::host::PluginDescription d;
  d.format = "AU";
  d.id = "aufx:Rnmt:Sonr";
  std::string error;
  auto plugin = sonore::host::loadAudioUnit(d, &error);
  check(plugin && g_unit && plugin->numParameters() == 2 && plugin->parameter(0).name == "Macro 1",
        "the unit loads");
  if (!plugin || !g_unit) {
    std::printf("  %s\n", error.c_str());
    return 1;
  }
  check(plugin->prepare(48000.0, 64, 2) && !plugin->takeParameterInfoChanged(), "with nothing new to say");
  plugin->takeRestartRequest();

  // The host hears it on the main run loop, as every edit of an AU's.
  const auto say = [](AudioUnitPropertyID property) {
    sonore::au::notifyListeners(g_unit, property);
    for (int i = 0; i < 10; ++i) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  };
  kParamTable[0].label = "Cutoff";
  say(kAudioUnitProperty_ParameterInfo);
  const bool told = plugin->takeParameterInfoChanged(), again = plugin->takeParameterInfoChanged();
  check(told && !again && plugin->parameter(0).name == "Cutoff" && plugin->parameter(1).name == "Gain",
        "a parameter renamed while it runs has its new name, and the caller is told once");
  check(!plugin->takeRestartRequest(), "with no restart asked for");

  // A new list is still prepare()'s to read, and the caller hears of that too.
  kParamTable[0].label = "Drive";
  say(kAudioUnitProperty_ParameterList);
  const bool asks = plugin->takeRestartRequest();
  check(asks && !plugin->takeParameterInfoChanged() && plugin->parameter(0).name == "Cutoff",
        "a new list asks for a restart, and is not read before it");
  check(plugin->prepare(48000.0, 64, 2) && plugin->takeParameterInfoChanged() &&
            plugin->parameter(0).name == "Drive",
        "and is read by the prepare() that follows");

  // Many a unit says its latency each time it is initialized, and it is heard
  // here after prepare() is over: each restart asked for the next.
  g_late = 100;
  const bool ready = plugin->prepare(48000.0, 64, 2);
  plugin->takeRestartRequest();
  say(kAudioUnitProperty_Latency);
  check(ready && plugin->latencySamples() == 100 && !plugin->takeRestartRequest(),
        "the latency prepare() left asks for no restart when it is said");
  g_late = 200;
  say(kAudioUnitProperty_Latency);
  check(plugin->takeRestartRequest(), "another one does");

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
