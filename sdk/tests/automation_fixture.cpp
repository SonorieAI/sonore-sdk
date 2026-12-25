// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: an effect that plays back its own automation.
//
// The left channel is the level parameter, 0 to 10, as each sample has it, and
// the right the level the last note was struck at; with the choice parameter
// a hundred times over on top. It asks for its automation by the sample, so
// where the host put each move can be read from the audio.
#define SONORE_NUM_PARAMS 3

#include <sonore/dsp.h>

struct SonoreDsp {
  float struck = 0.0f;
  void prepare(const sonore::ProcessSpec&) { struck = 0.0f; }
  void process(sonore::AudioBlock<float>& io, const float* params, sonore::MidiBuffer& midi) {
    auto e = midi.begin();
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      for (; e != midi.end() && e->samplePosition <= (int) i; ++e)
        if (e->getMessage().isNoteOn()) struck = params[0];
      io.getChannelPointer(0)[i] = params[0] + 100.0f * params[1];
      if (io.getNumChannels() > 1) io.getChannelPointer(1)[i] = struck;
    }
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"level", "Level", "", 0.0f, 10.0f, 0.0f, 0},
    {"choice", "Choice", "", 0.0f, 3.0f, 0.0f, 0},
    {"other", "Other", "", 0.0f, 1.0f, 0.0f, 0},
};

static sonore::PluginDescriptor automationFixture() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.automation";
  d.name = "Sonore Automation Fixture";
  d.description = "Plays back its own automation.";
  d.url = "https://sonorie.com";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "utility";
  d.automationGranularity = 1;
  return d;
}
static const sonore::PluginDescriptor kDesc = automationFixture();

#include <sonore/formats.h>
