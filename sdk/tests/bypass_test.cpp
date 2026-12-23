// SPDX-License-Identifier: Apache-2.0
// A bypassed plugin is not there.
//
// Every format fades to the dry signal through the same few lines, and the test
// of each allowed an error of a thousandth. That is what a bypassed plugin was
// leaking of itself, on every other sample. What a host cannot be made to do on
// purpose is here too: press the button while the plugin is in the middle of a
// block.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cmath>
#include <cstdio>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
  void process(sonore::AudioBlock<double>&, const float*) {} // or the dry path is kept in float
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
// Not const: it is an instrument for some of this, and an effect for the rest.
static sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.bypass", "Bypass", "Sonorie", "1.0.0", "Is not there.",
    "https://sonorie.com", false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr,
    nullptr, 2, 2,
};

#include <sonore/clap_wrapper.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

constexpr uint32_t kFrames = 64;

/** Runs a "plugin" that puts out 1 whatever goes in, which is a slow sine. */
template <typename Sample>
struct Run {
  sonore::clapwrap::BypassState state;
  uint32_t latency;
  long at = 0;
  Sample out[2][kFrames] = {};

  explicit Run(uint32_t samples) : latency(samples) { state.prepare(48000.0, kFrames, samples, 2); }

  static Sample dry(long n) { return n < 0 ? Sample(0) : (Sample) (0.5 * std::sin(0.01 * n)); }
  template <typename Meanwhile>
  void block(Meanwhile&& meanwhile) {
    Sample* chans[2] = {out[0], out[1]};
    for (uint32_t i = 0; i < kFrames; ++i) out[0][i] = out[1][i] = dry(at + i);
    sonore::clapwrap::bypassCapture<Sample>(state, chans, 2, kFrames);
    meanwhile();
    for (uint32_t i = 0; i < kFrames; ++i) out[0][i] = out[1][i] = Sample(1);
    sonore::clapwrap::bypassApply<Sample>(state, chans, 2, kFrames);
    at += kFrames;
  }
  void block() {
    block([] {});
  }
  bool isDry() const {
    for (uint32_t i = 0; i < kFrames; ++i)
      for (const auto& c : out)
        if (c[i] != dry(at - kFrames + i - (long) latency)) return false;
    return true;
  }
  bool is(Sample value) const {
    for (uint32_t i = 0; i < kFrames; ++i)
      for (const auto& c : out)
        if (c[i] != value) return false;
    return true;
  }
};

template <typename Sample>
static void anEffect(const char* name) {
  std::printf("%s\n", name);
  for (const uint32_t latency : {0u, 37u}) {
    Run<Sample> run(latency);
    for (int i = 0; i < 5; ++i) run.block();
    check(run.is(Sample(1)), "not bypassed, the plugin is untouched");
    run.state.engaged = true;
    for (int i = 0; i < 20; ++i) run.block();
    bool exact = true;
    for (int i = 0; i < 40; ++i) {
      run.block();
      exact = exact && run.isDry();
    }
    check(exact, latency ? "bypassed, what goes in comes out, later and to the bit"
                         : "bypassed, what goes in comes out, to the bit");
    run.state.engaged = false;
    for (int i = 0; i < 20; ++i) run.block();
    check(run.is(Sample(1)), "and let go, the plugin is back whole");
  }

  // Pressed while the DSP is running.
  Run<Sample> run(0);
  for (int i = 0; i < 5; ++i) run.block();
  run.block([&] { run.state.engaged = true; });
  check(run.is(Sample(1)), "pressed in the middle of a block, it waits for the next");
  double jump = 0.0, last = 1.0;
  for (int i = 0; i < 20; ++i) {
    run.block();
    for (const Sample s : run.out[0]) {
      jump = std::fmax(jump, std::fabs((double) s - last));
      last = (double) s;
    }
  }
  check(jump < 0.01 && run.isDry(), "and fades without a step");
}

int main() {
  std::printf("-- bypass --\n");
  anEffect<float>("in single precision");
  anEffect<double>("and in double");

  kDesc.isInstrument = true;
  std::printf("an instrument\n");
  Run<float> run(0);
  run.block();
  check(run.is(1.0f), "not bypassed, it plays");
  run.state.engaged = true;
  for (int i = 0; i < 20; ++i) run.block();
  bool silent = true;
  for (int i = 0; i < 40; ++i) {
    run.block();
    silent = silent && run.is(0.0f);
  }
  check(silent, "bypassed, it is silent, and not nearly");

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
