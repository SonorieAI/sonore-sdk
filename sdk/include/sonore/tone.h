// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the two tone controls every second plugin has, done once.
//
// A "Tone" knob is a tilt: one control that leans the whole spectrum, treble
// up and bass down or the reverse, pivoting on a frequency where nothing
// changes. FERRIC's tone control was exactly this and was written by hand,
// as every other one had been. It is an RBJ shelf pair from dsp.h with the
// right Q, and it is here so the right Q is chosen once: a shelf at Q = 0.71
// has no overshoot at the corner, which is what makes a tilt read 0 dB at its
// pivot instead of a bump there.
//
// Baxandall's 1952 bass/treble pair is the hi-fi tone stack, and here it is
// the NETWORK, not a pair of shelves drawn to look like it. The circuit is
// the symmetric feedback arrangement of his Wireless World article: an
// inverting amplifier whose input and feedback arms are the two halves of
// each pot, the bass pot bypassed by a capacitor across each half so it only
// divides at low frequencies, the treble pot coupled by a capacitor at each
// end so it only divides at high ones. With the wiper at the amplifier's
// virtual earth, each arm is an admittance from its end to the wiper, the
// arms of one side sum, and the gain is the ratio of the input side's sum to
// the feedback side's -- a rational function of s whose numerator and
// denominator are the two sides' polynomials multiplied out. That gives the
// response, and through the bilinear transform (its own derivation, in
// tonedetail::bilinear) the place on a pot that reads a number of decibels.
// The audio runs through the bilinear transform of the same four arms, each
// with the voltage of its own capacitor for a state, in double.
//
// Two properties fall out of the circuit rather than being designed in, and
// the test asks for both: with both pots centred the two sides are
// identical and the response is EXACTLY flat at every frequency; and moving
// a pot from one end to the other swaps the two sides, so cut is the exact
// mirror of boost, |H_cut| = 1/|H_boost|, which no shelf pair delivers.
//
// Included by dsp.h.
#pragma once
#ifndef SONORE_DSP_H_INCLUDED
#error "tone.h is part of dsp.h and needs what it includes first: include <sonore/dsp.h> instead."
#endif
#include <algorithm>
#include <cmath>
#include "audio.h"

namespace sonore {

namespace tonedetail {

/** Multiply two polynomials in ascending powers. `out` holds na + nb - 1. */
inline void polyMul(const double* a, int na, const double* b, int nb, double* out) {
  for (int i = 0; i < na + nb - 1; ++i) out[i] = 0.0;
  for (int i = 0; i < na; ++i)
    for (int j = 0; j < nb; ++j) out[i + j] += a[i] * b[j];
}

/**
 * Bilinear transform of an analogue rational function of order N -- `b` and
 * `a` in ascending powers of s -- into a digital one in ascending powers of
 * z^-1, normalised so az[0] = 1. s = c (1 - z^-1)/(1 + z^-1); each s^k is
 * c^k (1 - z^-1)^k (1 + z^-1)^(N-k), expanded by repeated multiplication
 * rather than from a table of binomials, so any order up to 8 works. With
 * warpHz > 0 the frequency c is chosen so that frequency lands exactly.
 */
inline void bilinear(int order, const double* b, const double* a, double fs, double warpHz,
                     double* bz, double* az) {
  const double pi = 3.14159265358979323846;
  double c = 2.0 * fs;
  if (warpHz > 0.0) {
    const double w = 2.0 * pi * warpHz;
    c = w / std::tan(w / (2.0 * fs));
  }
  double numAcc[9] = {0.0}, denAcc[9] = {0.0};
  const double minus[2] = {1.0, -1.0}, plus[2] = {1.0, 1.0};
  for (int k = 0; k <= order; ++k) {
    // (1 - z)^k (1 + z)^(N-k), ascending.
    double term[9] = {1.0};
    int len = 1;
    double scratch[9];
    for (int i = 0; i < k; ++i) { polyMul(term, len, minus, 2, scratch); ++len; for (int j = 0; j < len; ++j) term[j] = scratch[j]; }
    for (int i = 0; i < order - k; ++i) { polyMul(term, len, plus, 2, scratch); ++len; for (int j = 0; j < len; ++j) term[j] = scratch[j]; }
    const double ck = std::pow(c, (double) k);
    for (int j = 0; j <= order; ++j) {
      numAcc[j] += b[k] * ck * term[j];
      denAcc[j] += a[k] * ck * term[j];
    }
  }
  const double norm = std::fabs(denAcc[0]) > 1e-300 ? 1.0 / denAcc[0] : 1.0;
  for (int j = 0; j <= order; ++j) {
    bz[j] = numAcc[j] * norm;
    az[j] = denAcc[j] * norm;
  }
}

/** A capacitor's state, let go once it is too small to matter. Kept, a
 *  decaying tail went on into the float range's subnormals -- thousands of
 *  them after every stop -- which cost nothing here and slowed whatever
 *  processed this output next. */
inline double endTail(double z) { return std::fabs(z) >= 1e-30 ? z : 0.0; }

} // namespace tonedetail

/**
 * Tilt equaliser. +6 dB of tilt is +3 dB at the top of the spectrum and -3 dB
 * at the bottom, with the pivot untouched; negative tilts the other way.
 */
class TiltEq {
public:
  /** The rate in Hz; one of 1 or less, or NaN, is taken as 48000. The two
   *  shelves are designed again for it, pivot and tilt kept. */
  void setSampleRate(float sr) {
    sr_ = ::sonore::detail::usableSampleRate(sr);
    low_.setSampleRate(sr_);
    high_.setSampleRate(sr_);
    pivot_.setSampleRate(sr_ / (float) kUpdateEvery);
    tilt_.setSampleRate(sr_ / (float) kUpdateEvery);
    update();
  }
  /** The frequency that does not move. 1 kHz is the convention. Pivot and
   *  tilt glide once audio runs (see Glide), the shelves designed again every
   *  16 samples of it: in one sample, a turn of the tilt was a click. */
  void setPivot(float hz) { move(pivot_, clampf(hz, 50.0f, 10000.0f)); }
  /** Total tilt in dB, end to end: the extremes move by half of this each. */
  void setTilt(float db) { move(tilt_, clampf(db, -24.0f, 24.0f)); }
  /** Clear the two shelves' state and land the glides; the settings stay. */
  void reset() {
    low_.reset();
    high_.reset();
    pivot_.snap();
    tilt_.snap();
    counter_ = 0;
    moving_ = true;
    update();
  }

