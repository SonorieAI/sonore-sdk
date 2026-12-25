// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: an effect that plays back what its host told it.
//
// The transport the DSP was given for a block is written into the block, one
// field to a sample, so a test that hosts it reads the song's position out of
// the audio -- in every format the same way. It reports 480 samples of
// latency, for a graph to compensate. The seventeenth sample is whether it was
// prepared for an offline render.
#define SONORE_NUM_PARAMS 1

#include <sonore/dsp.h>
#include <sonore/transport.h>

struct SonoreDsp {
  sonore::TransportInfo song;
  float offline = 0.0f;
  void prepare(const sonore::ProcessSpec& spec) {
    song = sonore::TransportInfo();
    offline = spec.offline ? 1.0f : 0.0f;
  }
  void setTransport(const sonore::TransportInfo& t) { song = t; }
  int latencySamples() const { return 480; }
  void process(sonore::AudioBlock<float>& io, const float*) {
    const float fields[16] = {
        song.isPlaying ? 1.0f : 0.0f,   song.isRecording ? 1.0f : 0.0f,
        song.isLooping ? 1.0f : 0.0f,   song.hasTempo ? 1.0f : 0.0f,
        song.hasBeats ? 1.0f : 0.0f,    song.hasSeconds ? 1.0f : 0.0f,
        song.hasLoop ? 1.0f : 0.0f,     (float) song.tempo,
        (float) song.positionBeats,     (float) song.positionSeconds,
        (float) song.barStartBeats,     (float) song.barNumber,
        (float) song.timeSigNumerator,  (float) song.timeSigDenominator,
        (float) song.loopStartBeats,    (float) song.loopEndBeats,
    };
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i)
        io.getChannelPointer(c)[i] = i < 16 ? fields[i] : (i == 16 ? offline : 0.0f);
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"unused", "Unused", "", 0.0f, 1.0f, 0.0f, 0},
};

static sonore::PluginDescriptor transportFixture() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.transport";
  d.name = "Sonore Transport Fixture";
  d.description = "Plays back the transport it was given.";
  d.url = "https://sonorie.com";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "utility";
  return d;
}
static const sonore::PluginDescriptor kDesc = transportFixture();

#include <sonore/formats.h>
