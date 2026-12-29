// SPDX-License-Identifier: Apache-2.0
// An LV2 bundle is text before it is a plugin: a host that cannot read it has no
// plugin to report as broken, only one that is not there. This one is called
// everything that is awkward to write down.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#if !defined(_WIN32)
#include <csignal>
#include <sys/resource.h>
#endif

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext&, const float*) {}
  int latencySamples() const { return 32; }
};

#define SONORE_NUM_PARAMS 13
static sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"drive", "Drive \"hot\"", "", 0.0f, 1.0f, 0.5f, 0, "12\" Kick"},
    {"latency", "Latency", "", 0.0f, 1.0f, 0.5f, 0, "Back\\slash"},
    {"low-mid", "Low-Mid", "", 0.0f, 1.0f, 0.5f, 0, "12\" Kick"},
    {"low_mid", "Low Mid", "", 0.0f, 1.0f, 0.5f, 0, "12\" Kick"},
    {"low_mid_2", "Low Mid 2", "", 0.0f, 1.0f, 0.5f, 0, nullptr},
    {"aux0_1", "Aux", "", 0.0f, 1.0f, 0.5f, 0, nullptr},
    // A range of more than six digits.
    {"wide", "Wide", "", 0.0f, 1234567.0f, 0.7f, 0, nullptr},
    {"on", "On", "", 0.0f, 1.0f, 1.0f, 2, nullptr},
    {"two", "Nought or five", "", 0.0f, 5.0f, 5.0f, 2, nullptr},
    // Bent to a low centre: from above zero, from it, across it and under it.
    {"cutoff", "Cutoff", "Hz", 20.0f, 20000.0f, 1000.0f, 0, nullptr, nullptr, 0, true, false, false, 0.25f},
    {"glide", "Glide", "s", 0.0f, 1.0f, 0.0f, 0, nullptr, nullptr, 0, true, false, false, 0.5f},
    {"gain", "Gain", "dB", -12.0f, 12.0f, 0.0f, 0, nullptr, nullptr, 0, true, false, false, 0.5f},
    {"floor", "Floor", "dB", -60.0f, -6.0f, -30.0f, 0, nullptr, nullptr, 0, true, false, false, 0.5f},
};
static const sonore::AuxBusInfo kAuxOutputs[] = {
    {"The \"Dry\" one", 2},
    // 88 bytes, which is more than the name of one of its ports has room for.
    {"A \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 \xE3\x82\xB3 "
     "\xE3\x82\xB3\xE3\x82\xB3 \xE3\x82\xB3\xE3\x82\xB3 \xE3\x82\xB3\xE3\x82\xB3 \xE3\x82\xB3\xE3\x82\xB3 \xE3\x82\xB3\xE3\x82\xB3 \xE3\x82\xB3\xE3\x82\xB3 \xE3\x82\xB3\xE3\x82\xB3",
     2}};