  /** [audio-thread] One sample through the low shelf and then the high one.
   *  Allocation-free. */
  inline float process(float x) {
    if (moving_ && --counter_ < 0) glide();
    return high_.process(low_.process(x));
  }

private:
  static constexpr int kUpdateEvery = 16;
  void move(Glide& control, float to) {
    control.set(to);
    if (!control.running) update();
    else if (control.now != control.target) moving_ = true;
  }
  void glide() {
    counter_ = kUpdateEvery - 1;
    pivot_.next();
    tilt_.next();
    update();
    moving_ = pivot_.now != pivot_.target || tilt_.now != tilt_.target;
  }
  void update() {
    low_.lowShelf(pivot_.now, 0.7071, -tilt_.now * 0.5);
    high_.highShelf(pivot_.now, 0.7071, tilt_.now * 0.5);
  }
  // Double: in float sections a 50 Hz pivot at 384 kHz moved itself by
  // 1.1 dB and the 20 Hz end by another 1.2 (see IirSection).
  IirSection low_, high_;
  float sr_ = 48000.0f;
  Glide pivot_{1000.0f, 1000.0f}, tilt_;
  int counter_ = 0;     // samples to the next design while they glide
  bool moving_ = true;  // a glide has somewhere to go, or has not begun
};

/**
 * The Baxandall network. Pots run 0..1 (cut .. boost, 0.5 flat);
 * setBass/setTreble take decibels and place the pot where the circuit's own
 * asymptote reaches them. The default parts give +/-21 dB of bass at DC with
 * a 145 Hz turnover and +/-14 dB of treble at the top, which is the classic
 * hi-fi range; a different flavour is a different set of parts.
 *
 * The pots glide once audio runs (see Glide), the network worked out again
 * every 16 samples of it: landed in one sample, a pot turned a little every
 * block stepped a bass note 19 times its natural bend at each.
 */
class Baxandall {
public:
  /** Ohms and farads. rIn and rFeedback are the fixed arms, rBass/rTreble
   *  the pots, cBass across each half of the bass pot, cTreble in series with
   *  each end of the treble pot, rTrebleEnd the stop that bounds the treble. */
  struct Components {
    /** Ohms: the input arm's fixed resistor. */
    float rIn = 10e3f, rFeedback = 10e3f; ///< ohms: the feedback arm's fixed resistor
    /** The bass pot's whole track, in ohms. */
    float rBass = 100e3f, cBass = 22e-9f; ///< farads, across each half of the bass pot
    /** The treble pot's whole track, in ohms. */
    float rTreble = 100e3f, cTreble = 4.7e-9f, /**< farads, at each end of the treble pot */ rTrebleEnd = 2.2e3f; ///< ohms in series with each treble arm, bounding its boost and cut
  };

