// SPDX-License-Identifier: Apache-2.0
// Sonore SDK example: a sidechain ducker, the classic "kick pushes the bass
// down" tool. Its whole reason to exist is the SECOND process() argument: the
// key input arrives on a second stereo bus that every format wrapper grows
// automatically when the DSP declares the sidechain signature. No custom UI on
// purpose: this example also proves the SDK-drawn native editor, which is
// what a plugin without a page of its own gets.
#define SONORE_NUM_PARAMS 5
#define SONORE_UI_WIDTH 640
#define SONORE_UI_HEIGHT 400

#include <string>

#include <sonore/dsp.h>
#include <sonore/state_bag.h>

#include "../feeds.h"

struct SonoreDsp {
  example::Feeds feeds; // what the panel shows
  sonore::EnvFollower env;
  sonore::Smooth duckSm, outSm;
  float lastAttack = -1.0f, lastRelease = -1.0f;
  // Put on the controls in the first block after a (re)start, rather than
  // gliding to them from unity: a host prepares or resets at every start of
  // play, and a track turned down was heard at full level for that glide.
  bool arrived = false;
  float reduction = 0.0f; // dB, the deepest this block went

  /** The read-only parameter, for a host to show beside the others; and the
   *  same number for the gain-reduction meter of an interface. */
  float readout(int index) const { return index == 4 ? reduction : 0.0f; }
  float gainReduction() const { return reduction; }

  void prepare(const sonore::ProcessSpec& spec) {
    const float sr = (float) spec.sampleRate;
    env.setSampleRate(sr);
    env.setTimes(5.0f, 120.0f);
    env.reset();
    duckSm.setup(sr, 12.0f);
    duckSm.snap(1.0f);
    outSm.setup(sr, 12.0f);
    outSm.snap(1.0f);
    lastAttack = lastRelease = -1.0f;
    arrived = false;
    reduction = 0.0f;
    feeds.prepare(spec.sampleRate);
  }

  /** State this DSP owns beyond its parameters. A ducker barely needs one,
   *  but a SAMPLER does, and this is where the wrappers prove the path works
   *  end to end: what goes in here has to come back out of a session saved
   *  by any format. */
  std::string keySource = "sidechain";
  int keyChannel = 0;

  void saveState(sonore::StateBag& bag) const {
    bag.setString("keySource", keySource);
    bag.setInt("keyChannel", keyChannel);
  }

  void loadState(const sonore::StateBag& bag) {
    keySource = bag.getString("keySource", "sidechain");
    keyChannel = (int) bag.getInt("keyChannel", 0);
  }

  void process(sonore::AudioBlock<float>& io, sonore::AudioBlock<float>& sidechain,
               const float* p) {
    const size_t n = io.getNumSamples();
    const size_t nch = io.getNumChannels();
    const bool haveKey = sidechain.getNumSamples() >= n && sidechain.getNumChannels() > 0;
    const float* scL = haveKey ? sidechain.getChannelPointer(0) : nullptr;
    const float* scR = haveKey && sidechain.getNumChannels() > 1
                           ? sidechain.getChannelPointer(1)
                           : scL;

    // Follower times are controls; rebuild only on movement.
    if (p[1] != lastAttack || p[2] != lastRelease) {
      env.setTimes(p[1], p[2]);
      lastAttack = p[1];
      lastRelease = p[2];
    }

    // Once per block: the control is constant across it, and the smoother
    // does the ramp, so the dB-to-gain power need not run per sample.
    const float outTarget = sonore::dbToGain(p[3]);
    if (!arrived) {
      duckSm.snap(p[0] * 0.01f);
      outSm.snap(outTarget);
      arrived = true;
    }
    float deepest = 1.0f;
    for (size_t i = 0; i < n; ++i) {
      const float amount = duckSm.next(p[0] * 0.01f); // percentage control
      const float outGain = outSm.next(outTarget);
      const float key =
          scL ? (std::fabs(scL[i]) > std::fabs(scR[i]) ? scL[i] : scR[i]) : 0.0f;
      // The louder the key, the further the main signal ducks. env is a peak
      // follower in 0..~1 for sane material; clamp so a hot key cannot invert.
      float duck = 1.0f - amount * env.process(key) * 4.0f;
      if (duck < 0.0f) duck = 0.0f;
      if (duck < deepest) deepest = duck;
      const float g = duck * outGain;
      for (size_t c = 0; c < nch; ++c) io.getChannelPointer(c)[i] *= g;
    }
    // Silenced altogether is "all of it", which a meter shows as its end.
    reduction = deepest >= 1.0f ? 0.0f : deepest > 0.001f ? -sonore::gainToDb(deepest) : 60.0f;
    feeds.push(io);
  }

  // The panel: defined below, once the descriptor exists.
  std::unique_ptr<sonore::gfx::AudioProcessorEditor> createEditor(const sonore::gfx::EditorHost& host);
};

#include <sonore/plugin.h>

#include "../panel.h"

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"duck", "Duck", "%", 0.0f, 100.0f, 60.0f, 0},
    {"attack", "Attack", "ms", 0.1f, 100.0f, 5.0f, 0},
    {"release", "Release", "ms", 10.0f, 1000.0f, 120.0f, 0},
    {"output", "Output", "dB", -24.0f, 12.0f, 0.0f, 0},
    // What the plugin says rather than what it is told: read-only, the last
    // field, and so never automated. See readout() above.
    {"reduction", "Reduction", "dB", 0.0f, 60.0f, 0.0f, 0, nullptr, nullptr, 0, false, false, true},
};

static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.example.ducker",
    "Sonore Ducker",
    "Sonorie",
    "1.0.0",
    "Sidechain ducker: the key input pushes the main signal down.",
    "https://sonorie.com",
    false, // effect
    kParamTable,
    SONORE_NUM_PARAMS,
    nullptr, // no factory presets
    0,
    "dynamics", // -> lv2:DynamicsPlugin and friends per format
};

inline std::unique_ptr<sonore::gfx::AudioProcessorEditor> SonoreDsp::createEditor(
    const sonore::gfx::EditorHost& host) {
  return std::unique_ptr<sonore::gfx::AudioProcessorEditor>(new example::Panel(kDesc, host, &feeds));
}

#include <sonore/formats.h> // CLAP, and every format this target is built as
