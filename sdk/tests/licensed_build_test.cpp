// SPDX-License-Identifier: Apache-2.0
// A build that asks for a licence, on a machine that has none.
//
// Nothing else compiles one: an ordinary build defines neither of the two names
// below and all of this disappears. So nothing noticed that the standalone put
// up the page asking to be activated and then played as if it had been.
//
// Offline: no device is opened and no window.
#define SONORE_LICENSE_PRODUCT "SNRE-NOBODY-HAS-THIS"
#define SONORE_LICENSE_PUBKEY "AQAB"

#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

/** Half of full scale whatever comes in, or what came in. */
static bool g_steady = true;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    if (g_steady)
      for (size_t c = 0; c < ctx.main.getNumChannels(); ++c)
        for (size_t i = 0; i < ctx.main.getNumSamples(); ++i) ctx.main.getChannelPointer(c)[i] = 0.5f;
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.licensed", "Licensed", "Sonorie", "1.0.0",
    "Asks for a licence.", "https://sonorie.com",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#include <sonore/clap_wrapper.h>
#define main standaloneMain
#include <sonore/standalone.h>
#undef main

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

int main() {
  using namespace sonore;
  using standalone::App;
  std::printf("── a licensed build with no licence ──\n");
  check(!clapwrap::licenseGate().licensed(), "there is no licence here");

  // A demo is quiet for 0.6 seconds in every twelve, and hisses all the way.
  {
    std::unique_ptr<App> app(new App);
    const std::vector<float> out = standalone::renderOffline(*app, 24.0);
    size_t quiet = 0;
    bool untouched = true;
    for (size_t i = 0; i < out.size(); i += 2) {
      quiet += std::fabs(out[i]) < 0.1f;
      untouched = untouched && out[i] == 0.5f;
    }
    check(!untouched, "the standalone is a demo as well");
    check(std::fabs((double) quiet / 48000.0 - 1.2) < 0.01, "...and drops out twice in 24 seconds");
  }

  // On four tracks, one of them at another rate, it is that on each.
  {
    constexpr int kTracks = 4;
    const double rates[kTracks] = {48000.0, 48000.0, 48000.0, 96000.0};
    std::unique_ptr<App> apps[kTracks];
    for (int t = 0; t < kTracks; ++t) {
      apps[t].reset(new App);
      standalone::prepare(*apps[t], rates[t], 256);
    }
    // Counted, because the total is the same either way: what the clock they
    // shared did was cut it into four times as many pieces. It is two or three:
    // where they start is where the one above left off.
    double quiet[kTracks] = {}, together = 0.0;
    int gaps[kTracks] = {};
    bool was[kTracks] = {};
    float left[256], right[256];
    for (int block = 0; block < 24 * 48000 / 128; ++block) {
      int silent = 0;
      for (int t = 0; t < kTracks; ++t) {
        const uint32_t frames = rates[t] > 50000.0 ? 256 : 128;
        standalone::processBlock(*apps[t], left, right, frames);
        const bool now = std::fabs(left[0]) < 0.1f;
        silent += now;
        gaps[t] += now && !was[t];
        was[t] = now;
        for (uint32_t i = 0; i < frames; ++i) quiet[t] += std::fabs(left[i]) < 0.1f ? 1.0 / rates[t] : 0.0;
      }
      if (silent == kTracks) together += 128.0 / 48000.0;
    }
    bool each = true;
    for (int t = 0; t < kTracks; ++t) each = each && gaps[t] <= 3 && std::fabs(quiet[t] - 1.2) < 0.01;
    check(each, "four at once drop out no more often than one");
    check(std::fabs(together - 1.2) < 0.02, "...and all at the same moment");
  }

  // The question is whether the plugin works.
  {
    g_steady = false;
    std::unique_ptr<App> app(new App);
    check(standalone::verify(*app) == 0, "--verify passes a plugin nobody has activated");
    g_steady = true;
  }

  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