  /** The rate in Hz; one of 1 or less, or NaN, is taken as 48000. The pots
   *  keep their positions, and setBass()/setTreble() placed them on the
   *  response at the rate of the time: set the rate first, or call those
   *  again after it, for the readings they promise. */
  void setSampleRate(float sr) {
    sr_ = ::sonore::detail::usableSampleRate(sr);
    bassGlide_.setSampleRate(sr_ / (float) kUpdateEvery);
    trebleGlide_.setSampleRate(sr_ / (float) kUpdateEvery);
    update();
  }
  /** Other parts: a different flavour of the same network. Nothing checks
   *  them, so give positive values. The pots keep their positions, which with
   *  other parts read other decibels: call setBass()/setTreble() again to
   *  keep a level. */
  void setComponents(const Components& c) {
    parts_ = c;
    update();
  }
  /** Pot positions, 0..1: cut, flat at 0.5, boost. */
  void setBassPot(float p) { bass_ = clampf(p, 0.0f, 1.0f); turn(bassGlide_, bass_); }
  /** The treble pot, 0..1 the same way. */
  void setTreblePot(float p) { treble_ = clampf(p, 0.0f, 1.0f); turn(trebleGlide_, treble_); }
  /** Decibels AT 30 Hz: the pot is placed by bisection on the filter's own
   *  response, so the number on the knob is what a meter reads at the bottom
   *  of the band rather than an asymptote the shelf never quite reaches. The
   *  response is monotone in the pot, which is what makes bisection exact. */
  void setBass(float db) { bass_ = seek(true, clampf(db, -30.0f, 30.0f), 30.0); turn(bassGlide_, bass_); }
  /** Decibels at 15 kHz, or at 0.47 of the sample rate where that is lower,
   *  the same way. At 16 kHz, 15 kHz is past Nyquist and folds to 1 kHz, where
   *  the treble pot moves 1 dB at the most: +3 dB ran it to its end stop. */
  void setTreble(float db) {
    treble_ = seek(false, clampf(db, -30.0f, 30.0f), (std::min)(15000.0, 0.47 * (double) sr_));
    turn(trebleGlide_, treble_);
  }
  /** The bass pot's position, 0..1 (0.5 flat): as set, or where setBass()
   *  placed it. */
  float bassPot() const { return bass_; }
  /** The treble pot's position, 0..1 (0.5 flat): as set, or where
   *  setTreble() placed it. */
  float treblePot() const { return treble_; }
  /** Clear the filter's state and land the pots; parts and pots stay. */
  void reset() {
    empty();
    bassGlide_.snap();
    trebleGlide_.snap();
    counter_ = 0;
    moving_ = true;
    update();
  }

  /** [audio-thread] One sample through the network, in double.
   *  Allocation-free. A non-finite result comes out as 0, and the state drops
   *  the NaN, so the next finite input is filtered normally. */
  inline float process(float x) {
    if (moving_ && --counter_ < 0) glide();
    // The amplifier holds the wiper at ground, so what the input's two arms
    // take is what the output has to drive through the other two.
    const double in = x;
    const double y = through_ * in - (bassIn_.k * bassIn_.held + trebleIn_.k * trebleIn_.held) +
                     (bassOut_.k * bassOut_.held + trebleOut_.k * trebleOut_.held);
    // One NaN or infinity would stay in the capacitors for good.
    if (!std::isfinite(y)) {
      empty();
      return 0.0f;
    }
    bassIn_.step(in);
    trebleIn_.step(in);
    bassOut_.step(y);
    trebleOut_.step(y);
    return (float) y;
  }

