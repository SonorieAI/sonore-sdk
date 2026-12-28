// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a Pultec-style passive program equaliser.
//
// WHAT THIS IS, stated honestly: the CONTROL TOPOLOGY and curve family of
// the classic passive program EQ (EQP-1A pattern) -- independent boost and
// cut at one selected low frequency, a broad bell up top with a bandwidth
// control, a separate high shelf cut -- with the curves built from this
// SDK's matched biquads. It is NOT a component-level simulation of any
// specific unit: that would need the unit's schematic values through
// circuit.h. What it keeps is the behaviour that makes the topology worth
// having, each part documented in published measurements of the originals:
//
//   * BOOST AND CUT AT ONCE (the "Pultec trick"): the cut network's corner
//     sits about two octaves above the boost's and is shallower when the
//     boost loads it, so full boost + full cut leaves a net low shelf, a
//     dip in the low mids just above it, and a flat top. Neither knob alone
//     can make that shape.
//   * The boost is a second-order shelf into its corner; the cut is first
//     order. Different orders are WHY their sum is not zero.
//   * The high boost is a bell whose gain grows as its bandwidth narrows
//     (sharp reaches +18 dB, broad +10), which is how the original's
//     coupled bandwidth/boost network behaved.
//   * Frequencies snap to the front-panel positions (20/30/60/100 low;
//     3/4/5/8/10/12/16 k bell; 5/10/20 k atten), because "60 Hz" on this
//     kind of EQ is a switch, not a pot.
//
// Coefficients are recomputed on the setter, not per sample: a program
// EQ's switches are set, not swept. Smooth outside if you automate it.
//
// Included by dsp.h.
#pragma once
#ifndef SONORE_DSP_H_INCLUDED
#error "passive_eq.h is part of dsp.h and needs what it includes first: include <sonore/dsp.h> instead."
#endif
#include <cmath>
#include "audio.h"

namespace sonore {

/**
 * A passive program equaliser in the EQP-1A pattern: low boost and low cut
 * at one switched frequency (both at once give the dip-and-shelf "trick"),
 * a high bell with a bandwidth control, and a high shelf cut. The control
 * topology and curve family, not a component simulation of a unit (see the
 * file comment).
 *
 * One channel, per sample. Call setSampleRate() in prepare(). The amounts
 * are 0..1 of each section's full range; the frequencies snap to the front
 * panel's switch positions. The setters and process() run on the audio
 * thread. Every control glides once audio runs (see Glide), a switch as well
 * as a knob, with the four sections designed again every 16 samples of it:
 * in one sample a boost was a click 12 dB under full scale.
 */
class PassiveEq {
public:
  /** The rate in Hz (1 or less means 48 kHz), and all four sections designed
   *  for it from the current settings. Call it before process(). No
   *  allocation. */
  void setSampleRate(float sr) {
    sr_ = ::sonore::detail::usableSampleRate(sr);
    for (IirSection* f : {&lowBoost_, &lowCut_, &highBoost_, &highCut_}) f->setSampleRate(sr_);
    for (Glide& g : at_) g.setSampleRate(sr_ / (float) kUpdateEvery);
    update();
  }
  /** Low section frequency: snaps to 20 / 30 / 60 / 100 Hz. */
  void setLowFrequency(float hz) { move(kLow, snap(hz, kLowHz, 4)); }
  /** Low boost, 0..1 (full is +13.5 dB). */
  void setLowBoost(float amount) { move(kLowBoost, clampf(amount, 0.0f, 1.0f)); }
  /** Low cut, 0..1 (full is -17.5 dB alone; less when the boost loads it). */
  void setLowCut(float amount) { move(kLowCut, clampf(amount, 0.0f, 1.0f)); }
  /** Bell frequency: snaps to 3 / 4 / 5 / 8 / 10 / 12 / 16 kHz. */
  void setHighFrequency(float hz) { move(kHigh, snap(hz, kHighHz, 7)); }
  /** High boost, 0..1. */
  void setHighBoost(float amount) { move(kHighBoost, clampf(amount, 0.0f, 1.0f)); }
  /** 0 broad .. 1 sharp. Sharp boosts further, as the original's did. */
  void setBandwidth(float sharp) { move(kSharp, clampf(sharp, 0.0f, 1.0f)); }
  /** Atten shelf frequency: snaps to 5 / 10 / 20 kHz. */
  void setHighCutFrequency(float hz) { move(kAtten, snap(hz, kAttenHz, 3)); }
  /** High cut, 0..1 (full is -16 dB). */
  void setHighCut(float amount) { move(kHighCut, clampf(amount, 0.0f, 1.0f)); }

  /** Clear the four sections' state and land the glides; the settings are
   *  kept. */
  void reset() {
    for (IirSection* f : {&lowBoost_, &lowCut_, &highBoost_, &highCut_}) f->reset();
    for (Glide& g : at_) g.snap();
    counter_ = 0;
    moving_ = true;
    update();
  }

  /** [audio-thread] One sample through low boost, low cut, high bell and
   *  high cut, in that order. No allocation. */
  inline float process(float x) {
    if (moving_ && --counter_ < 0) glide();
    x = lowBoost_.process(x);
    x = lowCut_.process(x);
    x = highBoost_.process(x);
    return highCut_.process(x);
  }

private:
  static constexpr float kLowHz[4] = {20.0f, 30.0f, 60.0f, 100.0f};
  static constexpr float kHighHz[7] = {3000.0f, 4000.0f, 5000.0f, 8000.0f, 10000.0f, 12000.0f, 16000.0f};
  static constexpr float kAttenHz[3] = {5000.0f, 10000.0f, 20000.0f};
  static constexpr int kUpdateEvery = 16;
  enum Control { kLow, kLowBoost, kLowCut, kHigh, kHighBoost, kSharp, kAtten, kHighCut, kControls };

