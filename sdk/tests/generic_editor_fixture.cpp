// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: a plugin with no editor of its own, so that it opens
// the SDK's generic one. The examples draw theirs, and vst3_host_test drags this
// plugin's first slider with a real mouse message to hear what the host is told.
//
// Two parameters in no group: their rows are the first two, at a place a test
// can find. Built outside the folder the other tests scan.
#define SONORE_NUM_PARAMS 2

#include <sonore/dsp.h>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& io, const float* p) {
    const float gain = sonore::dbToGain(p[0]) * (p[1] >= 0.5f ? -1.0f : 1.0f);
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] *= gain;
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 12.0f, 0.0f, 0},
    {"phase", "Phase Flip", "", 0.0f, 1.0f, 0.0f, 2},
};

static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.generic-editor", "Sonore Generic Editor Fixture", "Sonorie", "1.0.0",
    "A gain that leaves its window to the SDK.", "https://sonorie.com",
    false, kParamTable, SONORE_NUM_PARAMS,
};

#include <sonore/formats.h>
