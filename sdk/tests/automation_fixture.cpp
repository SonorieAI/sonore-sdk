// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: an effect that plays back its own automation.
//
// The left channel is the level parameter, 0 to 10, as each sample has it, and
// the right the level the last note was struck at; with the choice parameter
// a hundred times over on top. It asks for its automation by the sample, so
// where the host put each move can be read from the audio.
//
// With the third parameter up it shows the rest of what goes with a block: the
// left of its sidechain on the left, the right input on the right, the song's
// place in beats on an output of its own, and the MIDI it got sent back.
#define SONORE_NUM_PARAMS 3

#include <sonore/dsp.h>
#include <sonore/state_bag.h>

#include <atomic>
#include <chrono>
#include <thread>

struct SonoreDsp {
  float struck = 0.0f;
  /** A state saved with the level at 9.5 takes a while to load, as a sampler's
   *  does that reads its file. */
  std::atomic<bool> slow{false};
  void saveState(sonore::StateBag& bag) const { bag.setBool("slow", slow.load()); }
  void loadState(const sonore::StateBag& bag) {
    if (bag.getBool("slow", false)) std::this_thread::sleep_for(std::chrono::milliseconds(40));
  }
  void prepare(const sonore::ProcessSpec&) { struck = 0.0f; }
  sonore::TransportInfo song;
  void setTransport(const sonore::TransportInfo& t) { song = t; }
  // Declares the sidechain; the context form below is the one that runs.
  void process(sonore::AudioBlock<float>&, sonore::AudioBlock<float>&, const float*) {}
  void process(sonore::ProcessContext& ctx, const float* params) {
    if (params[2] < 0.5f) {
      level(ctx.main, params, ctx.midi);
      return;
    }
    const size_t n = ctx.getNumSamples();
    const bool keyed = ctx.sidechain.getNumSamples() >= n && ctx.sidechain.getNumChannels() > 0;
    for (size_t i = 0; i < n; ++i) {
      ctx.main.getChannelPointer(0)[i] = keyed ? ctx.sidechain.getSample(0, i) : -1.0f;
      if (ctx.auxOut(0).getNumChannels() > 0)
        ctx.auxOut(0).setSample(0, i, (float) (song.positionBeats + (double) i * song.tempo / 60.0 / 48000.0));
    }
    for (const auto& e : ctx.midi) ctx.midiOut.addEvent(e.getMessage(), e.samplePosition);
    sonore::forwardSysex(ctx.midi, ctx.midiOut);
  }
  void level(sonore::AudioBlock<float>& io, const float* params, const sonore::MidiBuffer& midi) {
    slow.store(params[0] == 9.5f);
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

static const sonore::AuxBusInfo kAux[1] = {{"Song", 1}};

static sonore::PluginDescriptor automationFixture() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.automation";
  d.name = "Sonore Automation Fixture";
  d.vendor = "Sonorie";
  d.description = "Plays back its own automation.";
  d.url = "https://sonorie.com";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.category = "utility";
  d.automationGranularity = 1;
  d.producesMidi = true;
  d.auxOutputs = kAux;
  d.numAuxOutputs = 1;
  return d;
}
static const sonore::PluginDescriptor kDesc = automationFixture();

#include <sonore/formats.h>