  /** |H(jw)| of the circuit in dB at the pots' settings, from the same
   *  polynomials the digital filter comes from. */
  double analogMagnitudeDb(double hz) const {
    const double w = 2.0 * 3.14159265358979323846 * hz;
    double nr = 0.0, ni = 0.0, dr = 0.0, di = 0.0;
    // (jw)^k: k even -> real (+/-), odd -> imaginary (+/-).
    double p = 1.0;
    for (int k = 0; k <= 4; ++k) {
      switch (k & 3) {
        case 0: nr += sb_[k] * p; dr += sa_[k] * p; break;
        case 1: ni += sb_[k] * p; di += sa_[k] * p; break;
        case 2: nr -= sb_[k] * p; dr -= sa_[k] * p; break;
        default: ni -= sb_[k] * p; di -= sa_[k] * p; break;
      }
      p *= w;
    }
    const double mag = std::sqrt((nr * nr + ni * ni) / (dr * dr + di * di));
    return 20.0 * std::log10(mag > 1e-12 ? mag : 1e-12);
  }

private:
  /** One of the four arms between the wiper and an end of the network, each
   *  with one capacitor. Its state is that capacitor's voltage, which a turn
   *  of a pot leaves as it is, so a pot may jump while it plays. One filter
   *  of the fourth order remembers sums made with the coefficients of the
   *  moment, and played them out through the new ones: 40 times full scale
   *  from full bass to flat. */
  struct Arm {
    /** The voltage in the capacitor, half a sample on. */
    double held = 0.0;
    double k = 0.0;           ///< what `held` takes off the arm's current
    double f = 0.0, e = 1.0;  ///< the next `held`: f of the arm's voltage and e of this one
    /** `r` in series with the capacitor across `half`; g is the capacitor's
     *  conductance at this rate, 2 fs C. Returns the arm's own. */
    double setBass(double r, double half, double g) {
      const double d = r + half + g * r * half; // r may be 0, and is not divided by
      k = g * half / d;
      f = 2.0 * half / d;
      e = 2.0 * g * r * half / d - 1.0;
      return (1.0 + g * half) / d;
    }
    /** `r` in series with the capacitor. */
    double setTreble(double r, double g) {
      k = g / (1.0 + g * r);
      f = 2.0 / (1.0 + g * r);
      e = 1.0 - f;
      return k;
    }
    void step(double volts) { held = tonedetail::endTail(f * volts + e * held); }
  };

  /** The pot position at which the FILTER reads `db` at `hz`, by bisection
   *  (the other pot held where it is). On the digital response, not the
   *  analogue one: the bilinear transform squeezes the top octave toward
   *  Nyquist, so a pot placed on the circuit read +10.98 for +10 at 15 kHz
   *  at 44.1 kHz and +10.05 at 192. Prewarping at 15 kHz would fix the top
   *  and move the bass turnover by 0.59 at 44.1, so it is the placement that
   *  answers to the digital filter instead. */
  float seek(bool bassPot, float db, double hz) {
    const float keepBass = bass_, keepTreble = treble_;
    double lo = 0.0, hi = 1.0;
    double b[5], a[5];
    for (int i = 0; i < 40; ++i) {
      const double mid = 0.5 * (lo + hi);
      if (bassPot) bass_ = (float) mid; else treble_ = (float) mid;
      buildAnalog();
      tonedetail::bilinear(4, sb_, sa_, (double) sr_, 0.0, b, a);
      if (digitalMagnitudeDb(b, a, hz) < (double) db) lo = mid; else hi = mid;
    }
    bass_ = keepBass;
    treble_ = keepTreble;
    return (float) (0.5 * (lo + hi));
  }

  static constexpr int kUpdateEvery = 16;
  void empty() {
    for (Arm* arm : {&bassIn_, &trebleIn_, &bassOut_, &trebleOut_}) arm->held = 0.0;
  }
  void turn(Glide& pot, float to) {
    pot.set(to);
    if (!pot.running) {
      update();
      return;
    }
    buildAnalog();
    if (pot.now != pot.target) moving_ = true;
  }
  void glide() {
    counter_ = kUpdateEvery - 1;
    bassGlide_.next();
    trebleGlide_.next();
    placeArms();
    moving_ = bassGlide_.now != bassGlide_.target || trebleGlide_.now != trebleGlide_.target;
  }
  void update() {
    buildAnalog();
    placeArms();
  }
  void placeArms() {
    const float bass = bassGlide_.now, treble = trebleGlide_.now;
    // The bilinear transform of the same circuit, a capacitor at a time.
    const double gB = 2.0 * (double) sr_ * parts_.cBass, gT = 2.0 * (double) sr_ * parts_.cTreble;
    const double gIn = bassIn_.setBass(parts_.rIn, bassHalf(bass, true), gB) +
                       trebleIn_.setTreble(parts_.rTrebleEnd + (1.0 - treble) * parts_.rTreble, gT);
    const double gOut = bassOut_.setBass(parts_.rFeedback, bassHalf(bass, false), gB) +
                        trebleOut_.setTreble(parts_.rTrebleEnd + (double) treble * parts_.rTreble, gT);
    // The amplifier inverts; a tone control in a plugin should not.
    through_ = gIn / gOut;
    for (Arm* arm : {&bassIn_, &trebleIn_, &bassOut_, &trebleOut_}) arm->k /= gOut;
  }

