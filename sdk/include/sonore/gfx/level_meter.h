// SPDX-License-Identifier: Apache-2.0
//
// A level meter: one bar per channel, in decibels.
//
// ── What a meter has to get right ───────────────────────────────────────────
//
// Up at once and down slowly. A transient lasts a few milliseconds, and a bar
// that followed the signal down as fast as it went up would show it for one
// frame. The fall is a fixed number of decibels per second, the way a
// programme meter's is, so a loud note and a quiet one both take their time.
//
// And an over must still be there when somebody looks. A clip is over before
// an eye reaches the meter, so its light stays on until it is clicked.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>

#include "../level_feed.h"
#include "widgets.h"

namespace sonore {
namespace gfx {

/**
 * A peak meter with one bar per channel, over a LevelFeed.
 *
 * process() pushes each block into the feed and the editor's tick calls
 * update(dt); everything here runs on the message thread. Without a feed,
 * hand it levels with setLevel(). The bars read -60 to 0 dBFS until setRange
 * says otherwise, fall at 24 dB a second, hold their highest level for a
 * second and a half, and keep a clip light on for a channel that reached full
 * scale until the meter is clicked. Drawn by LookAndFeel::drawLevelMeter.
 */
class LevelMeter : public Widget {
public:
  /** The most bars it shows. */
  static constexpr int kMaxChannels = (int) LevelFeed::kMaxChannels;
  /** What silence reads, in dBFS. */
  static constexpr float kFloorDb = -140.0f;

  /** A vertical stereo meter. */
  LevelMeter() = default;
  /** With `channels` bars, standing up or lying down. */
  explicit LevelMeter(int channels, bool vertical = true) : vertical_(vertical) { setNumChannels(channels); }

  /** Show `feed`, which is not owned and must outlive this meter or be
   *  replaced first; null leaves the levels to setLevel(). Peaks the feed
   *  gathered before now are dropped: an editor just opened shows what is
   *  playing, not the loudest thing since the plugin was loaded. */
  void setFeed(LevelFeed* feed) {
    feed_ = feed;
    if (feed_)
      for (int c = 0; c < kMaxChannels; ++c) feed_->takePeak((uint32_t) c);
  }
  /** The feed shown, or null. */
  LevelFeed* feed() const { return feed_; }

  /** How many bars, 1 to kMaxChannels. Two by default. */
  void setNumChannels(int channels) {
    const int n = channels < 1 ? 1 : (channels > kMaxChannels ? kMaxChannels : channels);
    if (n == channels_) return;
    channels_ = n;
    repaint();
  }
  /** How many bars there are. */
  int numChannels() const { return channels_; }

  /** Bars that rise from the bottom (the default) or run from the left. */
  void setVertical(bool vertical) {
    if (vertical == vertical_) return;
    vertical_ = vertical;
    repaint();
  }
  /** Whether the bars stand up. */
  bool isVertical() const { return vertical_; }

  /** The dBFS at the empty end and the full end. Ignored unless `maxDb` is
   *  above `minDb`. */
  void setRange(float minDb, float maxDb) {
    if (!(maxDb > minDb)) return;
    minDb_ = minDb;
    maxDb_ = maxDb;
    repaint();
  }
  /** The dBFS an empty bar stands for. */
  float minDb() const { return minDb_; }
  /** The dBFS a full bar stands for. */
  float maxDb() const { return maxDb_; }

  /** How fast a bar falls, in decibels per second. */
  void setFallRate(float dbPerSecond) {
    if (dbPerSecond > 0.0f) fall_ = dbPerSecond;
  }
  /** How long the highest level stays marked, in seconds; 0 marks none. */
  void setPeakHold(float seconds) {
    hold_ = seconds > 0.0f ? seconds : 0.0f;
    repaint();
  }

  /** A level measured by the owner, linear (1.0 is full scale), for a meter
   *  with no feed. It counts at the next update(), which takes the highest it
   *  was given since the one before. */
  void setLevel(int channel, float peak) {
    if (channel >= 0 && channel < kMaxChannels && peak > bars_[channel].given) bars_[channel].given = peak;
  }

