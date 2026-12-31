// SPDX-License-Identifier: Apache-2.0
// render_gate.h -- keeping a block and what remakes its buffers apart.
//
// The Audio Unit wrappers' own, for a host that renders on one thread and
// changes or resets the unit on another. Nothing here waits on the audio
// thread. Not something a plugin includes.
#pragma once

#include <atomic>
#include <chrono>
#include <thread>

namespace sonore {
namespace detail {

/**
 * One at a time, for two threads of which one may not wait.
 *
 * The audio thread asks, and does without when the answer is no. The other one
 * waits, and whoever holds this never does so for longer than a block takes.
 */
class RenderGate {
public:
  /** [any thread] Take it if it is free. Never waits. */
  bool tryEnter() { return !taken_.exchange(true, std::memory_order_acquire); }
  /** [not the audio thread] Take it, waiting until it is free. */
  void enter() {
    while (!tryEnter()) std::this_thread::yield();
  }
  /** Give it back. */
  void leave() { taken_.store(false, std::memory_order_release); }

private:
  std::atomic<bool> taken_{false};
};

/** Whose turn it is with what a block works on: the render, or whatever
 *  remakes it. See NoBlock. */
class RenderTurn {
public:
  /** [audio-thread] A block begins, unless it is being remade: false, and the
   *  block is silence. */
  bool begin() {
    // Somebody waiting is let in first. In a bounce the blocks follow each
    // other at once and leave no gap to slip in by.
    if (wanted_.load(std::memory_order_relaxed) != 0 || !busy_.tryEnter()) return false;
    renderer_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    return true;
  }
  /** [audio-thread] And ends. */
  void end() {
    renderer_.store(std::thread::id(), std::memory_order_relaxed);
    busy_.leave();
  }

private:
  friend class NoBlock;
  RenderGate busy_;
  std::atomic<std::thread::id> renderer_{};
  std::atomic<int> wanted_{0};
};

/**
 * While this is there, no block is running and none begins.
 *
 * A host is not meant to reset a unit it is rendering, and Apple's own base
 * class, which most were tried against, forgives it: its reset writes a few
 * zeros. Ours, for a DSP without a reset() of its own, is prepare(), and gives
 * back the very buffers a block is reading.
 *
 * Not for longer than any block takes. A host that holds something its own
 * render is waiting for would have us both wait for ever.
 */
class NoBlock {
public:
  explicit NoBlock(RenderTurn& turn) : turn_(turn) {
    if (turn.renderer_.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
      held_ = true; // from inside the block, and so between two pieces of it
      return;
    }
    turn.wanted_.fetch_add(1, std::memory_order_relaxed);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!(mine_ = turn.busy_.tryEnter()) && std::chrono::steady_clock::now() < until)
      std::this_thread::yield();
    turn.wanted_.fetch_sub(1, std::memory_order_relaxed);
    held_ = mine_;
  }
  ~NoBlock() {
    if (mine_) turn_.busy_.leave();
  }
  NoBlock(const NoBlock&) = delete;
  NoBlock& operator=(const NoBlock&) = delete;
  /** False: a block would not end, and nothing may be remade. */
  explicit operator bool() const { return held_; }

private:
  RenderTurn& turn_;
  bool mine_ = false, held_ = false;
};

} // namespace detail
} // namespace sonore
