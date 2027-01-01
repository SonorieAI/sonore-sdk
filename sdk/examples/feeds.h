// SPDX-License-Identifier: Apache-2.0
// What the examples' DSP tells their window (panel.h): the output's spectrum
// and level, and which keys are down. The audio thread's half of it, with no
// window code, so a build without one -- the browser's -- stays as small.
//
//   example::Feeds feeds;              in SonoreDsp
//   feeds.prepare(spec.sampleRate);    in prepare()
//   feeds.push(io);                    at the end of process()
#pragma once

#include <sonore/audio.h>
#include <sonore/level_feed.h>
#include <sonore/spectrum_feed.h>

#include <algorithm>
#include <atomic>
#include <memory>

namespace sonore {
namespace gfx { // named by a DSP's createEditor(), which is defined beside the window
class AudioProcessorEditor;
struct EditorHost;
} // namespace gfx
} // namespace sonore

namespace example {

/** What process() measures for the panel. Nothing here allocates on the audio
 *  thread, and the spectrum does no work until a panel has been opened. */
struct Feeds {
  sonore::SpectrumFeed spectrum;
  sonore::LevelFeed level;
  std::atomic<double> sampleRate{48000.0};
  std::atomic<bool> keys[128] = {};
  bool light = false; // [main thread] the look chosen, for when the panel opens again

  void prepare(double rate) {
    sampleRate.store(rate, std::memory_order_relaxed);
    releaseKeys();
  }

  /** [audio thread] What the plugin is about to hand the host. */
  template <typename Sample>
  void push(sonore::AudioBlock<Sample>& io) {
    const Sample* out[2] = {nullptr, nullptr};
    const size_t channels = (std::min)(io.getNumChannels(), (size_t) 2);
    for (size_t c = 0; c < channels; ++c) out[c] = io.getChannelPointer(c);
    spectrum.push(out, (uint32_t) channels, (uint32_t) io.getNumSamples());
    level.push(out, (uint32_t) channels, (uint32_t) io.getNumSamples());
  }

  /** [audio thread] Which keys are down, whoever plays them. */
  void watch(const sonore::MidiBuffer& midi) {
    for (const auto& event : midi) {
      const sonore::MidiMessage& m = event.getMessage();
      if (m.isNoteOn()) keys[m.getNoteNumber() & 127].store(true, std::memory_order_relaxed);
      else if (m.isNoteOff()) keys[m.getNoteNumber() & 127].store(false, std::memory_order_relaxed);
      else if (m.isController() && (m.getControllerNumber() == 120 || m.getControllerNumber() == 123)) releaseKeys();
    }
  }

private:
  void releaseKeys() {
    for (auto& key : keys) key.store(false, std::memory_order_relaxed);
  }
};

} // namespace example
