// SPDX-License-Identifier: Apache-2.0
// Nothing here is run. A plugin with DSP of its own includes <sonore/audio.h>
// and none of the toolkit, and the wrappers must bring in what they use
// themselves: they named TransportInfo, which only <sonore/dsp.h> had
// included, and such a plugin did not compile.
#include <sonore/audio.h>
#define SONORE_NUM_PARAMS 1
struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& io, const float* p) {
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] *= p[0];
  }
};
#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"gain", "Gain", "", 0.0f, 1.0f, 1.0f, 0}};
static const sonore::PluginDescriptor kDesc = [] {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.audioonly";
  d.name = "Sonore Audio Only";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}();

#include <sonore/formats.h>