static const float kValues[SONORE_NUM_PARAMS] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 1234567.0f, 1.0f, 0.0f, 440.0f, 0.5f, 3.0f, -20.0f};
static const sonore::Preset kPresets[] = {{"Bass \"Heavy\"", kValues, SONORE_NUM_PARAMS}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.bundle";
  d.name = "The \"Bundle\"";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.auxOutputs = kAuxOutputs;
  d.numAuxOutputs = 2;
  d.presets = kPresets;
  d.numPresets = 1;
  kParamTable[2].automatable = false;
  kParamTable[3].hidden = true;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#define SONORE_BUILD_LV2
#include <sonore/lv2_wrapper.h>
#include <sonore/path_io.h>
#include <sonore/turtle.h>

#include "temp_path.h"

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

static std::string textOf(const std::string& path) {
  std::string text;
  if (std::FILE* f = sonore::pathio::open(path.c_str(), "rb")) {
    char part[4096];
    for (size_t n; (n = std::fread(part, 1, sizeof(part), f)) > 0;) text.append(part, n);
    std::fclose(f);
  }
  return text;
}

int main() {
  std::printf("-- a bundle with awkward names in it --\n");
  // tempPath() sweeps its folder at the end; the generator writes three files.
  std::string folder = sonoretest::tempPath("x");
  folder.resize(folder.size() - 2);
  std::string binary = "My bundle 100%.so";
  char program[] = "ttlgen";
  char* arguments[] = {program, &folder[0], &binary[0]};
  check(sonore::lv2::ttlGeneratorMain(3, arguments) == 0, "it is written");

  const std::string core = "http://lv2plug.in/ns/lv2core#", uri = "urn:sonorie:com.sonorie.test.bundle";
  const std::string group = "http://lv2plug.in/ns/ext/port-groups#group";
  sonore::turtle::Document plugin, presets, manifest;
  const bool read = sonore::turtle::parse(textOf(folder + "/plugin.ttl"), "", &plugin);
  check(read, "and can be read");
  const std::string description = textOf(folder + "/plugin.ttl");
  check(sonore::StateBag::isUtf8Text((const uint8_t*) description.data(), description.size()),
        "a name too long for a port ends on a whole character, and the file is text throughout");
  check(sonore::turtle::parse(textOf(folder + "/manifest.ttl"), "", &manifest) &&
            sonore::turtle::parse(textOf(folder + "/presets.ttl"), "", &presets),
        "with what goes with it");

  const std::string file = "My%20bundle%20100%25.so";
  check(plugin.object(uri, core + "binary") == file && manifest.object(uri, core + "binary") == file,
        "the binary has a name that a link can have");

  std::set<std::string> symbols, names;
  std::string ofParam[SONORE_NUM_PARAMS];
  int ports = 0;
  std::string widest, wideStart;
  std::set<int> buttons, notAutomated, notShown, logarithmic;
  for (const std::string& port : plugin.objects(uri, core + "port")) {
    ++ports;
    const std::string symbol = plugin.object(port, core + "symbol");
    symbols.insert(symbol);
    const int index = std::atoi(plugin.object(port, core + "index").c_str());
    if (index < SONORE_NUM_PARAMS) ofParam[index] = symbol;
    if (symbol == "wide") {
      widest = plugin.object(port, core + "maximum");
      wideStart = plugin.object(port, core + "default");
    }
    for (const std::string& property : plugin.objects(port, core + "portProperty")) {
      if (property == core + "toggled" && index < SONORE_NUM_PARAMS) buttons.insert(index);
      if (index >= SONORE_NUM_PARAMS) continue; // the wrapper's own, which has both
      if (property == "http://lv2plug.in/ns/ext/port-props#notAutomatic") notAutomated.insert(index);
      if (property == "http://lv2plug.in/ns/ext/port-props#notOnGUI") notShown.insert(index);
      if (property == "http://lv2plug.in/ns/ext/port-props#logarithmic") logarithmic.insert(index);
    }
    names.insert(plugin.object(plugin.object(port, group), core + "name"));
  }
  check(names.count("12\" Kick") == 1 && names.count("Back\\slash") == 1,
        "every group is called what it is called");
  check(ports > SONORE_NUM_PARAMS && (int) symbols.size() == ports, "no two ports have the same symbol");
  check(ofParam[0] == "drive" && ofParam[2] == "low_mid" && symbols.count("latency") == 1 &&
            ofParam[1] != "latency",
        "and one that was free is what it always was, or a session would lose it");

  check(widest == "1234567" && wideStart == "0.7", "a number is all there, and no longer than it is");
  check(buttons.count(7) == 1 && buttons.count(8) == 0, "a switch is a button if on is 1");

  check(notAutomated == std::set<int>{2} && notShown == std::set<int>{3},
        "a parameter that may not be automated says so, and a hidden one, and no other does");
  // port-props: both ends of one sign, and it is the low end that is spread.
  check(logarithmic == std::set<int>{9}, "a frequency is logarithmic, and a range that has no logarithm is not");

  int found = 0;
  for (const std::string& port : presets.objects(uri + "#preset0", core + "port"))
    for (int i = 0; i < SONORE_NUM_PARAMS; ++i)
      if (presets.object(port, core + "symbol") == ofParam[i] &&
          std::fabs(std::atof(presets.object(port, "http://lv2plug.in/ns/ext/presets#value").c_str()) -
                    kValues[i]) < 1e-6)
        ++found;
  check(found == SONORE_NUM_PARAMS, "a preset calls every one the same");

  // Each newer than the one before, and a host has to think so.
  bool ordered = true, even = true;
  std::pair<int, int> before{-1, -1};
  for (const char* version : {"0.9.0", "1.0.0", "1.0.1", "1.0.99", "1.0.150", "1.1.0", "1.1.20261223", "1.99.0",
                              "2.0.0-beta", "2.4000.0", "999999999.0.0"}) {
    std::pair<int, int> now;
    sonore::lv2::lv2VersionFromProduct(version, &now.first, &now.second);
    ordered = ordered && before < now;
    even = even && now.first % 2 == 0 && now.second % 2 == 0;
    before = now;
  }
  check(ordered && even, "a newer version is a higher one, after a hundred patches too");

#if !defined(_WIN32)
  // A full disk, by the size a file may have: first none of the bundle fits,
  // then all of it but the end of its largest file.
  std::fflush(stdout);
  void (*const was)(int) = std::signal(SIGXFSZ, SIG_IGN);
  struct rlimit full;
  getrlimit(RLIMIT_FSIZE, &full);
  const rlim_t unlimited = full.rlim_cur;
  int answers[2] = {0, 0};
  const size_t most[2] = {16, textOf(folder + "/plugin.ttl").size() - 1};
  for (int i = 0; i < 2; ++i) {
    full.rlim_cur = (rlim_t) most[i];
    setrlimit(RLIMIT_FSIZE, &full);
    answers[i] = sonore::lv2::ttlGeneratorMain(3, arguments);
    full.rlim_cur = unlimited;
    setrlimit(RLIMIT_FSIZE, &full);
  }
  std::signal(SIGXFSZ, was);
  check(answers[0] != 0 && answers[1] != 0, "a bundle that a full disk cut short is not called written");
#endif

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