  /** Read the feed and move the bars on by `dt` seconds. Call it from the
   *  editor's tick; the meter does not move without it, and repaints only
   *  when a bar did. */
  void update(double dt) {
    const float step = dt > 0.0 ? (float) dt : 0.0f;
    bool moved = false;
    for (int c = 0; c < kMaxChannels; ++c) {
      Bar& b = bars_[c];
      float peak = b.given;
      b.given = 0.0f;
      if (feed_) {
        const float fed = feed_->takePeak((uint32_t) c);
        if (fed > peak) peak = fed;
      }
      if (c >= channels_) continue;
      const Bar was = b;
      // A peak gathered over a gap longer than a few frames -- the editor was
      // hidden -- is old by now and has been falling since.
      float db = toDb(peak);
      if (step > 0.1f) db -= fall_ * (step - 0.1f);
      const float fallen = b.db - fall_ * step;
      b.db = (std::max)((std::max)(db, fallen), kFloorDb);
      if (b.db >= b.heldDb) {
        b.heldDb = b.db;
        b.heldFor = 0.0f;
      } else if ((b.heldFor += step) > hold_) {
        b.heldDb = (std::max)(b.db, b.heldDb - fall_ * step);
      }
      if (peak >= 1.0f) b.clipped = true;
      moved = moved || shown(was.db) != shown(b.db) || shown(was.heldDb) != shown(b.heldDb) ||
              was.clipped != b.clipped;
    }
    if (moved) repaint();
  }

  /** What bar `channel` reads now, in dBFS; kFloorDb for silence. */
  float levelDb(int channel) const { return inRange(channel) ? bars_[channel].db : kFloorDb; }
  /** The marked highest level of bar `channel`, in dBFS. */
  float peakDb(int channel) const { return inRange(channel) ? bars_[channel].heldDb : kFloorDb; }
  /** Whether channel `channel` has reached full scale since the last reset. */
  bool isClipped(int channel) const { return inRange(channel) && bars_[channel].clipped; }

  /** Put the clip lights out; what a click on the meter does. */
  void resetClip() {
    for (Bar& b : bars_) b.clipped = false;
    repaint();
  }

  void mouseDown(const MouseEvent&) override { resetClip(); }

  /** Read out as the loudest bar, in dBFS. */
  AccessibleInfo accessibleInfo() const override {
    AccessibleInfo info = baseInfo(AccessibleRole::ProgressBar);
    if (info.name.empty()) info.name = "Level";
    float loudest = kFloorDb;
    bool over = false;
    for (int c = 0; c < channels_; ++c) {
      loudest = (std::max)(loudest, bars_[c].db);
      over = over || bars_[c].clipped;
    }
    char text[48];
    if (loudest <= minDb_) std::snprintf(text, sizeof(text), "silent%s", over ? ", clipped" : "");
    else std::snprintf(text, sizeof(text), "%.0f dB%s", (double) loudest, over ? ", clipped" : "");
    info.value = text;
    info.hasRange = true;
    info.minValue = minDb_;
    info.maxValue = maxDb_;
    info.currentValue = (std::min)((std::max)(loudest, minDb_), maxDb_);
    return info;
  }

  /** The rectangle bar `channel` is drawn in, in local coordinates. Whole
   *  pixels across while there is room for them, so every bar is as sharp and
   *  as wide as the next. */
  Rect boundsForChannel(int channel) const {
    const Rect area = localBounds();
    if (!inRange(channel) || area.isEmpty()) return {};
    const float across = vertical_ ? area.w : area.h;
    const float n = (float) channels_;
    const float gap = channels_ > 1 ? (std::max)(1.0f, std::floor(across / n * 0.3f)) : 0.0f;
    float each = (across - gap * (n - 1.0f)) / n;
    if (each >= 1.0f) each = std::floor(each);
    if (each <= 0.0f) return {};
    const float start = std::floor((across - each * n - gap * (n - 1.0f)) * 0.5f);
    const float at = start + (float) channel * (each + gap);
    return vertical_ ? Rect(at, 0.0f, each, area.h) : Rect(0.0f, at, area.w, each);
  }

  void paint(Graphics& g) override {
    WidgetState st;
    st.enabled = isEnabled();
    for (int c = 0; c < channels_; ++c)
      lookAndFeel().drawLevelMeter(g, boundsForChannel(c), shown(bars_[c].db),
                                   hold_ > 0.0f ? shown(bars_[c].heldDb) : 0.0f, bars_[c].clipped,
                                   vertical_, st);
  }

private:
  struct Bar {
    float db = kFloorDb, heldDb = kFloorDb, heldFor = 0.0f, given = 0.0f;
    bool clipped = false;
  };

  bool inRange(int channel) const { return channel >= 0 && channel < channels_; }
  /** Where `db` falls on the bar, 0..1. */
  float shown(float db) const {
    const float v = (db - minDb_) / (maxDb_ - minDb_);
    return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
  }
  /** Held to +80 dB: an infinite sample pegs the bar, and it still falls. */
  static float toDb(float peak) {
    if (!(peak > 1e-7f)) return kFloorDb;
    return peak < 1e4f ? 20.0f * std::log10(peak) : 80.0f;
  }

  LevelFeed* feed_ = nullptr;
  Bar bars_[kMaxChannels];
  int channels_ = 2;
  bool vertical_ = true;
  float minDb_ = -60.0f, maxDb_ = 0.0f;
  float fall_ = 24.0f, hold_ = 1.5f;
};

} // namespace gfx
} // namespace sonore
