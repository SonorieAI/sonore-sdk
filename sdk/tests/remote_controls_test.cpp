// SPDX-License-Identifier: Apache-2.0
// The pages a hardware controller is given: eight knobs at a time, by group,
// and every one of them something that turns.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <string>
#include <vector>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#define SONORE_NUM_PARAMS 14
static sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS];
static sonore::PluginDescriptor describe() {
  for (auto& p : kParamTable) {
    p.id = p.label = "p";
    p.minValue = 0.0f;
    p.maxValue = 1.0f;
  }
  kParamTable[1].readOnly = true; // a meter
  kParamTable[4].hidden = true;
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.remote";
  d.name = "Remote";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

/** Page by page, what each knob moves; -1 between pages. */
static std::vector<int> knobs() {
  std::vector<int> all;
  const auto& ext = sonore::clapwrap::kRemoteControlsExt;
  for (uint32_t i = 0; i < ext.count(nullptr); ++i) {
    clap_remote_controls_page_t page{};
    if (!ext.get(nullptr, i, &page)) return {};
    for (const clap_id id : page.param_ids)
      if (id != CLAP_INVALID_ID) all.push_back((int) id);
    all.push_back(-1);
  }
  return all;
}

int main(int argc, char**) {
  std::printf("-- eight knobs --\n");
  // One or the other: the groups are read once, as a descriptor that never
  // changes lets them be.
  if (argc < 2) check(knobs() == std::vector<int>{0, 2, 3, 5, 6, 7, 8, 9, -1, 10, 11, 12, 13, -1},
        "without groups, everything that turns, in its order");
  if (argc < 2) return g_failures ? 1 : 0;
  for (int i = 0; i < 5; ++i) kParamTable[i].group = "Filter";
  kParamTable[1].group = "Meters"; // nothing but what cannot be turned
  check(knobs() == std::vector<int>{0, 2, 3, -1, 5, 6, 7, 8, 9, 10, 11, 12, -1, 13, -1},
        "with them, a page to a group, and none for a group with nothing to turn");
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
