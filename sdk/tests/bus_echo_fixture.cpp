// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: an effect whose buses can be told apart.
//
// Main out is main in plus twice the sidechain. The first extra output, a
// stereo one, is the sidechain as it came; the second, mono, is three times
// the left of the main input. The last sample of the main out says instead what
// the DSP was told is in use: 1 for the sidechain, 2 and 4 for the outputs.
#define SONORE_NUM_PARAMS 1

#include <sonore/dsp.h>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  // Declares the sidechain; the context form below is the one that runs.
  void process(sonore::AudioBlock<float>&, sonore::AudioBlock<float>&, const float*) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    const float told = (ctx.sidechainActive ? 1.0f : 0.0f) + (ctx.isAuxActive(0) ? 2.0f : 0.0f) +
                       (ctx.isAuxActive(1) ? 4.0f : 0.0f);
    const size_t n = ctx.getNumSamples();
    const bool keyed = ctx.sidechain.getNumSamples() >= n && ctx.sidechain.getNumChannels() == 2;
    const auto key = [&](size_t c, size_t i) { return keyed ? ctx.sidechain.getSample(c, i) : 0.0f; };
    for (size_t i = 0; i < n && ctx.auxOut(1).getNumChannels() > 0; ++i)
      ctx.auxOut(1).setSample(0, i, 3.0f * ctx.main.getSample(0, i));
    for (size_t c = 0; c < 2; ++c)
      for (size_t i = 0; i < n; ++i) {
        if (c < ctx.auxOut(0).getNumChannels()) ctx.auxOut(0).setSample(c, i, key(c, i));
        if (c < ctx.main.getNumChannels())
          ctx.main.setSample(c, i, ctx.main.getSample(c, i) + 2.0f * key(c, i));
      }
    for (size_t c = 0; c < ctx.main.getNumChannels() && n > 0; ++c)
      ctx.main.setSample(c, n - 1, told);
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"unused", "Unused", "", 0.0f, 1.0f, 0.0f, 0},
};
static const sonore::AuxBusInfo kAux[2] = {{"Key Listen", 2}, {"Tap", 1}};

static sonore::PluginDescriptor busEcho() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.busecho";
  d.name = "Sonore Bus Echo Fixture";
  d.vendor = "Sonorie";
  d.description = "Its buses can be told apart.";
  d.url = "https://sonorie.com";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "utility";
  d.auxOutputs = kAux;
  d.numAuxOutputs = 2;
  return d;
}
static const sonore::PluginDescriptor kDesc = busEcho();

#include <sonore/formats.h>