  static float snap(float hz, const float* table, int n) {
    float best = table[0];
    for (int i = 1; i < n; ++i)
      if (std::fabs(std::log(hz / table[i])) < std::fabs(std::log(hz / best))) best = table[i];
    return best;
  }

  void move(Control c, float to) {
    at_[c].set(to);
    if (at_[c].now != at_[c].target) moving_ = true;
    else if (!at_[c].running) update();
  }
  void glide() {
    counter_ = kUpdateEvery - 1;
    moving_ = false;
    for (Glide& g : at_)
      if (g.next() != g.target) moving_ = true;
    update();
  }

  void update() {
    const float lowHz = at_[kLow].now, lowBoost01 = at_[kLowBoost].now, lowCut01 = at_[kLowCut].now;
    const float highHz = at_[kHigh].now, highBoost01 = at_[kHighBoost].now, sharp = at_[kSharp].now;
    // Low boost: a second-order shelf, corner a third of an octave above
    // the dial (the originals read low), gently resonant.
    const float boostDb = 13.5f * lowBoost01;
    designShelf(lowBoost_, eqdetail::Shape::LowShelf, lowHz * 1.3f, 0.6f, boostDb);
    // Low cut: FIRST order, two octaves up, and shallower as the boost
    // loads the network -- the interaction that makes the trick.
    const float cutDb = -17.5f * lowCut01 * (1.0f - 0.55f * lowBoost01);
    firstOrderLowShelf(lowCut_, lowHz * 4.0f, cutDb);
    // High bell: sharp narrows AND boosts further.
    const float q = 0.35f * std::pow(2.2f / 0.35f, sharp);
    const float bellDb = (10.0f + 8.0f * sharp) * highBoost01;
    designShelf(highBoost_, eqdetail::Shape::Bell, highHz, q, bellDb);
    // High atten: a first-order shelf hinging below its dial frequency.
    firstOrderHighShelf(highCut_, at_[kAtten].now * 0.7f, -16.0f * at_[kHighCut].now);
  }

  void designShelf(IirSection& f, eqdetail::Shape shape, float hz, float q, float gainDb) {
    if (std::fabs(gainDb) < 0.01f || hz >= sr_ * 0.47f) { f.setCoefficients(1.0, 0.0, 0.0, 0.0, 0.0); return; }
    // Where the matched design has no solution, the cookbook -- not unity,
    // which is a boost the user dialled in and silently does not get.
    eqdetail::designBand(f, shape, hz, q, gainDb, sr_);
  }
  /** The bilinear transform's s = c (z - 1) / (z + 1), with c chosen so the
   *  corner w lands at w digitally too. The plain c = 2 fs squeezes the whole
   *  analog axis into Nyquist and pulls every corner down -- the 20 kHz
   *  atten's 14 kHz hinge sat near 11 kHz at 44.1 kHz, where the 96 kHz build
   *  had it at 13. */
  double bilinearConstant(double w) const { return w / std::tan(w / (2.0 * (double) sr_)); }
  /** H(s) = (s + w*sqrt(G)) / (s + w/sqrt(G)): LF gain G, HF unity. In
   *  double, like every section here: the low cut hinges at 80 Hz, and in
   *  float c - w cancelled to a few digits at 192 kHz. */
  void firstOrderLowShelf(IirSection& f, float hz, float gainDb) {
    if (std::fabs(gainDb) < 0.01f) { f.setCoefficients(1.0, 0.0, 0.0, 0.0, 0.0); return; }
    const double g = std::sqrt(std::pow(10.0, (double) gainDb / 20.0));
    const double w = 2.0 * 3.14159265358979323846 * (double) clampf(hz, 1.0f, sr_ * 0.45f);
    const double c = bilinearConstant(w);
    const double b0 = c + w * g, b1 = -c + w * g;
    const double a0 = c + w / g, a1 = -c + w / g;
    f.setCoefficients(b0 / a0, b1 / a0, 0.0, a1 / a0, 0.0);
  }
  /** H(s) = (G s + w) / (s + w): HF gain G, LF unity. */
  void firstOrderHighShelf(IirSection& f, float hz, float gainDb) {
    if (std::fabs(gainDb) < 0.01f) { f.setCoefficients(1.0, 0.0, 0.0, 0.0, 0.0); return; }
    const double g = std::pow(10.0, (double) gainDb / 20.0);
    const double w = 2.0 * 3.14159265358979323846 * (double) clampf(hz, 1.0f, sr_ * 0.45f);
    const double c = bilinearConstant(w);
    const double b0 = g * c + w, b1 = -g * c + w;
    const double a0 = c + w, a1 = -c + w;
    f.setCoefficients(b0 / a0, b1 / a0, 0.0, a1 / a0, 0.0);
  }

  IirSection lowBoost_, lowCut_, highBoost_, highCut_;
  float sr_ = 48000.0f;
  Glide at_[kControls] = {{60.0f, 60.0f}, {}, {}, {8000.0f, 8000.0f}, {}, {0.5f, 0.5f}, {10000.0f, 10000.0f}, {}};
  int counter_ = 0;    // samples to the next design while they glide
  bool moving_ = true; // a glide has somewhere to go, or has not begun
};

} // namespace sonore
