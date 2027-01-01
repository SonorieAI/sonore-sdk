// SPDX-License-Identifier: Apache-2.0
// Sonore SDK example: a channel-flexible trim, the utility every session
// eventually needs. Its whole reason to exist is the descriptor's channel
// RANGE: 1..8, so this one source negotiates mono in a mono host, stereo on a
// normal track and 7.1 on a film stem: CLAP via audio-ports-config, VST3 via
// speaker arrangements, AU via SupportedNumChannels. The DSP loops over
// block.getNumChannels() instead of assuming two; that is the whole contract.
#define SONORE_NUM_PARAMS 2
#define SONORE_UI_WIDTH 520
#define SONORE_UI_HEIGHT 360

#include <sonore/dsp.h>

#include "../feeds.h"

struct SonoreDsp {
  example::Feeds feeds; // what the panel shows
  sonore::Smooth gainSm;
  // Put on the controls in the first block after a (re)start, rather than
  // gliding to them from unity: a host prepares or resets at every start of
  // play, and a track turned down was heard at full level for that glide.
  bool arrived = false;

  void prepare(const sonore::ProcessSpec& spec) {
    gainSm.setup((float) spec.sampleRate, 10.0f);
    gainSm.snap(1.0f);
    arrived = false;
    feeds.prepare(spec.sampleRate);
  }

  // Written over the SAMPLE TYPE, which is all it takes to earn genuine
  // 64-bit support: a host running a double pipeline gets doubles end to end
  // instead of a silent round trip through float.
  template <typename Sample>
  void process(sonore::AudioBlock<Sample>& io, const float* p) {
    const size_t n = io.getNumSamples();
    const size_t nch = io.getNumChannels();
    const Sample phase = p[1] >= 0.5f ? (Sample) -1 : (Sample) 1;
    // Once per block: the control is constant across it, and the smoother
    // does the ramp, so the dB-to-gain power need not run per sample.
    const float gainTarget = sonore::dbToGain(p[0]);
    if (!arrived) {
      gainSm.snap(gainTarget);
      arrived = true;
    }
    for (size_t i = 0; i < n; ++i) {
      const Sample g = (Sample) (gainSm.next(gainTarget)) * phase;
      for (size_t c = 0; c < nch; ++c) io.getChannelPointer(c)[i] *= g;
    }
    feeds.push(io);
  }

  // The panel: defined below, once the descriptor exists.
  std::unique_ptr<sonore::gfx::AudioProcessorEditor> createEditor(const sonore::gfx::EditorHost& host);
};

#include <sonore/plugin.h>

#include "../panel.h"

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 12.0f, 0.0f, 0},
    {"phase", "Phase Flip", "", 0.0f, 1.0f, 0.0f, 2},
};

static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.example.trim",
    "Sonore Trim",
    "Sonorie",
    "1.0.0",
    "Channel-flexible gain trim: mono to 7.1 from one source.",
    "https://sonorie.com",
    false, // effect
    kParamTable,
    SONORE_NUM_PARAMS,
    nullptr, // no factory presets
    0,
    "utility", // -> lv2:UtilityPlugin and friends per format
    nullptr,   // licence falls back to the vendor URL
    nullptr,   // no maintainer email
    1,         // minChannels: happily mono
    8,         // maxChannels: up to 7.1
};

inline std::unique_ptr<sonore::gfx::AudioProcessorEditor> SonoreDsp::createEditor(
    const sonore::gfx::EditorHost& host) {
  return std::unique_ptr<sonore::gfx::AudioProcessorEditor>(new example::Panel(kDesc, host, &feeds));
}

#include <sonore/formats.h> // CLAP, and every format this target is built as