  /** Ohms of the bass pot between the wiper and its input end, or its
   *  output's. Neither half reaches 0: a ten-thousandth of the track is left,
   *  as a real pot leaves it (0.01 dB at the end stops). At 0 the capacitor
   *  across that half drops out of the circuit, which the bilinear transform
   *  turns into a pole exactly on z = -1: a turn of the knob to its stop left
   *  a tone at half the sample rate, up to +5 dBFS, that never died. */
  double bassHalf(float pot, bool input) const {
    return (std::max)(input ? 1.0 - (double) pot : (double) pot, 1e-4) * parts_.rBass;
  }

  /** |H(e^jw)| in dB of fourth-order coefficients, at `hz` and this rate. */
  double digitalMagnitudeDb(const double* b, const double* a, double hz) const {
    const double w = 2.0 * 3.14159265358979323846 * hz / (double) sr_;
    double nr = 0.0, ni = 0.0, dr = 0.0, di = 0.0;
    for (int k = 0; k <= 4; ++k) {
      const double c = std::cos(w * k), s = -std::sin(w * k); // z^-k
      nr += b[k] * c;
      ni += b[k] * s;
      dr += a[k] * c;
      di += a[k] * s;
    }
    const double mag = std::sqrt((nr * nr + ni * ni) / (dr * dr + di * di));
    return 20.0 * std::log10(mag > 1e-12 ? mag : 1e-12);
  }

  void buildAnalog() {
    const double rIn = parts_.rIn, rFb = parts_.rFeedback, cB = parts_.cBass;
    const double rT = parts_.rTreble, cT = parts_.cTreble, rE = parts_.rTrebleEnd;
    // Pot halves. Position 1 puts the wiper at the input end: the input arm
    // is short (R_u = 0) and the feedback arm long, which is boost.
    const double rU = bassHalf(bass_, true), rL = bassHalf(bass_, false);
    const double rTu = (1.0 - treble_) * rT, rTl = treble_ * rT;
    // Each arm as numerator/denominator in s. Bass: 1/(R + R_half || 1/sC)
    // = (1 + s R_half C)/(R + R_half + s R R_half C). Treble: sC/(1 + sC(R_e + R_half)).
    const double nbIn[2] = {1.0, rU * cB}, dbIn[2] = {rIn + rU, rIn * rU * cB};
    const double nbOut[2] = {1.0, rL * cB}, dbOut[2] = {rFb + rL, rFb * rL * cB};
    const double ntIn[2] = {0.0, cT}, dtIn[2] = {1.0, cT * (rE + rTu)};
    const double ntOut[2] = {0.0, cT}, dtOut[2] = {1.0, cT * (rE + rTl)};
    // Y_in = (nbIn dtIn + ntIn dbIn) / (dbIn dtIn), Y_out likewise;
    // H = Y_in / Y_out = (numIn * denOut) / (denIn * numOut).
    double t1[3], t2[3], numIn[3], denIn[3], numOut[3], denOut[3];
    tonedetail::polyMul(nbIn, 2, dtIn, 2, t1);
    tonedetail::polyMul(ntIn, 2, dbIn, 2, t2);
    for (int i = 0; i < 3; ++i) numIn[i] = t1[i] + t2[i];
    tonedetail::polyMul(dbIn, 2, dtIn, 2, denIn);
    tonedetail::polyMul(nbOut, 2, dtOut, 2, t1);
    tonedetail::polyMul(ntOut, 2, dbOut, 2, t2);
    for (int i = 0; i < 3; ++i) numOut[i] = t1[i] + t2[i];
    tonedetail::polyMul(dbOut, 2, dtOut, 2, denOut);
    tonedetail::polyMul(numIn, 3, denOut, 3, sb_);
    tonedetail::polyMul(denIn, 3, numOut, 3, sa_);
  }

  Components parts_{};
  float sr_ = 48000.0f, bass_ = 0.5f, treble_ = 0.5f; // the pots as set
  Glide bassGlide_{0.5f, 0.5f}, trebleGlide_{0.5f, 0.5f}; // ...and on their way there
  int counter_ = 0;     // samples to the next design while they glide
  bool moving_ = true;  // a glide has somewhere to go, or has not begun
  double sb_[5]{}, sa_[5]{};
  Arm bassIn_, trebleIn_, bassOut_, trebleOut_;
  double through_ = 1.0;
};

} // namespace sonore
