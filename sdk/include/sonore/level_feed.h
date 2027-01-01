// SPDX-License-Identifier: Apache-2.0
//
// The level of each channel, handed from the audio thread to a meter.
//
// ── Why this is not part of the meter ───────────────────────────────────────
//
// The same split as AudioScopeBuffer and SpectrumFeed: the producer is the
// audio thread, which exists whether or not an editor is open, and the
// consumer is a component. Whatever owns the audio owns one of these, and
// gfx/level_meter.h points at it.
//
// ── Why it keeps the highest peak and not the last one ──────────────────────
//
// A screen frame is many blocks. A meter that read only the newest block would
// miss a click in any of the others, and a meter that misses clicks is worse
// than none: it says the signal is clean.
#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>

#include "simd.h"

namespace sonore {

/**
 * Peak levels on their way from process() to a meter, one per channel.
 *
 * push() is the audio thread's: it allocates nothing, takes no lock and does
 * not block. takePeak() is the interface's: the highest peak since the last
 * call, which also starts the next measurement -- so ONE reader per feed. Two
 * meters on one signal need two feeds, or one meter would take the peaks the
 * other was waiting for.
 */
class LevelFeed {
public:
  /** The most channels measured; any past it are ignored. */
  static constexpr uint32_t kMaxChannels = 16;

  LevelFeed() = default;
  LevelFeed(const LevelFeed&) = delete;
  LevelFeed& operator=(const LevelFeed&) = delete;

  /** [audio thread] One block. A null channel pointer is skipped. */
  void push(const float* const* channels, uint32_t numChannels, uint32_t numFrames) {
    pushImpl(channels, numChannels, numFrames);
  }
  /** [audio thread] The same for a host running 64-bit audio. */
  void push(const double* const* channels, uint32_t numChannels, uint32_t numFrames) {
    pushImpl(channels, numChannels, numFrames);
  }

  /** [main thread] The highest absolute sample channel `channel` has carried
   *  since the last call, linear (1.0 is full scale); 0 for silence and for a
   *  channel out of range. */
  float takePeak(uint32_t channel) {
    return channel < kMaxChannels ? peaks_[channel].exchange(0.0f, std::memory_order_relaxed) : 0.0f;
  }

private:
  template <typename Sample>
  void pushImpl(const Sample* const* channels, uint32_t numChannels, uint32_t numFrames) {
    if (!channels) return;
    const uint32_t n = numChannels < kMaxChannels ? numChannels : kMaxChannels;
    for (uint32_t c = 0; c < n; ++c) {
      if (!channels[c]) continue;
      const float peak = peakOf(channels[c], numFrames);
      // A maximum, against a reader that may be emptying it at this moment:
      // the loop runs again only when that happened. A NaN fails the test and
      // is never stored.
      float highest = peaks_[c].load(std::memory_order_relaxed);
      while (peak > highest &&
             !peaks_[c].compare_exchange_weak(highest, peak, std::memory_order_relaxed)) {}
    }
  }

  static float peakOf(const float* x, uint32_t n) { return simd::peakAbs(x, (size_t) n); }
  static float peakOf(const double* x, uint32_t n) {
    double peak = 0.0;
    for (uint32_t i = 0; i < n; ++i) {
      const double a = x[i] < 0.0 ? -x[i] : x[i];
      if (a > peak) peak = a;
    }
    return (float) peak;
  }

  std::atomic<float> peaks_[kMaxChannels] = {};
};

} // namespace sonore
