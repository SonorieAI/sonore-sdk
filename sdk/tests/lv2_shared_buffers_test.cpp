// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: an LV2 host may give any input the memory of any output.
//
// It may, where a plugin does not declare lv2:inPlaceBroken, and this one does
// not. Copied a channel at a time, a stereo pair whose two buffers were crossed
// came out with one side in both, and a sidechain that lay in the main output
// was the main input by the time the DSP listened to it.
//
// The probe adds a hundredth of its sidechain to its input, so every sample of
// its output says where it came from.
#define SONORE_NUM_PARAMS 1

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <sonore/dsp.h>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& io, sonore::AudioBlock<float>& side, const float*) {
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i)
        io.getChannelPointer(c)[i] +=
            side.getNumChannels() > c ? 0.01f * side.getChannelPointer(c)[i] : 0.0f;
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"x", "X", "", 0.0f, 1.0f, 0.0f, 0}};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.lv2shared", "Sonore LV2 Shared Buffers Probe", "Sonorie", "1.0.0", "",
    "https://sonorie.com", false, kParamTable, SONORE_NUM_PARAMS};

#include <sonore/clap_wrapper.h>
#include <sonore/lv2_wrapper.h>

using namespace sonore::lv2;

namespace {
int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

struct UridMap {
  std::vector<std::string> uris;
  static LV2_URID mapCb(LV2_URID_Map_Handle h, const char* uri) {
    auto* self = (UridMap*) h;
    for (size_t i = 0; i < self->uris.size(); ++i)
      if (self->uris[i] == uri) return (LV2_URID) (i + 1);
    self->uris.emplace_back(uri);
    return (LV2_URID) self->uris.size();
  }
};
} // namespace

int main() {
  std::printf("── LV2 inputs in the memory of outputs ──\n");
  UridMap urids;
  LV2_URID_Map map{&urids, UridMap::mapCb};
  LV2_Feature mapFeature{LV2_URID__map, &map};
  const LV2_Feature* features[] = {&mapFeature, nullptr};
  const LV2_Descriptor* d = descriptor();
  LV2_Handle h = d->instantiate(d, 48000.0, ".", features);
  check(h != nullptr && scPorts(), "the probe effect instantiates, with a sidechain");
  if (!h) return 1;
  const int ports = portTimeIn() + 2;
  std::vector<std::vector<uint8_t>> rest((size_t) ports, std::vector<uint8_t>(1 << 16, 0));
  for (int p = 0; p < ports; ++p) d->connect_port(h, (uint32_t) p, rest[(size_t) p].data());
  *(float*) rest[(size_t) portEnabled()].data() = 1.0f;
  d->activate(h);

  // Which of six buffers each port is: inputs left, right, then the sidechain's.
  // More frames than one slice, so a later one has to be right as well.
  const uint32_t frames = 10000;
  std::vector<std::vector<float>> mem(6, std::vector<float>(frames));
  auto right = [&](int inL, int inR, int scL, int scR, int outL, int outR) {
    const int in[4] = {inL, inR, scL, scR};
    for (int k = 0; k < 4; ++k)
      for (uint32_t i = 0; i < frames; ++i) mem[(size_t) in[k]][i] = (float) ((k + 1) * 1000 + (int) (i % 500));
    d->connect_port(h, (uint32_t) portAudioInL(), mem[(size_t) inL].data());
    d->connect_port(h, (uint32_t) portAudioInL() + 1, mem[(size_t) inR].data());
    d->connect_port(h, (uint32_t) portScInL(), mem[(size_t) scL].data());
    d->connect_port(h, (uint32_t) portScInL() + 1, mem[(size_t) scR].data());
    d->connect_port(h, (uint32_t) portAudioOutL(), mem[(size_t) outL].data());
    d->connect_port(h, (uint32_t) portAudioOutL() + 1, mem[(size_t) outR].data());
    d->run(h, frames);
    int wrong = 0;
    for (uint32_t i = 0; i < frames; ++i) {
      const float at = (float) (i % 500);
      wrong += std::fabs(mem[(size_t) outL][i] - (1000.0f + at + 0.01f * (3000.0f + at))) > 0.01f;
      wrong += std::fabs(mem[(size_t) outR][i] - (2000.0f + at + 0.01f * (4000.0f + at))) > 0.01f;
    }
    if (wrong) std::printf("  ---- %d of %u samples are wrong ----\n", wrong, frames * 2);
    return wrong == 0;
  };
  check(right(0, 1, 2, 3, 4, 5), "every port a buffer of its own");
  check(right(0, 1, 2, 3, 0, 1), "each output its own input");
  check(right(0, 1, 2, 3, 1, 0), "the two crossed");
  check(right(0, 1, 2, 3, 1, 4), "the left output in the right input");
  check(right(0, 1, 2, 3, 4, 0), "and the right in the left");
  check(right(0, 1, 2, 3, 2, 3), "the outputs in the sidechain");
  check(right(0, 1, 2, 3, 3, 0), "and in one of each");

  d->deactivate(h);
  d->cleanup(h);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
