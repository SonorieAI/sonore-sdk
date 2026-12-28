// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the DSP toolkit. Header-only, allocation-free, dependency-free
// (only <cmath>): the building blocks generated plugins are written against.
//
// The SAME source compiles to WebAssembly for the live browser preview and into
// the shipped native binary, which is what makes the preview bit-identical to
// the product. That constraint is why nothing here allocates, locks, or does IO
// after prepare(): a block that isn't real-time safe in a DAW isn't real-time
// safe in an AudioWorklet either.
//
// Everything is `sonore::` (filters, dynamics, modulation, voices). This is our
// own implementation of standard, published DSP (RBJ's EQ cookbook, Simper's
// TPT structures, polyBLEP, Schroeder/Moorer reverb topology): textbook maths,
// written here from the maths rather than adapted from any framework's source.
#pragma once
#include <cmath>
#include <cstdint>
#include <type_traits>
#include <utility>
#include "special.h" // fastmath, which the oscillator uses per sample
#include "audio.h"
#include "interpolation.h"

namespace sonore {

// kPi / kTwoPi live in audio.h (see the note there).

/** x held to [lo, hi], and a NaN to lo.
 *
 *  A NaN fails both comparisons of the obvious clamp and came through it
 *  untouched, into every setter that clamps its argument. A NaN frequency
 *  became a NaN phase increment, and a phase that has taken a NaN never
 *  wraps back: the oscillator, the LFOs, the FM and hard-sync oscillators
 *  put out NaN for good, after the next good setting too, and the chorus,
 *  the delay's modulation and the plate read their shortest delay from then
 *  on. Every value in a clamp's range is one its caller accepts, so the
 *  bottom of it is where a NaN setting lands. Any other x clamps as before,
 *  to the bit. */
inline float clampf(float x, float lo, float hi) { return x >= lo ? (x > hi ? hi : x) : lo; }
/** Decibels to a linear amplitude gain: 0 dB is 1, -6.02 dB is 0.5. No
 *  floor: minus infinity gives 0, and a large negative number a tiny gain
 *  that is not silence -- dbToGainFloor() maps a floor to exactly 0. */
inline float dbToGain(float db) { return std::pow(10.0f, db * 0.05f); }
/** A linear amplitude gain to decibels. Anything at or below 1e-9 reads
 *  -180 dB: zero, a NaN, and a NEGATIVE gain too, so pass a magnitude.
 *  gainToDbFloor() is the one a meter wants. */
inline float gainToDb(float g) { return 20.0f * std::log10(g > 1e-9f ? g : 1e-9f); }

/** Decibels with an explicit FLOOR, and silence reported as that floor rather
 *  than as -180. A meter that reads "-180 dB" when a track is muted is a
 *  meter that has to be special-cased by whoever draws it; saying "-100"
 *  once, here, means every caller can scale linearly from it. */
inline float gainToDbFloor(float g, float floorDb = -100.0f) {
  const float db = gainToDb(g);
  return db < floorDb ? floorDb : db;
}

/** Its inverse: the floor maps back to true silence, not to a tiny gain that
 *  would leave a muted signal audible on a big system. */
inline float dbToGainFloor(float db, float floorDb = -100.0f) {
  return db <= floorDb ? 0.0f : dbToGain(db);
}
/** a + (b - a) t: `a` at t = 0, `b` at t = 1. `t` is not clamped, so a
 *  value outside 0..1 extrapolates. */
inline float lerp(float a, float b, float t) { return a + (b - a) * t; }

// flushDenormal, piT, twoPiT, clampT and flushDenormalT are in audio.h: the
// headers that stand without this one use them too.

/** The ladder's and the saturators' tanh: fastmath::tanhApprox for a float
 *  (good to the float's own noise floor, and cheap), std::tanh for a double
 *  (an approximation good to 1e-7 has no place in a double path). */
inline float tanhApproxT(float x) { return fastmath::tanhApprox(x); }
/** std::tanh in double; see the float overload. */
inline double tanhApproxT(double x) { return std::tanh(x); }

/** sin(2 pi x) of a phase in turns: fastmath::sinTurns for a float, the
 *  library sine for a double. */
inline float sinTurnsT(float x) { return fastmath::sinTurns(x); }
/** sin(2 pi x) in double; see the float overload. */
inline double sinTurnsT(double x) { return std::sin(6.28318530717958647692 * (x - std::floor(x + 0.5))); }

/** dbToGain() and gainToDb() in either precision. */
inline float dbToGainT(float db) { return dbToGain(db); }
/** dbToGain() in double. */
inline double dbToGainT(double db) { return std::pow(10.0, db * 0.05); }
/** gainToDb() for a float. */
inline float gainToDbT(float g) { return gainToDb(g); }
/** gainToDb() in double, with the same -180 dB floor. */
inline double gainToDbT(double g) { return 20.0 * std::log10(g > 1e-9 ? g : 1e-9); }

// ── Waveshaping ──────────────────────────────────────────────────────────────

/** x / (1 + |x|): unity slope at zero, approaching +-1 without reaching it.
 *  The cheapest smooth curve here, and a softer one than tanh: 1 in gives
 *  0.5 where tanhClip() gives 0.76. Symmetric, so odd harmonics only. */
inline float softClip(float x) { return x / (1.0f + std::fabs(x)); }
/** std::tanh: unity slope at zero, saturating to +-1. The standard curve;
 *  per sample in many voices, fastmath::tanhApprox in special.h is the
 *  cheaper one. */
inline float tanhClip(float x) { return std::tanh(x); }
/** x held to [-1, 1]: a hard corner at full scale, whose harmonics reach
 *  much higher, and alias more, than the smooth curves'. A NaN comes out
 *  as -1, as clampf() sends it to the bottom of the range. */
inline float hardClip(float x) { return clampf(x, -1.0f, 1.0f); }

/** Cubic soft saturation with drive (1 = clean-ish, higher = grittier):
 *  `1.5y - 0.5y^3` of y = x * drive held to [-1, 1], the textbook cubic
 *  soft clipper scaled to unity peak. Slope 1.5 at zero, 0 at |y| = 1,
 *  where it reaches +-1 and stays: monotonic, so more drive is never
 *  quieter. The hold was at +-1.5, past the peak: from |y| = 1 to 1.5 the
 *  curve fell back to 0.5625 and held there, so a harder drive came out
 *  quieter. A NaN comes out as -1, as clampf() sends it to the bottom. */
inline float cubic(float x, float drive) {
  const float y = clampf(x * drive, -1.0f, 1.0f);
  return 1.5f * y - 0.5f * y * y * y;
}

/** Asymmetric shape: produces EVEN harmonics (tube-like) where the symmetric
 *  shapers above give odd ones only. `bias` in roughly 0..0.5. */
inline float asymmetric(float x, float bias) {
  const float b = x + bias;
  return std::tanh(b) - std::tanh(bias);
}

// ── Smoothing ────────────────────────────────────────────────────────────────

/** One-pole parameter smoother: wrap user-facing controls to kill zipper noise.
 *  Every control that reaches a coefficient should go through one of these. */
template <typename T>
class SmoothT {
public:
  /** The time constant, `ms` milliseconds (floored at 0.01) at `sampleRate`
   *  Hz (48 kHz if not above 1: a negative rate made the pole above 1, and
   *  the value ran away from its target): a step is 63% of the way there
   *  after `ms`, 99% after 4.6 times it. Before setup() there is no lag at
   *  all: next() returns its target. */
  void setup(T sampleRate, T ms = T(8.0)) {
    const T sr = ::sonore::detail::usableSampleRate(sampleRate);
    a_ = std::exp(-T(1.0) / (T(0.001) * (ms > T(0.01) ? ms : T(0.01)) * sr));
  }
  /** Jump to `v` with no glide. The value starts at 0, so a control that is
   *  not snapped in prepare() or reset() sweeps up from silence. */
  void snap(T v) { z_ = v; }
  /** One sample's step toward `target`; returns the smoothed value. Call
   *  once per sample, with the control's current value. */
  inline T next(T target) {
    // The STORED value is flushed, not only the one returned: settling on
    // zero, the raw state decayed through the subnormal range for thousands
    // of samples, each one slow arithmetic on a thread without flush-to-zero.
    z_ = flushDenormalT(target + a_ * (z_ - target));
    return z_;
  }
  /** The value next() last returned, or snap() set, without stepping. */
  T value() const { return z_; }

private:
  T a_ = T(0.0), z_ = T(0.0);
};

/** Smooth in float, the form every plugin written before the templates
 *  uses; SmoothT<double> is the same processor in double. */
using Smooth = SmoothT<float>;

namespace dspdetail {
/** `n` samples rounded down and held to lowest .. most, NaN the lowest.
 *  Casting a float no int holds is undefined, and a time in ms that was not
 *  a number came out of it as anything. */
template <typename T>
inline int heldSamples(T n, int lowest, int most) {
  return n > (T) lowest ? (n < (T) most ? (int) n : most) : lowest;
}
/** A sample rate as a processor that counts or sizes in samples takes it:
 *  1 or less, or not a number, is 48 kHz, and past 10 MHz -- infinity too --
 *  is 10 MHz. Infinity cast to an int indexed a table at INT_MIN, and sized
 *  a buffer that never finished allocating. */
inline float heldRate(float sr) { return sr > 1.0f ? (sr < 1e7f ? sr : 1e7f) : 48000.0f; }

/**
 * What a feedback loop keeps while the length of its delay is thrown back and
 * forth.
 *
 * A delay made longer plays again what it had already played, which is energy
 * from nowhere. Once, nobody hears it. A length that jumps up and down many
 * times a second does it over and over, in step with the loop, and the tail
 * grew where it should have died: by up to 17 dB a second in the FDN, more
 * than a decay of 4 s takes off. So turning back again and again is paid for,
 * with up to a third of the loop's gain. A knob turned, a jump and a jump
 * back, a slow LFO: none of them costs anything.
 */
class LoopUnrest {
public:
  /** The rate, and how long a turn is remembered: more than one in about that
   *  time costs. */
  void setSampleRate(float sr, float seconds) {
    decay_ = seconds * sr > 1.0f ? 1.0f / (seconds * sr) : 1.0f;
    ease_ = 0.016f * sr > 1.0f ? 1.0f / (0.016f * sr) : 1.0f; // eased: this is a gain in the loop
  }
  void reset() { came_ = turns_ = held_ = 0.0f; }
  /** The length moves by `step`, signed: 1 is as far as a move counts. With
   *  `add` the steps one way are summed; without, the largest of them stands. */
  void move(float step, bool add) {
    if (step * came_ < 0.0f) {
      const float reach = std::fabs(came_);
      turns_ += reach < 1.0f ? reach : 1.0f;
      if (turns_ > 3.0f) turns_ = 3.0f;
      came_ = 0.0f;
    }
    if (add) came_ += step;
    else if (std::fabs(step) > std::fabs(came_)) came_ = step;
  }
  /** Whether next() has anything to say but 1. */
  bool any() const { return turns_ > 0.0f || held_ > 0.0f; }
  /** The gain for this sample's feedback. Once per sample while any(). */
  float next() {
    turns_ -= turns_ * decay_;
    if (turns_ < 1e-3f) turns_ = 0.0f;
    const float over = turns_ > 1.0f ? (turns_ < 2.0f ? turns_ - 1.0f : 1.0f) : 0.0f;
    held_ += (over - held_) * ease_;
    if (over == 0.0f && held_ < 1e-6f) held_ = 0.0f;
    return 1.0f - held_ * (1.0f / 3.0f);
  }

private:
  float came_ = 0.0f, turns_ = 0.0f, held_ = 0.0f, decay_ = 1.0f / 24000.0f, ease_ = 1.0f / 768.0f;
};
} // namespace dspdetail

/**
 * A control that GLIDES to a new value once audio is running, and lands at
 * once before it is (or after snap()).
 *
 * Smooth needs its caller to remember to snap it at the start; this one
 * knows. A plugin sets its knobs, then processes: those first values are a
 * setting, not a movement, and land. After that every change is a movement,
 * and a gain that moves in one sample is a click -- a compressor's makeup,
 * input or threshold automated stepped the output up to 8.6 times its
 * largest natural step. reset() on the owner should snap() it.
 */
template <typename T>
struct GlideT {
  /** The glide's length against the rate it runs at; 10 ms by default. */
  void setSampleRate(T sr, T ms = T(10.0)) {
    const T n = T(0.001) * (ms > T(0.1) ? ms : T(0.1)) * ::sonore::detail::usableSampleRate(sr);
    k = T(1.0) - std::exp(-T(1.0) / n);
  }
  /** A new target. Before the first next(), or after snap(), the value
   *  lands on it at once; after that next() glides to it. One that is not a
   *  finite number is no setting, and the last one stands: a makeup gain
   *  that was NaN or infinite for one block never came back out of the
   *  glide, and the compressor was silent until it was reset. */
  void set(T v) {
    if (!std::isfinite(v)) return;
    target = v;
    if (!running) now = v;
  }
  /** Land on the target now, and take the next set() as a setting again,
   *  not a movement: what the owner's reset() calls. */
  void snap() {
    now = target;
    running = false;
  }
  /** One sample's step toward the target; returns the value. Within a
   *  millionth of the target (relative) it lands exactly, so a finished glide
   *  costs one comparison. Call once per sample. */
  inline T next() {
    running = true;
    if (now != target) {
      // A float stops moving well before a millionth: 5e-4 short of -30 dB at
      // 48 kHz, for good, and a compressor paid for the glide until its reset.
      // From there it goes on by the smallest step there is. Not the rest at
      // once: that is half a sample on a vibrato's 3600, a click.
      const T was = now;
      now += (target - now) * k;
      if (now == was) now = std::nextafter(now, target);
      if (std::fabs(target - now) <= T(1e-6) * (T(1.0) + std::fabs(target))) now = target;
    }
    return now;
  }
  ///@{
  /** The value next() last returned, where it is going, and the fraction of
   *  the remaining distance covered per sample (set by setSampleRate()).
   *  Public so a Glide can be brace-initialised as `{now, target}`; read
   *  them, but change them through set() and snap(). */
  T now = T(0.0), target = T(0.0), k = T(0.00208116); // 10 ms at 48 kHz
  ///@}
  /** next() has run since construction or the last snap(), so set() glides
   *  rather than lands. */
  bool running = false;
};

/** Glide in float, the form every plugin written before the templates
 *  uses; GlideT<double> is the same processor in double. */
using Glide = GlideT<float>;

/**
 * A ramp that is straight in DECIBELS, and that arrives.
 *
 * Smooth is a one-pole: it approaches its target and never reaches it, which
 * is exactly right for a knob somebody is turning and wrong for a fade. Two
 * things go wrong with the obvious alternative, a straight line in amplitude:
 *
 *   It never finishes either, if you build it out of a one-pole; and if you
 *   build it out of a line it finishes but sounds wrong. A linear fade from
 *   unity is already 6 dB down at its halfway point and spends the whole
 *   second half in the bottom 6 dB, so it rushes away and then crawls. Ears
 *   hear loudness logarithmically, so a fade that sounds even has to BE
 *   logarithmic.
 *
 * NOT the same thing as LogSmooth in shaping.h, which is a one-pole working
 * in the log domain -- right for a frequency glide, where a knob is being
 * turned and there is no destination to arrive at. The difference is arrival:
 * this finishes in a stated number of samples and lands exactly, and that one
 * approaches for ever. Both are worth having and both are easy to mistake for
 * the other, which is why this paragraph is here.
 *
 * Multiplying by a constant factor each step is what makes it straight in dB,
 * and it is also what makes zero impossible: no number of multiplications
 * reaches it. A target at or below the floor is treated as the floor and then
 * snapped to exactly at the end, so a fade-out really does end in silence
 * rather than in something inaudible but not zero. A fade-in starts from the
 * floor for the same reason: it used to jump, a click at the start of every one.
 */
template <typename T>
class LogRampT {
public:
  /** The quietest value a ramp will pass through, as an amplitude. -120 dB is
   *  below the noise floor of anything this will ever fade. */
  static constexpr T kFloor = T(1.0e-6);

  /** The ramp's length: `milliseconds` (floored at 0.01) at `sampleRate` Hz
   *  (48 kHz if not positive), at least one sample. A ramp already running
   *  keeps the length it started with. Before setup(), setTarget() jumps. */
  void setup(T sampleRate, T milliseconds) {
    const T ms = milliseconds > T(0.01) ? milliseconds : T(0.01);
    steps_ = dspdetail::heldSamples(T(0.001) * ms * (sampleRate > T(0.0) ? sampleRate : T(48000.0)), 1, 1 << 30);
  }

  /** Jump. For a state restore, where nothing is mid-flight to smooth. */
  void snap(T value) {
    current_ = (double) value;
    target_ = value;
    remaining_ = 0;
    factor_ = 1.0;
  }

  /** Ramp from the current value to `target`, straight in dB, arriving in
   *  exactly the setup() length. The same target again while a ramp to it
   *  runs, or the value it is at already, changes nothing. From silence it
   *  starts at the floor, since nothing multiplied is nothing for ever; to a
   *  target at or below kFloor it ramps to the floor and lands on the target
   *  on the last sample. For gains: the ramp works on magnitudes and keeps
   *  the current value's sign until it lands. One pow() per call. */
  void setTarget(T target) {
    if (target == target_ && (remaining_ > 0 || (T) current_ == target)) return;
    target_ = target;
    snapTo_ = target;

    if (std::fabs(current_) < (double) kFloor) current_ = (double) (target < T(0.0) ? -kFloor : kFloor);
    const double from = magnitude(current_);
    const double to = magnitude((double) target);
    if (steps_ <= 0) { // nobody has said how long
      current_ = (double) target;
      remaining_ = 0;
      factor_ = 1.0;
      return;
    }
    remaining_ = steps_;
    factor_ = std::pow(to / from, 1.0 / (double) steps_);
  }

  /** One sample of the ramp; returns the new value. Once it has landed it
   *  returns the target, exactly, until the next setTarget(). */
  inline T next() {
    if (remaining_ <= 0) return (T) current_;
    current_ *= factor_;
    if (--remaining_ == 0) current_ = (double) snapTo_; // land exactly, not nearly
    return (T) current_;
  }

  /** The current value, without stepping. */
  T value() const { return (T) current_; }
  /** Where the ramp is going, or has arrived. */
  T target() const { return target_; }
  /** True while steps remain; false once landed, after snap(), or after a
   *  setTarget() that jumped. */
  bool isRamping() const { return remaining_ > 0; }

private:
  static double magnitude(double v) {
    const double a = v < 0.0 ? -v : v;
    return a < (double) kFloor ? (double) kFloor : a;
  }

  // In double whatever T is: a 30 s fade's factor is 1 + 1e-5 and a float
  // holds a hundredth of that, so the ramp missed by up to 0.8 dB and landed
  // on its target in one step, or never moved at all.
  double current_ = 0.0, factor_ = 1.0;
  T target_ = T(0.0), snapTo_ = T(0.0);
  int steps_ = 0, remaining_ = 0;
};

/** LogRamp in float, the form every plugin written before the templates
 *  uses; LogRampT<double> is the same processor in double. */
using LogRamp = LogRampT<float>;

// ── Filters ──────────────────────────────────────────────────────────────────

/**
 * One-pole low/high pass: gentle 6 dB/oct tone control.
 *
 * The TRAPEZOIDAL (bilinear, pre-warped) one-pole, so the -3 dB point is the
 * cutoff at every frequency up to Nyquist. The first version was the Euler
 * form, z += a (x - z) with a = wc / (1 + wc), whose corner sits where the
 * approximation puts it: "6 kHz" measured 4.5 kHz and "12 kHz" 7.8 kHz at
 * 48 kHz. Every damping control in this SDK -- the reverb combs, the FDN, the
 * delay, the spring, the string -- sits on this filter, so all of them read
 * a third of an octave low at the top until it was measured.
 *
 * H(z) = G (1 + z^-1) / (1 - (1 - 2G) z^-1) with G = g / (1 + g) and
 * g = tan(pi fc / fs): the RC lowpass under the bilinear transform, which the
 * response helpers below evaluate exactly, so a loop that contains one can
 * subtract its phase delay and be in tune.
 */
template <typename T>
class OnePoleT {
public:
  /** Sample rate in Hz (48 kHz if not above 1). Call setCutoff() after it:
   *  the coefficient is worked out there, not here. */
  void setSampleRate(T sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** The corner in Hz, held to 1 Hz .. 0.49 of the sample rate: -3 dB there,
   *  exactly. One tan() per call; the state is kept, so it may move while
   *  audio runs. */
  inline void setCutoff(T hz) {
    const T g = std::tan(piT<T> * clampT<T>(hz, T(1.0), sr_ * T(0.49)) / sr_);
    G_ = g / (T(1.0) + g);
  }
  /** For a lowpass in a loop, where what it takes off is taken off every time
   *  round: the cutoff that at `sr` loses what `hz` does at 48 kHz, up to 8 kHz,
   *  where it is heard. One set to 20 kHz is a gentler thing at 48 than at 192
   *  -- the end of the band squeezes it -- by a decibel, and a string goes round
   *  two hundred times a second. */
  static T asAt48k(T hz, T sr) {
    if (!(sr > T(1.0)) || sr == T(48000.0)) return hz;
    const T heard = clampT<T>(hz, T(1.0), clampT<T>(sr * T(0.25), T(1.0), T(8000.0)));
    const T g = std::tan(piT<T> * clampT<T>(hz, T(1.0), T(23500.0)) / T(48000.0)) *
                std::tan(piT<T> * heard / sr) / std::tan(piT<T> * heard / T(48000.0));
    return std::atan(g) * sr / piT<T>;
  }
  /** One sample through the lowpass; returns it. lp() and hp() share one
   *  state, so call one of them per sample, not both. */
  inline T lp(T x) {
    const T v = (x - z_) * G_;
    const T y = v + z_;
    z_ = flushDenormalT(y + v);
    return y;
  }
  /** One sample through the matching highpass, x - lp(x). It advances the
   *  same state as lp(): one or the other per sample. */
  inline T hp(T x) { return x - lp(x); }
  /** One sample through the matching FIRST-ORDER ALLPASS, lp(x) - hp(x):
   *  unity gain at every frequency, the phase turning from 0 at DC through
   *  -90 degrees at the cutoff to -180 at Nyquist. Exactly (z^-1 - p) /
   *  (1 - p z^-1) with p = 1 - 2G, the bilinear image of (1 - s) / (1 + s):
   *  what a phaser's stages and a Hilbert pair's branches are built from.
   *  It advances the same state as lp(): one of the three per sample. */
  inline T ap(T x) { return T(2.0) * lp(x) - x; }
  /** Clear the state, as after silence. */
  void reset() { z_ = T(0.0); }

  /** The lowpass's gain in dB at `hz`, from its own transfer function. */
  T magnitudeDb(T hz) const {
    const double w = twoPiT<T> * (double) hz / (double) sr_;
    const double p = 1.0 - 2.0 * (double) G_;
    const double num = (double) G_ * std::sqrt(2.0 + 2.0 * std::cos(w));
    const double den = std::sqrt(1.0 - 2.0 * p * std::cos(w) + p * p);
    const double mag = den > 1e-30 ? num / den : 0.0;
    return (T) (20.0 * std::log10(mag > 1e-15 ? mag : 1e-15));
  }
  /** The lowpass's PHASE DELAY at `hz`, in samples: what a feedback loop
   *  that contains it must subtract from its length to be in tune. Tends to
   *  (1 - G) / 2G at low frequency, which is 1/wc, the RC's own group delay. */
  T phaseDelaySamples(T hz) const {
    const double w = twoPiT<T> * (double) hz / (double) sr_;
    if (w < 1e-9) return (T) ((1.0 - (double) G_) / (2.0 * (double) G_));
    const double p = 1.0 - 2.0 * (double) G_;
    // The zero at Nyquist contributes half a sample; the pole the rest.
    return (T) (0.5 + std::atan2(p * std::sin(w), 1.0 - p * std::cos(w)) / w);
  }
  /** G = g / (1 + g), the gain into the state per sample, between 0 and 1:
   *  the number in the transfer function above, for a caller that models a
   *  loop around this filter. */
  T coefficient() const { return G_; }

private:
  T sr_ = T(48000.0), G_ = T(0.1), z_ = T(0.0);
};

/** OnePole in float, the form every plugin written before the templates
 *  uses; OnePoleT<double> is the same processor in double. */
using OnePole = OnePoleT<float>;

namespace filterdetail {
/**
 * What a filter was holding, for the filter it is turned into.
 *
 * The two numbers a direct form keeps mean something only beside the
 * coefficients they were made with. Beside others they are a different sound: a
 * lowpass turned from 8 kHz to 40 Hz took the last few samples for the start of
 * a slow swing, 26 times full scale. The pair a state-variable filter keeps, the
 * charge in its two integrators, are levels whatever it is tuned to. So: from
 * the one to the other under the old coefficients, and back under the new.
 */
class BiquadCarry {
public:
  /** The five numbers of a section, normalised so a0 is 1. */
  struct Coefficients { double b0, b1, b2, a1, a2; };

  /**
   * Whether the one is far enough from the other to be worth it.
   *
   * A filter swept a sample at a time, a phaser's or a modulated cutoff's,
   * moves a ten-thousandth of itself a step, which was never heard, and
   * carrying that over cost as much again as the design. What a step puts in
   * the output is its size over how near the filter is to ringing for ever, at
   * the bottom or the top of the band: over sin(w0), about, whose square is
   * what is left of (1 + a2)^2 - a1^2. A hundredth of the signal is the limit.
   */
  template <typename Number>
  static bool worthIt(Number b0, Number b1, Number b2, Number a1, Number a2, Number nb0, Number nb1,
                      Number nb2, Number na1, Number na2) {
    const Number moved = std::fabs(nb0 - b0) + std::fabs(nb1 - b1) + std::fabs(nb2 - b2) +
                         std::fabs(na1 - a1) + std::fabs(na2 - a2);
    const Number sum = Number(1.0) + a2;
    return moved * moved > Number(0.25e-4) * std::fabs((sum + a1) * (sum - a1));
  }

  /** Work out the way from the one filter to the other. False, and then nothing
   *  is changed, if either of the two is not a filter that dies away. */
  bool plan(const Coefficients& from, const Coefficients& to) {
    double was[4], is[4];
    if (!heldBy(from, was) || !heldBy(to, is)) return false;
    // The inverse of `was`. A filter that has less than two things to remember
    // -- a first-order one, a bell at 0 dB -- has none, and the smallest charge
    // that explains what it holds is taken.
    double back[4] = {0.0, 0.0, 0.0, 0.0};
    const double size = was[0] * was[0] + was[1] * was[1] + was[2] * was[2] + was[3] * was[3];
    const double det = was[0] * was[3] - was[1] * was[2];
    if (std::fabs(det) > 1e-9 * size) {
      back[0] = was[3] / det; back[1] = -was[1] / det;
      back[2] = -was[2] / det; back[3] = was[0] / det;
    } else if (size > 0.0) {
      back[0] = was[0] / size; back[1] = was[2] / size;
      back[2] = was[1] / size; back[3] = was[3] / size;
    }
    m_[0] = is[0] * back[0] + is[1] * back[2];
    m_[1] = is[0] * back[1] + is[1] * back[3];
    m_[2] = is[2] * back[0] + is[3] * back[2];
    m_[3] = is[2] * back[1] + is[3] * back[3];
    return true;
  }
  /** Carry one section's two state values over, after a plan() that said yes. */
  template <typename Number>
  void apply(Number& z1, Number& z2) const {
    const double a = (double) z1, b = (double) z2;
    z1 = (Number) (m_[0] * a + m_[1] * b);
    z2 = (Number) (m_[2] * a + m_[3] * b);
  }

private:
  /** z1 and z2 as so much of each integrator. With nothing coming in, z1 is the
   *  next output and z2 the one after it plus a1 times the first. */
  static bool heldBy(const Coefficients& c, double* p) {
    const double low = 1.0 + c.a1 + c.a2, high = 1.0 - c.a1 + c.a2;
    if (!(low > 0.0) || !(high > 0.0) || !(c.a2 < 1.0)) return false;
    const double g = std::sqrt(low / high), a0 = 4.0 / high;
    // How much of the input, the bandpass and the lowpass make the output.
    const double m0 = (c.b0 - c.b1 + c.b2) / high;
    const double m1 = (c.b0 - c.b2 - m0 * (1.0 - c.a2)) * a0 / (2.0 * g);
    const double m2 = (c.b0 + c.b1 + c.b2) / low - m0;
    const double s1 = 1.0 / a0, s2 = g / a0, s3 = g * g / a0;
    p[0] = m1 * s1 + m2 * s2;
    p[1] = m2 * (1.0 - s3) - m1 * s2;
    p[2] = p[0] * (2.0 * s1 - 1.0) + p[1] * 2.0 * s2 + c.a1 * p[0];
    p[3] = p[1] * (1.0 - 2.0 * s3) - p[0] * 2.0 * s2 + c.a1 * p[1];
    return true;
  }
  double m_[4] = {1.0, 0.0, 0.0, 1.0};
};
} // namespace filterdetail

/** Transposed-Direct-Form-II biquad with RBJ cookbook coefficients.
 *
 *  Samples in and out are T; inside, coefficients and state are double.
 *  What this form does at a low corner is in the difference between a1 + a2
 *  and -1, which is the square of the frequency over the rate: at 20 Hz and
 *  192 kHz, four parts in ten million, where a float has room for one. Kept
 *  in float, a 20 Hz lowpass let 5 Hz through 3.6 dB down at 384 kHz and
 *  1.4 dB up at 192, and a 60 Hz shelf missed its gain by most of a decibel. */
template <typename T>
class BiquadT {
public:
  /** Sample rate in Hz (48 kHz until set, and if not above 1: a design
   *  divides by it, and a rate of 0 made every coefficient NaN). Set it
   *  before a design call, which reads it; changing it does not redesign
   *  the section. */
  void setSampleRate(T sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Clear the two state values, as after silence; the coefficients stay. */
  void reset() { z1_ = z2_ = T(0.0); }
  /** One sample through the section; returns it. The state is passed
   *  through flushDenormal(), so a NaN or Inf sample does not stay in it.
   *  Until a design call the section passes its input unchanged. */
  inline T process(T x) {
    const double in = (double) x;
    const double y = b0_ * in + z1_;
    z1_ = held(b1_ * in - a1_ * y + z2_);
    z2_ = held(b2_ * in - a2_ * y);
    return (T) y;
  }
  /** 12 dB/oct lowpass at `freq` Hz, held to 10 Hz .. 0.49 of the sample
   *  rate, with resonance `q`, floored at 0.05 (0.7071 is Butterworth, the
   *  flattest with no peak). Every design call recomputes the coefficients
   *  and carries over what the section was playing, so one
   *  turned while it plays does not pop; for a corner that moves every few samples, SVF or
   *  SvfSection is the structure that stays clean. */
  void lowpass(T freq, T q) { rbj(freq, q, 0); }
  /** 12 dB/oct highpass; `freq` and `q` as lowpass(). */
  void highpass(T freq, T q) { rbj(freq, q, 1); }
  /** Bandpass with 0 dB at `freq` (the cookbook's constant-peak form); a
   *  higher `q` is a narrower band. Ranges as lowpass(). */
  void bandpass(T freq, T q) { rbj(freq, q, 2); }
  /** Notch: no output at `freq`, a higher `q` a narrower notch. Ranges as
   *  lowpass(). */
  void notch(T freq, T q) { rbj(freq, q, 3); }
  /** Second-order allpass: unity gain at every frequency, the phase turning
   *  through 180 degrees at `freq`, more abruptly for a higher `q`. */
  void allpass(T freq, T q) { rbj(freq, q, 4); }
  /** Peaking EQ: `gainDb` of boost (or cut, negative) centred on `freq`,
   *  with bandwidth set by `q`; 0 dB is flat. Ranges as lowpass(). */
  void peak(T freq, T q, T gainDb) { rbjPeak(freq, q, gainDb); }
  /** Low shelf: `gainDb` below `freq`, 0 dB above, half the gain in dB at
   *  `freq` itself. `q` is the cookbook's shelf Q: 0.7071 is the steepest
   *  slope with no overshoot; higher overshoots on both sides of it. */
  void lowShelf(T freq, T q, T gainDb) { rbjShelf(freq, q, gainDb, false); }
  /** High shelf: `gainDb` above `freq`, 0 dB below; `q` as lowShelf(). */
  void highShelf(T freq, T q, T gainDb) { rbjShelf(freq, q, gainDb, true); }

  /** Coefficients from somewhere else, already normalised by a0.
   *
   *  The cookbook covers what one biquad can be on its own. A section of a
   *  higher-order design is not one of those shapes -- its Q comes from where
   *  its pole pair sits on the Butterworth circle -- so the design lives in
   *  filter_design.h and hands the numbers here rather than the shapes being
   *  reinvented as named methods. What the section was playing is carried
   *  over, as a design call carries it. */
  void setCoefficients(T b0, T b1, T b2, T a1, T a2) {
    take((double) b0, (double) b1, (double) b2, (double) a1, (double) a2);
  }

  /** setCoefficients() with the numbers in double, whatever T is. A design
   *  worked out in double keeps its digits: rounded to float on the way in,
   *  a 20 Hz lowpass at 384 kHz was 4.3 dB out at 5 Hz, however the section
   *  ran it afterwards. */
  void setCoefficientsDouble(double b0, double b1, double b2, double a1, double a2) {
    take(b0, b1, b2, a1, a2);
  }

  /** Another section's coefficients, for what this one is playing: two
   *  channels through the same filter need one design, not two. */
  void copyCoefficientsFrom(const BiquadT& other) {
    take(other.b0_, other.b1_, other.b2_, other.a1_, other.a2_);
  }

  /** The five numbers, normalised so a0 is 1 -- what setCoefficients takes. */
  void getCoefficients(T& b0, T& b1, T& b2, T& a1, T& a2) const {
    b0 = (T) b0_; b1 = (T) b1_; b2 = (T) b2_; a1 = (T) a1_; a2 = (T) a2_;
  }

  /** The section's gain at a frequency, in dB, from its own coefficients.
   *
   *  Evaluating H(z) on the unit circle rather than sweeping a sine through
   *  it: a caller drawing a response curve should not have to run audio, and
   *  a TEST that does run audio then has something independent to disagree
   *  with. */
  T magnitudeDb(T freq) const {
    const double w = twoPiT<T> * (double) freq / (double) sr_;
    const double cw = std::cos(w), sw = std::sin(w);
    const double c2 = std::cos(2.0 * w), s2 = std::sin(2.0 * w);
    const double nr = b0_ + b1_ * cw + b2_ * c2;
    const double ni = -(b1_ * sw + b2_ * s2);
    const double dr = 1.0 + a1_ * cw + a2_ * c2;
    const double di = -(a1_ * sw + a2_ * s2);
    const double num = std::sqrt(nr * nr + ni * ni);
    const double den = std::sqrt(dr * dr + di * di);
    if (den < 1e-30) return -T(300.0);
    const double mag = num / den;
    return (T) (20.0 * std::log10(mag > 1e-15 ? mag : 1e-15));
  }

private:
  /** A phaser's stage is turned a hair every sample and never jumps, so it is
   *  designed as it stands: half its time would go on asking whether it had. */
  template <typename> friend class PhaserT;
  void sweepAllpass(T freq, T q, BiquadT& other) {
    rbj<false>(freq, q, 4);
    other.b0_ = b0_; other.b1_ = b1_; other.b2_ = b2_; other.a1_ = a1_; other.a2_ = a2_;
  }
  /** The state, flushed as flushDenormalT() flushes a T: what is below its
   *  floor or a NaN to zero, and so is anything past its ceiling, 1e18.
   *  Held to double's range alone, a float section that had run away grew
   *  to 1e308 before it was cleared, every sample of the way out infinity. */
  static double held(double v) {
    constexpr bool narrow = sizeof(T) < sizeof(double);
    constexpr double bottom = narrow ? 1e-18 : 1e-30;
    const double a = std::fabs(v);
    return (a >= bottom && a <= 1e18) ? v : 0.0;
  }
  /** New coefficients, carrying over what the section was playing. */
  void take(double b0, double b1, double b2, double a1, double a2) {
    if ((z1_ != 0.0 || z2_ != 0.0) && filterdetail::BiquadCarry::worthIt(b0_, b1_, b2_, a1_, a2_, b0, b1, b2, a1, a2)) {
      filterdetail::BiquadCarry carry;
      if (carry.plan({b0_, b1_, b2_, a1_, a2_}, {b0, b1, b2, a1, a2})) carry.apply(z1_, z2_);
    }
    b0_ = b0; b1_ = b1; b2_ = b2; a1_ = a1; a2_ = a2;
  }
  /** The angle a design begins from, in double: the corner held between 10 Hz
   *  and 0.49 of the rate. */
  double angle(T freq) const {
    const double sr = (double) sr_;
    return 6.283185307179586 * (double) clampT<T>(freq, T(10.0), sr_ * T(0.49)) / sr;
  }
  template <bool Carry = true>
  void norm(double a0, double a1, double a2, double b0, double b1, double b2) {
    if constexpr (Carry) {
      take(b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0);
    } else {
      b0_ = b0 / a0; b1_ = b1 / a0; b2_ = b2 / a0; a1_ = a1 / a0; a2_ = a2 / a0;
    }
  }
  template <bool Carry = true>
  void rbj(T freq, T q, int type) {
    const double w0 = angle(freq);
    const double cw = std::cos(w0), sw = std::sin(w0);
    const double alpha = sw / (2.0 * (double) (q < T(0.05) ? T(0.05) : q));
    const double a0 = 1 + alpha, a1 = -2 * cw, a2 = 1 - alpha;
    if (type == 0)      norm<Carry>(a0, a1, a2, (1 - cw) * 0.5, 1 - cw, (1 - cw) * 0.5);
    else if (type == 1) norm<Carry>(a0, a1, a2, (1 + cw) * 0.5, -(1 + cw), (1 + cw) * 0.5);
    else if (type == 2) norm<Carry>(a0, a1, a2, alpha, 0, -alpha);
    else if (type == 3) norm<Carry>(a0, a1, a2, 1, -2 * cw, 1);
    else                norm<Carry>(a0, a1, a2, 1 - alpha, -2 * cw, 1 + alpha);
  }
  void rbjPeak(T freq, T q, T gainDb) {
    const double A = std::pow(10.0, (double) gainDb / 40.0);
    const double w0 = angle(freq);
    const double cw = std::cos(w0), sw = std::sin(w0);
    const double alpha = sw / (2.0 * (double) (q < T(0.05) ? T(0.05) : q));
    norm(1 + alpha / A, -2 * cw, 1 - alpha / A, 1 + alpha * A, -2 * cw, 1 - alpha * A);
  }
  void rbjShelf(T freq, T q, T gainDb, bool high) {
    const double A = std::pow(10.0, (double) gainDb / 40.0);
    const double w0 = angle(freq);
    const double cw = std::cos(w0), sw = std::sin(w0);
    const double alpha = sw / (2.0 * (double) (q < T(0.05) ? T(0.05) : q));
    const double tsa = 2.0 * std::sqrt(A) * alpha, Ap1 = A + 1.0, Am1 = A - 1.0;
    if (!high)
      norm(Ap1 + Am1 * cw + tsa, -2 * (Am1 + Ap1 * cw), Ap1 + Am1 * cw - tsa,
           A * (Ap1 - Am1 * cw + tsa), 2 * A * (Am1 - Ap1 * cw), A * (Ap1 - Am1 * cw - tsa));
    else
      norm(Ap1 - Am1 * cw + tsa, 2 * (Am1 - Ap1 * cw), Ap1 - Am1 * cw - tsa,
           A * (Ap1 + Am1 * cw + tsa), -2 * A * (Am1 + Ap1 * cw), A * (Ap1 + Am1 * cw - tsa));
  }
  T sr_ = T(48000.0);
  double b0_ = 1, b1_ = 0, b2_ = 0, a1_ = 0, a2_ = 0, z1_ = 0, z2_ = 0;
};

/** Biquad on float samples, the form every plugin written before the
 *  templates uses (its arithmetic is in double either way); BiquadT<double>
 *  takes double samples. */
using Biquad = BiquadT<float>;

/**
 * One second-order section in DOUBLE precision -- coefficients, state and
 * response all.
 *
 * A float biquad was fine for a corner a few hundred hertz up and fell apart
 * as the corner neared DC (Biquad works in double inside now, as these do). At 2 Hz in a 48 kHz session the poles sit 2.6e-4
 * inside the unit circle, which float coefficients barely resolve, and the
 * TDF-II state loses what is left: an order-6 Butterworth lowpass there
 * measured -19 dB at its own corner instead of -3, and a Chebyshev order 8 at
 * 30 Hz measured -8 dB at 192 kHz where -1 was designed. A rumble filter, a
 * DC blocker and every crossover at a high session rate live in that corner.
 * Doubles cost a few cycles per section and buy all of it back.
 */
class IirSection {
public:
  /** Sample rate in Hz (48 kHz until set, and if not above 1, as Biquad
   *  takes it). Set it before a design call, which reads it; changing it
   *  does not redesign the section. */
  void setSampleRate(float sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Clear the state, as after silence; the coefficients stay. */
  void reset() { z1_ = z2_ = 0.0; }
  /** Coefficients from elsewhere, normalised so a0 is 1, as
   *  Biquad::setCoefficients() takes them but in double: what the EQ and
   *  filter designs hand each section. What it was playing is carried over,
   *  so a band turned while it plays does not pop. */
  void setCoefficients(double b0, double b1, double b2, double a1, double a2) {
    if ((z1_ != 0.0 || z2_ != 0.0) &&
        filterdetail::BiquadCarry::worthIt(b0_, b1_, b2_, a1_, a2_, b0, b1, b2, a1, a2)) {
      filterdetail::BiquadCarry carry;
      if (carry.plan({b0_, b1_, b2_, a1_, a2_}, {b0, b1, b2, a1, a2})) carry.apply(z1_, z2_);
    }
    b0_ = b0;
    b1_ = b1;
    b2_ = b2;
    a1_ = a1;
    a2_ = a2;
  }
  /** The cookbook lowpass, highpass and allpass, designed in double: the
   *  crossovers need them, and a float cosine of a 40 Hz corner at 192 kHz
   *  has too few digits left to put the corner where it was asked.
   *  The corner is held to 10 Hz .. 0.49 fs, as Biquad holds it. */
  void lowpass(double hz, double q) { design(hz, q, 0); }
  /** The cookbook highpass in double; `hz` and `q` as lowpass(). */
  void highpass(double hz, double q) { design(hz, q, 1); }
  /** The cookbook second-order allpass in double: flat, 180 degrees of phase
   *  at `hz`; `hz` and `q` as lowpass(). */
  void allpass(double hz, double q) { design(hz, q, 2); }
  /** The cookbook shelves, as Biquad has them, in double: a 50 Hz shelf at
   *  384 kHz in float sat 1.1 dB off at its own corner. */
  void lowShelf(double hz, double q, double gainDb) { shelf(hz, q, gainDb, false); }
  /** The high shelf, in double: `gainDb` above `hz`, as Biquad::highShelf(). */
  void highShelf(double hz, double q, double gainDb) { shelf(hz, q, gainDb, true); }
  /** One sample through the section, computed in double; returns it. Tiny,
   *  NaN and Inf state is zeroed, as flushDenormal() does for float. Until
   *  a design call the section passes its input unchanged. */
  inline float process(float in) {
    const double x = (double) in;
    const double y = b0_ * x + z1_;
    z1_ = b1_ * x - a1_ * y + z2_;
    z2_ = b2_ * x - a2_ * y;
    // Tiny state to zero, NaN and Inf included (the comparisons that fail
    // for NaN are the ones that keep a value), as flushDenormal does for
    // float: an Inf kept here came back as Inf - Inf.
    const double m1 = std::fabs(z1_), m2 = std::fabs(z2_);
    z1_ = (m1 >= 1e-30 && m1 <= 1e300) ? z1_ : 0.0;
    z2_ = (m2 >= 1e-30 && m2 <= 1e300) ? z2_ : 0.0;
    return (float) y;
  }
  /** The same, double in and double out: the section is double inside, so
   *  a double processor loses nothing passing through it. */
  inline double process(double x) {
    const double y = b0_ * x + z1_;
    z1_ = b1_ * x - a1_ * y + z2_;
    z2_ = b2_ * x - a2_ * y;
    const double m1 = std::fabs(z1_), m2 = std::fabs(z2_);
    z1_ = (m1 >= 1e-30 && m1 <= 1e300) ? z1_ : 0.0;
    z2_ = (m2 >= 1e-30 && m2 <= 1e300) ? z2_ : 0.0;
    return y;
  }
  /** The section's gain at a frequency, in dB, from its own coefficients. */
  float magnitudeDb(float freq) const {
    const double w = kTwoPi * (double) freq / (double) sr_;
    const double cw = std::cos(w), sw = std::sin(w);
    const double c2 = std::cos(2.0 * w), s2 = std::sin(2.0 * w);
    const double nr = b0_ + b1_ * cw + b2_ * c2;
    const double ni = -(b1_ * sw + b2_ * s2);
    const double dr = 1.0 + a1_ * cw + a2_ * c2;
    const double di = -(a1_ * sw + a2_ * s2);
    const double num = std::sqrt(nr * nr + ni * ni);
    const double den = std::sqrt(dr * dr + di * di);
    if (den < 1e-300) return -300.0f;
    const double mag = num / den;
    return (float) (20.0 * std::log10(mag > 1e-15 ? mag : 1e-15));
  }

private:
  void design(double hz, double q, int type) {
    const double fs = (double) sr_;
    const double f = hz < 10.0 ? 10.0 : (hz > 0.49 * fs ? 0.49 * fs : hz);
    const double w0 = kTwoPi * f / fs;
    const double cw = std::cos(w0), sw = std::sin(w0), sh = std::sin(0.5 * w0);
    const double alpha = sw / (2.0 * (q < 0.05 ? 0.05 : q));
    const double a0 = 1.0 + alpha;
    double b0, b1, b2;
    if (type == 0) {
      b0 = sh * sh; // (1 - cos) / 2, with its digits
      b1 = 2.0 * sh * sh;
      b2 = sh * sh;
    } else if (type == 1) {
      b0 = 0.5 * (1.0 + cw);
      b1 = -(1.0 + cw);
      b2 = 0.5 * (1.0 + cw);
    } else {
      b0 = 1.0 - alpha;
      b1 = -2.0 * cw;
      b2 = 1.0 + alpha;
    }
    setCoefficients(b0 / a0, b1 / a0, b2 / a0, -2.0 * cw / a0, (1.0 - alpha) / a0);
  }
  void shelf(double hz, double q, double gainDb, bool high) {
    const double fs = (double) sr_;
    const double f = hz < 10.0 ? 10.0 : (hz > 0.49 * fs ? 0.49 * fs : hz);
    const double A = std::pow(10.0, gainDb / 40.0);
    const double w0 = kTwoPi * f / fs;
    const double cw = std::cos(w0), sw = std::sin(w0);
    const double alpha = sw / (2.0 * (q < 0.05 ? 0.05 : q));
    const double tsa = 2.0 * std::sqrt(A) * alpha, Ap1 = A + 1.0, Am1 = A - 1.0;
    double a0, a1, a2, b0, b1, b2;
    if (!high) {
      a0 = Ap1 + Am1 * cw + tsa;
      a1 = -2.0 * (Am1 + Ap1 * cw);
      a2 = Ap1 + Am1 * cw - tsa;
      b0 = A * (Ap1 - Am1 * cw + tsa);
      b1 = 2.0 * A * (Am1 - Ap1 * cw);
      b2 = A * (Ap1 - Am1 * cw - tsa);
    } else {
      a0 = Ap1 - Am1 * cw + tsa;
      a1 = 2.0 * (Am1 - Ap1 * cw);
      a2 = Ap1 - Am1 * cw - tsa;
      b0 = A * (Ap1 + Am1 * cw + tsa);
      b1 = -2.0 * A * (Am1 + Ap1 * cw);
      b2 = A * (Ap1 + Am1 * cw - tsa);
    }
    setCoefficients(b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0);
  }

  double b0_ = 1.0, b1_ = 0.0, b2_ = 0.0, a1_ = 0.0, a2_ = 0.0;
  double z1_ = 0.0, z2_ = 0.0;
  float sr_ = 48000.0f;
};

/**
 * IirSection's lowpass, highpass and allpass as a state-variable filter --
 * the same three responses, in a structure that survives its corner MOVING.
 *
 * Both are the bilinear transform of the same analogue prototype, prewarped
 * at the corner, so for a fixed corner they are one filter and differ only in
 * rounding. They part company when the corner is automated. A direct-form
 * section's state is made of the previous coefficients' outputs, and with
 * new coefficients it no longer describes any signal: a Linkwitz-Riley
 * crossover swept from 500 Hz to Nyquist and back every sample diverged to
 * infinity, and one stepped every few samples spiked 20 dB above its input.
 * A TPT state-variable filter (Zavalishin; Simper's linear trapezoidal SVF)
 * keeps two integrator charges, which are valid under any coefficients.
 *
 * In double, as IirSection, for the same reason: a 40 Hz corner at 192 kHz.
 * The corner is held to 10 Hz .. 0.49 fs, as IirSection holds it.
 */
class SvfSection {
public:
  /** Sample rate in Hz (48 kHz if not above 1). Set it before a design call,
   *  which reads it; changing it does not redesign the section. */
  void setSampleRate(float sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Clear the two integrator states, as after silence; the response stays. */
  void reset() { ic1_ = ic2_ = 0.0; }
  /** 12 dB/oct lowpass at `hz`, resonance `q` (floored at 0.05; 0.7071 is
   *  Butterworth). One tan() per call, and safe to call every sample: the
   *  state stays valid under the new coefficients. Until a design call the
   *  section puts out silence. */
  void lowpass(double hz, double q) { design(hz, q, 1.0, 0.0, 0.0); }
  /** 12 dB/oct highpass; `hz` and `q` as lowpass(). */
  void highpass(double hz, double q) { design(hz, q, -1.0, -1.0, 1.0); }
  /** Second-order allpass: flat, 180 degrees of phase at `hz`; `hz` and `q`
   *  as lowpass(). */
  void allpass(double hz, double q) { design(hz, q, 0.0, -2.0, 1.0); }
  /** One sample through the response last designed, in double; returns it. */
  inline float process(float in) {
    const double x = (double) in;
    const double v3 = x - ic2_;
    const double v1 = a1_ * ic1_ + a2_ * v3; // band
    const double v2 = ic2_ + a2_ * ic1_ + a3_ * v3; // low
    ic1_ = 2.0 * v1 - ic1_;
    ic2_ = 2.0 * v2 - ic2_;
    // Tiny state to zero, NaN and Inf included, as IirSection does.
    const double m1 = std::fabs(ic1_), m2 = std::fabs(ic2_);
    ic1_ = (m1 >= 1e-30 && m1 <= 1e300) ? ic1_ : 0.0;
    ic2_ = (m2 >= 1e-30 && m2 <= 1e300) ? ic2_ : 0.0;
    return (float) (mixLow_ * v2 + mixBand_ * v1 + mixIn_ * x);
  }
  /** The same, double in and double out. */
  inline double process(double x) {
    const double v3 = x - ic2_;
    const double v1 = a1_ * ic1_ + a2_ * v3;
    const double v2 = ic2_ + a2_ * ic1_ + a3_ * v3;
    ic1_ = 2.0 * v1 - ic1_;
    ic2_ = 2.0 * v2 - ic2_;
    const double m1 = std::fabs(ic1_), m2 = std::fabs(ic2_);
    ic1_ = (m1 >= 1e-30 && m1 <= 1e300) ? ic1_ : 0.0;
    ic2_ = (m2 >= 1e-30 && m2 <= 1e300) ? ic2_ : 0.0;
    return mixLow_ * v2 + mixBand_ * v1 + mixIn_ * x;
  }

private:
  /** The output is a mix of the low and band states and the input: low is
   *  v2, high is x - k v1 - v2, allpass x - 2k v1. The band weights given are
   *  in units of k. */
  void design(double hz, double q, double low, double bandPerK, double input) {
    const double fs = (double) sr_;
    // A frequency or Q that is not a number to the bottom, as clampf sends
    // one: compared the other way round it passed, and every coefficient
    // was NaN.
    const double f = hz >= 10.0 ? (hz > 0.49 * fs ? 0.49 * fs : hz) : 10.0;
    const double g = std::tan(kPi * f / fs);
    const double k = 1.0 / (q >= 0.05 ? q : 0.05);
    a1_ = 1.0 / (1.0 + g * (g + k));
    a2_ = g * a1_;
    a3_ = g * a2_;
    mixLow_ = low;
    mixBand_ = bandPerK * k;
    mixIn_ = input;
  }

  double a1_ = 1.0, a2_ = 0.0, a3_ = 0.0;
  double mixLow_ = 1.0, mixBand_ = 0.0, mixIn_ = 0.0;
  double ic1_ = 0.0, ic2_ = 0.0;
  float sr_ = 48000.0f;
};

/** State-variable filter (TPT topology): stable under heavy modulation and
 *  gives LP/HP/BP/notch simultaneously. The default filter for anything swept. */
template <typename T>
class SVFT {
public:
  /** Sample rate in Hz (48 kHz until set, and if not above 1, as Biquad
   *  takes it). Call set() after it, which reads it. */
  void setSampleRate(T sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Corner (or centre) in Hz, held to 10 Hz .. 0.49 of the sample rate,
   *  and resonance `q`, floored at 0.05 (0.7071 is Butterworth). One tan()
   *  per call, and safe to call every sample: that is what the structure is
   *  for. Call it before the first process(): until then the lowpass and
   *  bandpass are silent and the highpass and notch pass the input. */
  inline void set(T freq, T q) {
    g_ = std::tan(piT<T> * clampT<T>(freq, T(10.0), sr_ * T(0.49)) / sr_);
    k_ = T(1.0) / (q < T(0.05) ? T(0.05) : q);
    a1_ = T(1.0) / (T(1.0) + g_ * (g_ + k_));
    a2_ = g_ * a1_;
    a3_ = g_ * a2_;
  }
  /** One sample in. Returns nothing: the four responses land in lp, hp, bp
   *  and notch, so read whichever the caller wants after the call. */
  inline void process(T x) {
    const T v3 = x - ic2_;
    const T v1 = a1_ * ic1_ + a2_ * v3;
    const T v2 = ic2_ + a2_ * ic1_ + a3_ * v3;
    ic1_ = flushDenormalT(2 * v1 - ic1_);
    ic2_ = flushDenormalT(2 * v2 - ic2_);
    lp = v2; bp = v1; hp = x - k_ * v1 - v2; notch = x - k_ * v1;
  }
  ///@{
  /** The last process() call's outputs: 12 dB/oct lowpass and highpass, the
   *  bandpass, and the notch (lowpass plus highpass). The bandpass's gain at
   *  the centre is `q`, not 1; times 1/q it peaks at 0 dB. */
  T lp = 0, hp = 0, bp = 0, notch = 0;
  ///@}
  /** Clear the integrators, as after silence. The outputs keep their last
   *  values until the next process(). */
  void reset() { ic1_ = ic2_ = 0; }

private:
  T sr_ = T(48000.0), g_ = 0, k_ = 1, a1_ = 0, a2_ = 0, a3_ = 0, ic1_ = 0, ic2_ = 0;
};

/** SVF in float, the form every plugin written before the templates
 *  uses; SVFT<double> is the same processor in double. */
using SVF = SVFT<float>;

/** Which output a LadderFilter gives: its own four stages, mixed.
 *
 *  The ladder is four one-pole lowpasses H in a loop, so stage n's output is
 *  H^n of the loop's input u. Highpass and bandpass are polynomials in H
 *  (the multimode ladder of the Oberheim Xpander; Zavalishin, "The Art of VA
 *  Filter Design"): a highpass of order N is (1 - H)^N, which the binomial
 *  theorem expands into the stage outputs, and a bandpass is a lowpass times
 *  a highpass. The feedback loop is the same in every mode, so every mode
 *  resonates at the cutoff and self-oscillates past k = 4. */
enum class LadderMode {
  Lowpass24,  ///< y4: 24 dB/oct, the Moog's own output (the default)
  Lowpass12,  ///< y2: 12 dB/oct
  Highpass24, ///< (1 - H)^4 u = u - 4 y1 + 6 y2 - 4 y3 + y4: 24 dB/oct
  Highpass12, ///< (1 - H)^2 u = u - 2 y1 + y2: 12 dB/oct
  /** 4 H^2 (1 - H)^2 u = 4 (y2 - 2 y3 + y4): 12 dB/oct each side, scaled
   *  so the peak is 0 dB at no resonance. */
  Bandpass24,
  /** 2 H (1 - H) u = 2 (y1 - y2): 6 dB/oct each side, peak 0 dB at no
   *  resonance. */
  Bandpass12,
};

/**
 * Four-pole resonant ladder (24 dB/oct): the Moog transistor ladder, the
 * classic analogue-synth voice filter; with setMode(), any of LadderMode's
 * six outputs from the same four stages.
 *
 * ZERO-DELAY FEEDBACK, solved, not approximated: each TPT stage's output is
 * G·u + (1-G)·s, so the fourth stage's output is G^4·u plus a sum of the four
 * states weighted by the later stages' G's, and the loop equation
 * u = x - k·y4 has the closed form u = (x - k·S) / (1 + k·G^4) (Zavalishin,
 * "The Art of VA Filter Design"). The first version fed back the PREVIOUS
 * sample's fourth state -- a unit delay in the loop -- which is the classic
 * shortcut, and it detunes: the resonant peak and the self-oscillation
 * frequency slide away from the cutoff as the cutoff rises, by 17% at 8 kHz.
 * With the solve, the peak sits at the number on the knob at any cutoff.
 *
 * The nonlinearity is an amplitude-dependent feedback gain: k is scaled by
 * tanh(A)/A of the last output, so a quiet signal sees the exact linear
 * ladder and a loud one -- or the self-oscillation past k = 4 -- sees its
 * feedback compressed and settles at a bounded amplitude. Applying tanh to
 * the loop signal itself would put 24% of harmonic distortion on a
 * full-scale input at the filter's INPUT, which is a saturator, not a
 * filter. setSaturation(0) removes it, and then k is held under 4 because a
 * linear ladder past the threshold is an exponential.
 */
template <typename T>
class LadderFilterT {
public:
  /** Sample rate in Hz (48 kHz if not above 1). Call set() after it, which
   *  reads it; until set() has run the filter puts out silence. */
  void setSampleRate(T sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Clear the four stage states and the loop's last output, as after
   *  silence; the settings stay. */
  void reset() {
    for (int i = 0; i < 4; ++i) s_[i] = T(0.0);
    last_ = T(0.0);
  }
  /** resonance 0..1 maps onto k = 0..4.2: the threshold is 4, so the top of
   *  the control self-oscillates (bounded by the saturation). */
  inline void set(T cutoffHz, T resonance) {
    const T g = std::tan(piT<T> * clampT<T>(cutoffHz, T(20.0), sr_ * T(0.45)) / sr_);
    G_ = g / (T(1.0) + g);
    G2_ = G_ * G_;
    G3_ = G2_ * G_;
    G4_ = G2_ * G2_;
    k_ = T(4.2) * clampT<T>(resonance, T(0.0), T(1.0));
    if (sat_ <= T(0.0) && k_ > T(3.98)) k_ = T(3.98);
  }
  /** Drive into the feedback's tanh; 0 = linear (and then no self-oscillation). */
  void setSaturation(T s) {
    sat_ = clampT<T>(s, T(0.0), T(4.0));
    if (sat_ <= T(0.0) && k_ > T(3.98)) k_ = T(3.98);
  }
  /** Saturation at every STAGE input (Huovilainen 2004; D'Angelo & Välimäki
   *  2013): the transistor pairs of the real ladder each clip, which is where
   *  the Moog's growl under drive comes from and what the feedback-only
   *  nonlinearity above does not give. 0 = linear stages (the default: a
   *  filter), 1 = tanh at each stage on a full-scale signal. The linear
   *  ZDF solve stays the predictor for the loop, exact for a quiet signal. */
  void setDrive(T d) { drive_ = clampT<T>(d, T(0.0), T(4.0)); }
  /** One sample through the ladder; returns the mode's output (the 24 dB/oct
   *  lowpass unless setMode() chose another). As in
   *  the hardware, resonance thins the passband: the linear ladder's DC gain
   *  is 1 / (1 + k), about -14 dB at full resonance. No allocation; one
   *  tanhApprox per sample with saturation on, four more with drive. */
  inline T process(T x) {
    // The feedback gain this sample: k compressed by how loud the loop was.
    T k = k_;
    if (sat_ > T(0.0)) {
      const T a = std::fabs(last_) * sat_;
      if (a > T(1e-3)) k *= tanhApproxT(a) / a;
    }
    const T oneMinusG = T(1.0) - G_;
    const T sigma = G3_ * oneMinusG * s_[0] + G2_ * oneMinusG * s_[1] + G_ * oneMinusG * s_[2] +
                        oneMinusG * s_[3];
    T v = (x - k * sigma) / (T(1.0) + k * G4_);
    const T u = v;
    T y[4];
    for (int i = 0; i < 4; ++i) {
      const T in = drive_ > T(0.0) ? tanhApproxT(v * drive_) / drive_ : v;
      const T out = G_ * (in - s_[i]) + s_[i];
      s_[i] = flushDenormalT(T(2.0) * out - s_[i]);
      v = out;
      y[i] = out;
    }
    // The loop is fed back from the fourth stage whatever the mode: the
    // resonance is the ladder's, and only the tap changes.
    last_ = v;
    switch (mode_) {
    case LadderMode::Lowpass12: return y[1];
    case LadderMode::Highpass24: return u - T(4.0) * y[0] + T(6.0) * y[1] - T(4.0) * y[2] + y[3];
    case LadderMode::Highpass12: return u - T(2.0) * y[0] + y[1];
    case LadderMode::Bandpass24: return T(4.0) * (y[1] - T(2.0) * y[2] + y[3]);
    case LadderMode::Bandpass12: return T(2.0) * (y[0] - y[1]);
    case LadderMode::Lowpass24: break;
    }
    return v;
  }

  /** Which output process() returns; Lowpass24 until set. Takes effect on
   *  the next sample, unsmoothed: the stages are shared, so a switch is a
   *  step in the output, not a disturbance in the filter. As in hardware,
   *  only the lowpass modes thin with resonance (their passband is at DC,
   *  where the loop's gain is k); a highpass passes the top at unity and a
   *  bandpass has no passband to thin, so its peak IS the resonance. With
   *  setDrive() above 0 the stages saturate and the highpass and bandpass
   *  sums no longer cancel exactly at DC, which is the driven multimode's
   *  sound, not a defect of the mix. */
  void setMode(LadderMode mode) { mode_ = mode; }
  /** The mode setMode() chose. */
  LadderMode mode() const { return mode_; }

private:
  T sr_ = T(48000.0), G_ = 0, G2_ = 0, G3_ = 0, G4_ = 0, k_ = 0, sat_ = T(1.0), drive_ = T(0.0), last_ = T(0.0);
  T s_[4] = {0, 0, 0, 0};
  LadderMode mode_ = LadderMode::Lowpass24;
};

/** LadderFilter in float, the form every plugin written before the templates
 *  uses; LadderFilterT<double> is the same processor in double. */
using LadderFilter = LadderFilterT<float>;

/** DC blocker: a high-pass at a few Hz. Asymmetric saturation adds DC offset;
 *  the audio gates reject it, so put one after any asymmetric shaper. */
template <typename T>
class DcBlockerT {
public:
  /** Where the highpass sits. Low enough to leave the bottom octave alone,
   *  which is also why it takes so long to settle; see tailSamples(). */
  static constexpr T kCornerHz = T(10.0);

  /** Sample rate in Hz (48 kHz if not above 1: at 0 the pole was minus
   *  infinity): puts the corner at kCornerHz. Until it is called the pole is
   *  0.999, about 7.6 Hz at 48 kHz. */
  void setSampleRate(T sr) { r_ = T(1.0) - (twoPiT<T> * kCornerHz / ::sonore::detail::usableSampleRate(sr)); }

  /** How many samples a full-scale transient takes to decay below `floorDb`.
   *
   *  A plugin that ends its chain in a DC blocker HAS a tail whether or not it
   *  meant to: a 10 Hz corner is a pole at 0.9987 per sample, so it keeps
   *  ringing for well over a hundred milliseconds after the input stops. The
   *  saturator example declared no tail at all until the host test measured
   *  2964 samples of decay coming out of it, which is audio a host truncates
   *  on stop and on export while sounding perfect when monitored.
   *
   *  Returned rather than hardcoded per plugin so the number cannot drift away
   *  from the filter it describes. */
  static int tailSamples(T sr, T floorDb = -T(80.0)) {
    const T r = T(1.0) - (twoPiT<T> * kCornerHz / (sr > T(1.0) ? sr : T(1.0)));
    if (r <= T(0.0) || r >= T(1.0)) return 0;
    return (int) std::ceil(std::log(std::pow(T(10.0), floorDb * T(0.05))) / std::log(r));
  }

  /** One sample through the highpass; returns it. */
  inline T process(T x) {
    const T y = x - x1_ + r_ * y1_;
    x1_ = x;
    y1_ = flushDenormalT(y);
    return y;
  }
  /** Clear the state, as after silence. */
  void reset() { x1_ = y1_ = T(0.0); }
  /** Settle on an input that has always been `x`: until it changes, the output
   *  is 0. For a curve that rests on a DC of its own, which would otherwise
   *  come out as a thump on the first sample after reset(). */
  void prime(T x) {
    x1_ = x;
    y1_ = T(0.0);
  }

private:
  T r_ = T(0.999), x1_ = T(0.0), y1_ = T(0.0);
};

/** DcBlocker in float, the form every plugin written before the templates
 *  uses; DcBlockerT<double> is the same processor in double. */
using DcBlocker = DcBlockerT<float>;

// ── Oscillators ──────────────────────────────────────────────────────────────

/** polyBLEP band-limited oscillator. The naive shapes alias badly at high notes
 *  (the aliasing gate measures exactly that), so saw/square subtract a
 *  polynomial approximation of a band-limited step at each discontinuity.
 *
 *  For notes. The phase is in T, and under a tenth of a hertz a float's is
 *  some per cent off the frequency asked for: modulate with Lfo
 *  (modulation.h), whose phase is in double. */
template <typename T>
class OscillatorT {
public:
  /** Sample rate in Hz (48 kHz until set, and if not above 1: at 0 the
   *  phase increment was 0 / 0 and every shape NaN for good). Call setFreq()
   *  after it: the phase increment is worked out there. */
  void setSampleRate(T sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Frequency in Hz, held to 0 .. half the sample rate; 0 (the default)
   *  holds the phase still. Takes effect on the next sample with no phase
   *  jump, so it may be called every sample for vibrato or FM. */
  inline void setFreq(T hz) { inc_ = clampT<T>(hz, T(0.0), sr_ * T(0.5)) / sr_; }
  /** Restart at `phase`, in turns, 0 up to (not including) 1: 0 is the
   *  start of a cycle, the sine rising through zero and the saw at its
   *  jump. Also clears the triangle's integrator, for a retriggered voice. */
  void reset(T phase = T(0.0)) { phase_ = phase; tri_ = T(0.0); }

  /** One sample of a sine, -1..1, then the phase advances. EVERY shape call
   *  advances the phase, so call one per sample: two calls run the
   *  oscillator at twice its frequency (triangle() is already one). */
  inline T sine() {
    // The phase is already in turns, so this is the library call AND the
    // multiply by 2*pi that would have preceded it. A polyphonic synth runs
    // one of these per voice per sample.
    const T y = sinTurnsT(phase_);
    adv();
    return y;
  }
  /** One sample of a rising sawtooth, -1 to 1, band-limited by polyBLEP;
   *  advances the phase. */
  inline T saw() {
    T y = T(2.0) * phase_ - T(1.0);
    y -= blep(phase_);
    adv();
    return y;
  }
  /** One sample of a pulse: +1 for the first `pulseWidth` of each cycle and
   *  -1 for the rest, `pulseWidth` held to 0.02 .. 0.98 (0.5 is a square),
   *  band-limited by polyBLEP at both edges; advances the phase. */
  inline T square(T pulseWidth = T(0.5)) {
    const T pw = clampT<T>(pulseWidth, T(0.02), T(0.98));
    T y = phase_ < pw ? T(1.0) : -T(1.0);
    y += blep(phase_);
    T p2 = phase_ - pw;
    if (p2 < T(0.0)) p2 += T(1.0);
    y -= blep(p2);
    adv();
    return y;
  }
  /**
   * Triangle by integrating a square -- inherently band-limited, no BLEP.
   *
   * A LEAKY integrator, and that is the whole correctness of it. A plain
   * integrator of a +/-1 square accumulates the integration constant as DC:
   * starting at 0 it swings 0..+2, a permanent +1 offset and never a centred
   * triangle -- which puts near-unity DC into whatever filter or amp follows
   * and trips this SDK's own audio sanity gate (|DC| > 0.25). The tiny leak
   * bleeds that constant away so the wave settles symmetrically on 0, at the
   * cost of a droop far below the fundamental that no ear reaches. tri_ is
   * cleared in reset() so a retriggered voice does not inherit stale state.
   */
  inline T triangle() {
    const T sq = square();
    // Leak scaled by the increment: a fixed leak would flatten a low note and
    // barely touch a high one. This keeps the corner a constant fraction of
    // the fundamental across the range.
    const T leak = T(0.5) * inc_;
    tri_ = flushDenormalT(tri_ * (T(1.0) - leak) + T(4.0) * inc_ * sq);
    return tri_;
  }
  /** The phase the next shape call will use, in turns, 0..1. */
  T phase() const { return phase_; }

private:
  inline void adv() {
    phase_ += inc_;
    if (phase_ >= T(1.0)) phase_ -= T(1.0);
  }
  /** Two-sided polynomial BLEP residual around a discontinuity. */
  inline T blep(T t) const {
    if (inc_ <= T(0.0)) return T(0.0);
    if (t < inc_) {
      const T x = t / inc_;
      return x + x - x * x - T(1.0);
    }
    if (t > T(1.0) - inc_) {
      const T x = (t - T(1.0)) / inc_;
      return x * x + x + x + T(1.0);
    }
    return T(0.0);
  }
  T sr_ = T(48000.0), inc_ = T(0.0), phase_ = T(0.0), tri_ = T(0.0);
};

/** Oscillator in float, the form every plugin written before the templates
 *  uses; OscillatorT<double> is the same processor in double. */
using Oscillator = OscillatorT<float>;

// ── Envelopes + dynamics ─────────────────────────────────────────────────────

/** Peak envelope follower with independent attack/release. */
template <typename T>
class EnvFollowerT {
public:
  /** Sample rate in Hz (48 kHz until set, and if not above 1: a negative
   *  rate made both coefficients above 1, and the envelope grew without
   *  bound). Call setTimes() after it: the coefficients are worked out
   *  there, from this rate. */
  void setSampleRate(T sr) { sr_ = ::sonore::detail::usableSampleRate(sr); }
  /** Attack and release time constants in ms, each floored at 0.01. Until
   *  this is called both are instant and process() returns |x|. Two exp()
   *  per call. */
  void setTimes(T attackMs, T releaseMs) {
    aA_ = std::exp(-T(1.0) / (T(0.001) * (attackMs > T(0.01) ? attackMs : T(0.01)) * sr_));
    aR_ = std::exp(-T(1.0) / (T(0.001) * (releaseMs > T(0.01) ? releaseMs : T(0.01)) * sr_));
  }
  /** One sample: returns the envelope of |x|, a linear amplitude, rising at
   *  the attack rate while |x| is above the envelope and falling at the
   *  release rate otherwise. */
  inline T process(T x) {
    const T r = std::fabs(x);
    const T a = r > env_ ? aA_ : aR_;
    env_ = flushDenormalT(r + a * (env_ - r));
    return env_;
  }
  /** The envelope after the last process(), without stepping. */
  T value() const { return env_; }
  /** Back to 0, as after silence; the times stay. */
  void reset() { env_ = T(0.0); }

private:
  T sr_ = T(48000.0), aA_ = 0, aR_ = 0, env_ = 0;
};

/** EnvFollower in float, the form every plugin written before the templates
 *  uses; EnvFollowerT<double> is the same processor in double. */
using EnvFollower = EnvFollowerT<float>;

/** The fraction of the way still left after one sample of towardsSustain(), at
 *  `sampleRate` Hz: a 5 ms time constant. */
inline float sustainGlide(float sampleRate) { return std::exp(-1.0f / (0.005f * sampleRate)); }

/**
 * A held envelope's next level, on its way to a sustain somebody is turning.
 *
 * It was wherever the knob was from one sample to the next, and the knob is
 * heard once a block: a click a block for as long as it moved. `keep` is
 * sustainGlide(); it lands exactly, and stays.
 */
inline float towardsSustain(float level, float sustain, float keep) {
  const float left = level - sustain;
  return std::fabs(left) < 1e-4f ? sustain : sustain + left * keep;
}

/** ADSR in seconds, exponential-ish segments. Drives one voice's amplitude. */
class ADSR {
public:
  /** The envelope's settings, as the reference's ADSR::Parameters has them:
   *  attack, decay and release in seconds, sustain a level 0..1. The attack
   *  is a straight ramp to 1 from wherever the level is; decay and release
   *  are exponential, and their time is the time to fall 60 dB, so the
   *  number on the control is the number a meter reads. */
  struct Parameters {
    ///@{
    /** 10 ms attack, 100 ms decay, sustain 0.8, 200 ms release by default.
     *  A time at or under 0.1 ms takes a sample or two. Sustain is not
     *  clamped: a level above 1 makes the decay rise to it. */
    float attack = 0.01f, decay = 0.1f, sustain = 0.8f, release = 0.2f;
    ///@}
  };
  /** Idle at level 0, at 48 kHz with the default Parameters. */
  ADSR() { updateCoefficients(); }
  /** Sample rate in Hz (48 kHz if not above 1). The segments are worked out
   *  again, so this may come before or after setParameters(). */
  void setSampleRate(float sr) {
    sr_ = ::sonore::detail::usableSampleRate(sr);
    updateCoefficients();
  }
  /** New settings, from the next sample, mid-note too: a segment already
   *  running carries on at its new rate, toward the new sustain, and a note
   *  already held at the old one glides there in a few milliseconds. Three exp()
   *  per call, so once per block rather than per sample. */
  void setParameters(const Parameters& p) {
    p_ = p;
    // A sustain that is not finite is none. The level decays toward it and
    // became NaN; a NaN level never reaches a target or falls under the
    // release floor, so the voice sounded NaN and stayed active through
    // noteOff and the next noteOn alike, until reset(). The times need no
    // such line: a NaN fails their "long enough" tests and takes the floor.
    if (!std::isfinite(p_.sustain)) p_.sustain = 0.0f;
    updateCoefficients();
  }
  /** Start the attack, from the current level: a retriggered note ramps up
   *  from where the voice is instead of clicking to zero first. */
  void noteOn() { stage_ = Attack; }
  /** Start the release from the current level, whatever the stage; nothing
   *  when idle. */
  void noteOff() { if (stage_ != Idle) stage_ = Release; }
  /** False when idle: before the first noteOn(), after reset(), and once a
   *  release falls under -80 dB, about 1.33 times the release time from
   *  full level. A voice is free to reuse when this is false. */
  bool isActive() const { return stage_ != Idle; }
  /** Idle at level 0 at once, with no release: for a voice being reused or
   *  a transport reset, where a tail is not wanted. */
  void reset() { stage_ = Idle; level_ = 0.0f; }

  /** Advance one sample and return the level (0 when idle, 1 at the top of
   *  the attack): the gain for that sample of the voice. */
  inline float getNextSample() {
    switch (stage_) {
      case Attack: {
        level_ += attackStep_;
        if (level_ >= 1.0f) { level_ = 1.0f; stage_ = Decay; }
        break;
      }
      case Decay: {
        level_ = p_.sustain + decayK_ * (level_ - p_.sustain);
        if (std::fabs(level_ - p_.sustain) < 1e-4f) { level_ = p_.sustain; stage_ = Sustain; }
        break;
      }
      case Sustain:
        level_ = towardsSustain(level_, p_.sustain, sustainK_);
        break;
      case Release: {
        level_ *= releaseK_;
        // -80 dB is inaudible and frees the voice promptly; waiting for a
        // literal zero would keep a stolen voice busy for no audible reason.
        if (level_ < 1e-4f) { level_ = 0.0f; stage_ = Idle; }
        break;
      }
      case Idle:
      default:
        level_ = 0.0f;
        break;
    }
    return level_;
  }

private:
  enum Stage { Idle, Attack, Decay, Sustain, Release };

  /** Exponential segments use the -60 dB convention: the declared time IS the
   *  time to fall 60 dB (ln(1000) = 6.908). Without this the numbers on the
   *  control mean nothing measurable, and `release` is exactly what the
   *  acceptance probe measures on a shipped synth. */
  static constexpr float kDecay60 = 6.907755f;
  /** Worked out when the settings or the rate change, not per sample: the
   *  envelope runs on every sample of every voice, and decay and release
   *  were an exp() each time. */
  void updateCoefficients() {
    attackStep_ = 1.0f / (p_.attack > 1e-4f ? p_.attack * sr_ : 1.0f);
    decayK_ = std::exp(-kDecay60 / (p_.decay > 1e-4f ? p_.decay * sr_ : 1.0f));
    releaseK_ = std::exp(-kDecay60 / (p_.release > 1e-4f ? p_.release * sr_ : 1.0f));
    sustainK_ = sustainGlide(sr_);
  }

  Stage stage_ = Idle;
  float sr_ = 48000.0f, level_ = 0.0f;
  Parameters p_{};
  float attackStep_ = 0.0f, decayK_ = 0.0f, releaseK_ = 0.0f, sustainK_ = 0.0f;
};

/** Feed-forward compressor with a peak detector, soft knee and makeup.
 *  `gainReduction()` reports the last computed GR in positive dB, as every
 *  dynamics class here does; the acceptance gates measure exactly this
 *  number. */
template <typename T>
class CompressorT {
public:
  /** -18 dB threshold, 4:1, a 6 dB knee, no makeup, and the detector's
   *  10 ms attack and 100 ms release, at 48 kHz. The times used to wait for
   *  setSampleRate() or setAttack()/setRelease(): until then the detector
   *  followed the peak sample by sample, and a 100 Hz tone over the
   *  threshold came out with its gain modulated at 200 Hz. */
  CompressorT() {
    refreshQuiet();
    setSampleRate(T(48000.0));
  }
  /** Sample rate in Hz (48 kHz if not above 1, as EnvFollower takes it);
   *  works the detector's attack and release out again for it (10 ms and
   *  100 ms unless set). */
  void setSampleRate(T sr) {
    sr_ = ::sonore::detail::usableSampleRate(sr);
    env_.setSampleRate(sr_);
    env_.setTimes(attackMs_, releaseMs_);
    threshold_.setSampleRate(sr_);
    slope_.setSampleRate(sr_);
    makeup_.setSampleRate(sr_);
  }
  /** Threshold in dBFS: where the knee is centred. Threshold, ratio and
   *  makeup glide once audio runs (see Glide), as in the other compressors:
   *  moved in one sample, each stepped the gain, a click. */
  void setThreshold(T db) { move(threshold_, db); }
  /** Ratio, n:1 above the threshold; under 1 is taken as 1, no compression,
   *  and so is a NaN, which the old `ratio < 1` test let through: every gain
   *  above the knee came out NaN, and so did the output. There is no
   *  infinite setting: a very large ratio is a limiter's curve. Glides as
   *  its slope, 1/n - 1. */
  void setRatio(T ratio) { move(slope_, ratio >= T(1.0) ? T(1.0) / ratio - T(1.0) : T(0.0)); }
  /** Knee width in dB, centred on the threshold (half below, half above);
   *  0 is a hard knee, a negative width is taken as 0, and so is one that is
   *  not a finite number: an infinite knee put NaN on every sample. */
  void setKnee(T db) {
    kneeDb_ = db > T(0.0) && std::isfinite(db) ? db : T(0.0);
    refreshQuiet();
  }
  /** The detector's attack time constant in ms (floored at 0.01). Two exp()
   *  per call. */
  void setAttack(T ms) { attackMs_ = ms; env_.setTimes(attackMs_, releaseMs_); }
  /** The detector's release time constant in ms (floored at 0.01). Two
   *  exp() per call. */
  void setRelease(T ms) { releaseMs_ = ms; env_.setTimes(attackMs_, releaseMs_); }
  /** Gain after the compression, in dB, applied to every sample. Glides once
   *  audio runs. */
  void setMakeup(T db) { move(makeup_, db); }
  /** Clear the detector and the reported gain reduction, and land the glides;
   *  the settings stay. */
  void reset() {
    env_.reset();
    grDb_ = T(0.0);
    threshold_.snap();
    slope_.snap();
    makeup_.snap();
    moving_ = true;
    refreshQuiet();
  }

  /** Compute the gain for this sample from a (possibly external) detector input. */
  inline T computeGain(T detector) {
    if (moving_) glide();
    const T level = env_.process(detector);
    // Below where the knee starts the reduction is exactly zero and the gain
    // is the makeup, a constant: a log and a pow every sample, for nothing,
    // in the range a compressor spends most of its time in.
    if (level < quietBelow_) {
      grDb_ = T(0.0);
      return quietGain_;
    }
    const T levelDb = gainToDbT(level);
    const T over = levelDb - threshold_.now;
    T grDb = T(0.0);
    if (kneeDb_ > T(0.0) && over > -kneeDb_ * T(0.5) && over < kneeDb_ * T(0.5)) {
      // Quadratic soft knee across the transition band.
      const T t = over + kneeDb_ * T(0.5);
      grDb = slope_.now * (t * t) / (T(2.0) * kneeDb_);
    } else if (over > T(0.0)) {
      grDb = slope_.now * over;
    }
    grDb_ = grDb;
    return dbToGainT(grDb + makeup_.now);
  }
  /** One sample, compressed by its own level: x times computeGain(x). For a
   *  sidechain, or one gain for linked channels, call computeGain() with the
   *  detector signal and multiply each channel by it. */
  inline T process(T x) { return x * computeGain(x); }
  /** Gain reduction in dB, POSITIVE (6 means 6 dB quieter), which is what a
   *  meter reads and what every other dynamics class here reports. The signed
   *  gain change is `-gainReduction()`. */
  T gainReduction() const { return grDb_ < T(0.0) ? -grDb_ : T(0.0); }

private:
  T sr_ = T(48000.0);
  GlideT<T> threshold_{-T(18.0), -T(18.0)}, makeup_{T(0.0), T(0.0)}; // dB
  GlideT<T> slope_{-T(0.75), -T(0.75)}; // 1/ratio - 1, at the default 4:1
  T kneeDb_ = T(6.0);
  T attackMs_ = T(10.0), releaseMs_ = T(100.0), grDb_ = T(0.0);
  /** The level under which the knee has not begun, a hair inside it so the
   *  shortcut never claims a sample the curve would have touched, and the
   *  gain there. */
  T quietBelow_ = T(0.0), quietGain_ = T(1.0);
  void refreshQuiet() {
    quietBelow_ = dbToGainT(threshold_.now - kneeDb_ * T(0.5)) * T(0.9999);
    quietGain_ = dbToGainT(T(0.0) + makeup_.now);
  }
  /** A glide has somewhere to go, or has not begun. Once they have all landed
   *  a sample costs this one test. */
  bool moving_ = true;
  void move(GlideT<T>& control, T to) {
    control.set(to);
    if (control.now != control.target) moving_ = true;
    if (!control.running) refreshQuiet();
  }
  void glide() {
    threshold_.next();
    slope_.next();
    makeup_.next();
    refreshQuiet();
    moving_ = threshold_.now != threshold_.target || slope_.now != slope_.target ||
              makeup_.now != makeup_.target;
  }
  EnvFollowerT<T> env_;
};

/** Compressor in float, the form every plugin written before the templates
 *  uses; CompressorT<double> is the same processor in double. */
using Compressor = CompressorT<float>;

// ── Delay + space ────────────────────────────────────────────────────────────

/**
 * Fractional delay line. MaxSamples is a compile-time bound so the buffer is
 * inline and nothing allocates.
 *
 * TWO reads, and choosing between them is not a matter of taste:
 *
 *   read()       linear. Correct for a delay whose length does not move --
 *                a reverb comb, a lookahead buffer. Costs nothing there.
 *   readCubic()  third-order. For a delay that SWEEPS. Linear interpolation's
 *                magnitude response depends on the fractional part, so moving
 *                the delay moves a lowpass along with it.
 *
 * The difference, measured through a 3 ms sweep at 48 kHz: nothing below
 * 2 kHz, 0.66 dB at 8 kHz, 1.58 dB at 16 kHz. A STATIC fractional delay
 * lowpasses too, by a fixed amount: at 10.5 samples, 8 kHz is -1.25 dB
 * through read() and -0.23 dB through readCubic(). At a whole-sample delay
 * both are exact.
 *
 * And a third, which is a different trade rather than a better one:
 *
 *   readThiran() first-order allpass (Thiran). Its magnitude is flat BY
 *                CONSTRUCTION at every frequency and every fraction (within
 *                5e-8 in float, measured) -- the one read here
 *                that does not lowpass a half-sample delay -- and its delay is
 *                exact at DC. The price is phase: the delay drifts with
 *                frequency (dispersion), and because it is recursive it has a
 *                state, so each read head needs its own ThiranState and must
 *                be read once per sample. The read for a fractional delay
 *                inside a FEEDBACK loop -- a waveguide string, a tuned comb --
 *                where a lowpass on every pass would decay the high partials
 *                and detune the loop.
 */
template <int MaxSamples, typename T = float>
class DelayLine {
public:
  /**
   * One Thiran read head's memory: the allpass's previous output, and the
   * delay it was last read at.
   *
   * Separate from the line because one line can feed several heads (the
   * crossfade in delay.h opens a second one) and each recursion needs its
   * own past. The line keeps one for readThiran(float) and resets it with
   * itself; a head declared outside the line is reset by its owner.
   */
  struct ThiranState {
    T y1 = T(0.0);          ///< the allpass's previous output
    T lastDelay = -T(1.0);  ///< negative: nothing read since reset, so seed
    T coefficient = T(0.0); ///< the allpass's a, cached while the delay holds still
    int integerPart = 1;      ///< N, the whole samples read straight from the buffer
    /** Forget the past: the next read seeds itself, as a head just opened
     *  does. A head kept outside the line is reset by its owner, with the
     *  line. */
    void reset() {
      y1 = T(0.0);
      lastDelay = -T(1.0);
    }
  };

  /** The spline used by readCubic(). Declared here rather than pulled from
   *  shaping.h because dsp.h defines DelayLine BEFORE that header is
   *  chained in: the alternative is a circular include. */
  static inline T catmullRomTap(T y0, T y1, T y2, T y3, T frac) {
    // Forwarded, not copied. The same cubic lived here and in the
    // interpolator family, which is one copy too many for a rule this SDK has
    // already watched drift once.
    return CatmullRomKernel::at4(y0, y1, y2, y3, frac);
  }

  /** Silence the whole buffer and reset the line's own Thiran head:
   *  MaxSamples writes, so from prepare() or a transport reset rather than
   *  every block for a long line. No allocation. */
  void reset() {
    for (int i = 0; i < MaxSamples; ++i) buf_[i] = T(0.0);
    w_ = 0;
    thiran_.reset();
  }
  /** Write the next sample, over the oldest one. Once per sample; every
   *  read counts its delay back from the last sample written. */
  inline void write(T x) {
    buf_[w_] = x;
    if (++w_ >= MaxSamples) w_ = 0;
  }

  /**
   * Read through a first-order Thiran allpass. Call ONCE PER SAMPLE per head,
   * on the same side of write() every time, like every other read here.
   *
   * The delay is split into an integer part N read straight from the buffer
   * and a fraction d that the allpass  H(z) = (a + z^-1) / (1 + a z^-1),
   * a = (1 - d) / (1 + d)  supplies; its group delay at DC is exactly d.
   *
   * The split keeps d in [0.618, 1.618), not [0, 1). The pole sits at -a, and
   * a fraction near zero puts it near -1: a filter that rings for hundreds of
   * samples after every change, with the rounding error ringing along. At
   * the golden-ratio bounds a is +-0.236 at worst -- symmetric, so neither
   * end is the bad one -- and any disturbance is gone 12.5 dB per sample.
   * The one place it cannot hold is the bottom of the range: a delay
   * between 1 and 1.618 samples has no buffer sample to borrow from, and
   * rings longer there.
   *
   * Two things a recursive read has to get right that a stateless one gets
   * free:
   *   - a delay that SLIDES needs nothing: the two taps are read at absolute
   *     delays N and N+1, so the previous output is still a valid sample of
   *     the same signal when N steps;
   *   - a delay that JUMPS (a preset, a tap-tempo, a head that has just been
   *     opened) would feed the recursion an output from somewhere else in
   *     the buffer. A move of a sample or more reseeds the state with what
   *     the previous output would have been at the NEW delay, so the first
   *     sample out is not a transient.
   * The corollary: a head that moves a whole sample EVERY sample -- an
   * octave-up pitch shift -- is reseeded every sample and is no longer an
   * allpass. That is readCubic()'s job.
   */
  inline T readThiran(T delaySamples, ThiranState& state) const {
    // A NaN delay is the shortest, as in readCubic; this read holds state,
    // so a NaN here would also stay in it.
    const T d = delaySamples == delaySamples
                        ? clampT<T>(delaySamples, T(1.0), (T) (MaxSamples - 3))
                        : T(1.0);
    if (d != state.lastDelay) {
      int n = (int) d; // d >= 1, so truncation is floor
      T frac = d - (T) n;
      // n > 1 keeps the integer tap inside the written region. An exact
      // integer is the exception: frac becomes 1, the coefficient 0, and the
      // read is the plain sample at N+1 whatever N is.
      if (frac < kThiranLow && (n > 1 || frac == T(0.0))) {
        --n;
        frac += T(1.0);
      }
      state.coefficient = (T(1.0) - frac) / (T(1.0) + frac);
      state.integerPart = n;
      const bool jumped = state.lastDelay < T(0.0) || std::fabs(d - state.lastDelay) >= T(1.0);
      state.lastDelay = d;
      if (jumped) state.y1 = read(d + T(1.0));
    }
    int i1 = w_ - state.integerPart - 1; // delay N+1
    if (i1 < 0) i1 += MaxSamples;
    // Delay N. At N == 0 the coefficient is exactly 0 and the slot is never
    // weighed -- but buf_[w_] is the OLDEST sample, so read a written one.
    int i0 = state.integerPart > 0 ? i1 + 1 : i1;
    if (i0 >= MaxSamples) i0 -= MaxSamples;
    const T y = state.coefficient * (buf_[i0] - state.y1) + buf_[i1];
    state.y1 = y;
    return y;
  }
  /** The same, through the line's own head: reset() clears it. */
  inline T readThiran(T delaySamples) { return readThiran(delaySamples, thiran_); }

  /** Read with THIRD-ORDER interpolation. This is what a modulated delay
   *  should use: linear interpolation's response changes with the fraction,
   *  so sweeping the delay sweeps a lowpass along with it. */
  inline T readCubic(T delaySamples) const {
    // A NaN read position became an index far outside the buffer: a NaN
    // delay -- an LFO fed a NaN depth, a parameter divided by zero -- reads
    // as the shortest delay instead. clampf() now sends NaN there itself;
    // the test stays where an index is at stake.
    const T d = delaySamples == delaySamples
                        ? clampT<T>(delaySamples, T(2.0), (T) (MaxSamples - 3))
                        : T(2.0);
    // The read point in whole samples and a fraction, kept apart (see
    // split()). It was w_ - d in one float, wrapped by adding MaxSamples:
    // that also rounded EXACTLY onto MaxSamples, one past the array, when a
    // modulated delay put w_ a hair under d -- UBSan's find.
    T frac;
    const int i1 = split(d, frac);
    // Neighbours wrapped by a compare, not a modulo: three signed `%` per
    // read was most of the arithmetic outside the spline itself, and every
    // modulated delay -- chorus, flanger, vibrato, the pitch shifter's two
    // heads -- pays it per sample.
    const int i0 = i1 > 0 ? i1 - 1 : MaxSamples - 1;
    int i2 = i1 + 1;
    if (i2 >= MaxSamples) i2 -= MaxSamples;
    int i3 = i1 + 2;
    if (i3 >= MaxSamples) i3 -= MaxSamples;
    return catmullRomTap(buf_[i0], buf_[i1], buf_[i2], buf_[i3], frac);
  }

  /** Linear read, `delaySamples` back: 1 is the sample last written, so a
   *  read BEFORE write() (as tap() does) delays by exactly that many
   *  samples, and a read after it by one fewer. Held to 1 .. MaxSamples - 2;
   *  a NaN reads at 1. For a delay that does not move (see the class). */
  inline T read(T delaySamples) const {
    const T d = delaySamples == delaySamples // NaN: see readCubic
                        ? clampT<T>(delaySamples, T(1.0), (T) (MaxSamples - 2))
                        : T(1.0);
    T frac;
    const int i0 = split(d, frac);
    int i1 = i0 + 1;
    if (i1 >= MaxSamples) i1 -= MaxSamples;
    return buf_[i0] + frac * (buf_[i1] - buf_[i0]);
  }
  /** read(delaySamples), then write(x): one sample through a delay of
   *  `delaySamples`, linearly interpolated. Returns the delayed sample. */
  inline T tap(T delaySamples, T x) {
    const T y = read(delaySamples);
    write(x);
    return y;
  }

private:
  // The golden-ratio split point: (1 - d)/(1 + d) is +0.236 at 0.618 and
  // -0.236 at 1.618.
  static constexpr T kThiranLow = T(0.618034);

  /** Where a read at delay `d` (at least 1) lands: the index of the sample
   *  at or before the read point, and how far past it the point sits.
   *
   *  The whole samples are integers and the fraction is d's own, so the
   *  fraction is as fine in a long line as in a short one. Worked as one
   *  float, w_ - d, it had the precision of a number the size of the line
   *  -- a sixty-fourth of a sample past 131072, an eighth past 2^20 -- and
   *  rounded by an amount that moved as the write point went round: a
   *  static 100.3-sample read of a 5 kHz tone through the cubic tap was
   *  0.037 off in a 2^21-sample line, against 0.005 in a short one. */
  inline int split(T d, T& frac) const {
    const int whole = (int) d; // d >= 1, so truncation is floor
    const T part = d - (T) whole; // exact
    int i = w_ - whole;
    frac = T(0.0);
    if (part > T(0.0)) {
      --i;
      frac = T(1.0) - part;
    }
    if (i < 0) i += MaxSamples;
    return i;
  }

  T buf_[MaxSamples] = {T(0.0)};
  int w_ = 0;
  ThiranState thiran_;
};

/** Schroeder allpass: the diffusion element of a reverb. */
template <int MaxSamples, typename T = float>
class Allpass {
public:
  /** Silence the delay line (MaxSamples writes). */
  void reset() { line_.reset(); }
  /** Delay in samples, which the line holds to 1 .. MaxSamples - 2, and
   *  gain `g`, held to -0.95 .. 0.95: the nearer to +-1, the longer its
   *  echoes ring. Pass a WHOLE number of samples: the read is linear, a
   *  lowpass at a fraction, and here it is applied on every trip round the
   *  loop. 100 samples and 0.5 until set. */
  void set(T delaySamples, T g) { d_ = delaySamples; g_ = clampT<T>(g, -T(0.95), T(0.95)); }
  /** One sample through the allpass; returns it. Flat in magnitude once
   *  settled, smeared in time. */
  inline T process(T x) {
    const T delayed = line_.read(d_);
    const T v = x + g_ * delayed;
    line_.write(flushDenormalT(v));
    return delayed - g_ * v;
  }

private:
  DelayLine<MaxSamples, T> line_;
  T d_ = T(100.0), g_ = T(0.5);
};

/** Feedback comb with damping: the tail element of a Schroeder/Moorer reverb. */
template <int MaxSamples, typename T = float>
class Comb {
public:
  /** Silence the delay line (MaxSamples writes) and the damping filter. */
  void reset() { line_.reset(); damp_.reset(); }
  /** The loop's length in samples (the line holds it to 1 .. MaxSamples - 2),
   *  `feedback` held to 0 .. 0.98 (higher rings longer), and the corner of
   *  the lowpass in the loop, `dampingHz` at sample rate `sr`: the lower it
   *  is, the faster the highs die. Pass a WHOLE number of samples, for the
   *  reason Allpass gives. One tan() per call. */
  void set(T delaySamples, T feedback, T dampingHz, T sr) {
    d_ = delaySamples;
    fb_ = clampT<T>(feedback, T(0.0), T(0.98));
    damp_.setSampleRate(sr);
    damp_.setCutoff(dampingHz);
  }
  /** One sample: returns the line's output, and writes the input plus the
   *  damped output times the feedback back into it. Until set(): 1000
   *  samples at 0.7 feedback. */
  inline T process(T x) {
    const T y = line_.read(d_);
    line_.write(flushDenormalT(x + fb_ * damp_.lp(y)));
    return y;
  }

private:
  DelayLine<MaxSamples, T> line_;
  OnePoleT<T> damp_;
  T d_ = T(1000.0), fb_ = T(0.7);
};

// ── Utility ──────────────────────────────────────────────────────────────────

/**
 * How two gains share a position that moves from one side to the other: the
 * pan laws of a mixing desk, and the same thing for a dry/wet control, which
 * pans between two signals instead of two speakers.
 *
 * Named by where the CENTRE lands, because that is the whole difference. Two
 * UNCORRELATED signals (or one panned into a room) add in power, so a law
 * whose two gains keep a^2 + b^2 = 1 holds the loudness constant: -3 dB.
 * Two CORRELATED signals -- a mono source summed to mono, or a dry signal and
 * a wet one that is mostly the dry signal delayed a little -- add in
 * amplitude, so the law that holds them constant keeps a + b = 1: -6 dB.
 * Desks compromised at -4.5 dB. None is wrong; each is right for something.
 */
enum class PanLaw {
  /** sin/cos: -3 dB at the centre, a^2 + b^2 = 1 everywhere. The default
   *  wherever a law is chosen. */
  ConstantPower,
  /** 1 - p and p: -6 dB at the centre, a + b = 1. Right for correlated
   *  signals, and for a crossfade between two takes of the same thing. */
  Linear,
  /** Both at unity at the centre, only the far side turned down: 0 dB. A
   *  balance control, and a dry/wet that keeps the dry at full level up to
   *  the middle. */
  Balance,
  /** sin/cos to the power 1.5: -4.5 dB, the desk compromise. */
  Sine4_5dB,
  /** sin^2/cos^2: -6 dB like Linear, a + b = 1 too, on a smooth curve. */
  Sine6dB,
  /** sqrt(1 - p), sqrt(p): -3 dB like ConstantPower, a^2 + b^2 = 1, with a
   *  steeper start. */
  SquareRoot3dB,
  /** (1 - p)^0.75, p^0.75: -4.5 dB. */
  SquareRoot4_5dB,
};

/** The two gains of `law` at `position`, 0 (all `a`, none `b`) .. 1 (all `b`),
 *  held to that range. ConstantPower is exactly the cos/sin the Panner and
 *  the DryWetMixer have always computed. */
template <typename T>
inline void panLawGains(PanLaw law, T position, T& a, T& b) {
  const T p = clampT<T>(position, T(0.0), T(1.0));
  switch (law) {
  case PanLaw::Linear:
    a = T(1.0) - p;
    b = p;
    return;
  case PanLaw::Balance: {
    const T twoA = T(2.0) * (T(1.0) - p), twoB = T(2.0) * p;
    a = twoA < T(1.0) ? twoA : T(1.0);
    b = twoB < T(1.0) ? twoB : T(1.0);
    return;
  }
  case PanLaw::SquareRoot3dB:
    a = std::sqrt(T(1.0) - p);
    b = std::sqrt(p);
    return;
  case PanLaw::SquareRoot4_5dB: {
    // x^0.75 as sqrt(x) * sqrt(sqrt(x)): two square roots, correctly rounded
    // on every platform, where std::pow is only as good as its library.
    const T ra = std::sqrt(T(1.0) - p), rb = std::sqrt(p);
    a = ra * std::sqrt(ra);
    b = rb * std::sqrt(rb);
    return;
  }
  default:
    break;
  }
  const T c = std::cos(p * piT<T> * T(0.5));
  const T s = std::sin(p * piT<T> * T(0.5));
  switch (law) {
  case PanLaw::Sine4_5dB: {
    // cos(pi/2) in floating point is a hair below zero, and a square root
    // of it is a NaN; the gain there is 0.
    const T cc = c > T(0.0) ? c : T(0.0), ss = s > T(0.0) ? s : T(0.0);
    a = cc * std::sqrt(cc);
    b = ss * std::sqrt(ss);
    return;
  }
  case PanLaw::Sine6dB:
    a = c * c;
    b = s * s;
    return;
  default:
    a = c;
    b = s;
    return;
  }
}

/** Equal-power dry/wet mixer. Keeps perceived level constant across the sweep,
 *  which is what stops "more effect" from also meaning "louder". setLaw()
 *  picks another of PanLaw's curves: Linear (a + b = 1) for a wet path that
 *  is mostly the dry signal delayed a little, where equal power would bulge
 *  3 dB at the middle, or Balance for "the dry stays at full level until
 *  halfway". */
template <typename T>
class DryWetMixerT {
public:
  /** All dry: a mix of 0. */
  DryWetMixerT() = default;
  /** Landed on `mix` (see setMix()), not gliding to it: what an effect
   *  whose default mix is not 0 holds its mixer as. */
  explicit DryWetMixerT(T mix) { setMix(mix); }
  /** The glide's length against the rate it runs at. Left alone it is 960
   *  calls: 20 ms at 48 kHz, 5 at 192 -- smoothing either way. */
  void setSampleRate(T sr, T ms = T(20.0)) {
    const T n = T(0.001) * (ms > T(0.1) ? ms : T(0.1)) * ::sonore::detail::usableSampleRate(sr);
    k_ = T(1.0) - std::exp(-T(1.0) / n);
  }
  /** A new mix GLIDES in once audio is running. It used to land in one
   *  sample, and a mix knob automated on a delay stepped the output 52
   *  times its largest natural step -- on every reverb, the chorus and the
   *  phaser alike. Set before the first process(), or after snap(), it
   *  lands at once: a starting mix is a setting, not a movement. */
  void setMix(T mix) {
    mix_ = clampT<T>(mix, T(0.0), T(1.0));
    panLawGains(law_, mix_, dryTarget_, wetTarget_);
    if (!running_) snap();
  }
  /** The curve the two gains follow across the mix: PanLaw::ConstantPower
   *  (equal power) until set. A change of law glides like a change of mix
   *  once audio runs. */
  void setLaw(PanLaw law) {
    law_ = law;
    setMix(mix_);
  }
  /** The law setLaw() chose. */
  PanLaw law() const { return law_; }
  /** Land on the mix now: what a reset() means. */
  void snap() {
    dry_ = dryTarget_;
    wet_ = wetTarget_;
    running_ = false;
  }
  /** One sample of the mix, `dry` times cos(mix pi/2) plus `wet` times
   *  sin(mix pi/2) (or the two gains of the law setLaw() chose), taking a
   *  changing mix one glide step on. The glide steps per CALL: one mixer
   *  shared by two channels glides twice as fast as setSampleRate() says. */
  inline T process(T dry, T wet) {
    running_ = true;
    if (dry_ != dryTarget_ || wet_ != wetTarget_) {
      const T dry0 = dry_, wet0 = wet_;
      dry_ += (dryTarget_ - dry_) * k_;
      wet_ += (wetTarget_ - wet_) * k_;
      // Landed when both are within 1e-6 -- or when a step no longer moves
      // a gain at all. In float a glide toward 1 STALLS: once (1 - g) k is
      // under half a step of g, g + (1 - g) k rounds back to g, about 3e-5
      // short at the default glide, and it stayed there for good. A mix
      // automated back to 0 % then never gave back exactly the dry signal.
      const bool dryDone = std::fabs(dryTarget_ - dry_) < T(1e-6) || dry_ == dry0;
      const bool wetDone = std::fabs(wetTarget_ - wet_) < T(1e-6) || wet_ == wet0;
      if (dryDone && wetDone) {
        dry_ = dryTarget_;
        wet_ = wetTarget_;
      }
    }
    return dry_ * dry + wet_ * wet;
  }

private:
  T dry_ = T(1.0), wet_ = T(0.0), dryTarget_ = T(1.0), wetTarget_ = T(0.0);
  T k_ = T(0.00104112); // 1 - exp(-1/960)
  T mix_ = T(0.0);
  PanLaw law_ = PanLaw::ConstantPower;
  bool running_ = false;
};

/** DryWetMixer in float, the form every plugin written before the templates
 *  uses; DryWetMixerT<double> is the same processor in double. */
using DryWetMixer = DryWetMixerT<float>;

/**
 * A dry/wet mixer that DELAYS THE DRY PATH to match a wet path that is late.
 *
 * DryWetMixer above assumes the two signals are aligned. A wet path that runs
 * through an oversampler, a partitioned convolver or a look-ahead detector is
 * not: it comes out N samples late, and summing it against an undelayed dry
 * signal is adding a signal to a delayed copy of itself. That is a comb
 * filter (a row of notches every 1/N of the sample rate), and it is at its
 * worst at 50% mix, exactly where most users leave the control.
 *
 * There is a second failure that is easier to miss. A plugin whose wet path is
 * late usually DECLARES that latency, and the host then shifts the plugin's
 * whole output earlier to compensate. The dry signal was never late, so the
 * host has just pushed it early, against every other track in the session.
 *
 * Both of these were live in the convolution reverb example. It declared 512
 * samples of latency and the host test measured its output correlating with
 * the input at lag ZERO, r = 0.956: a host would have moved the dry signal
 * 10.7 ms ahead of the rest of the mix.
 *
 * Compensate the TECHNICAL latency only. A reverb's pre-delay is a deliberate
 * offset of the wet signal and must not be cancelled, and a minimum-phase
 * filter's group delay cannot be cancelled by a fixed shift at all.
 */
template <int MaxChannels = 2, int MaxLatency = 4096>
class CompensatedDryWetMixer {
public:
  /** The mix glide's length against the rate, as DryWetMixer::setSampleRate()
   *  takes them: 20 ms unless `ms` says otherwise, 960 samples until this is
   *  called. Call it from prepare(). */
  void setSampleRate(float sr, float ms = 20.0f) {
    for (DryWetMixer& m : mixer_) m.setSampleRate(sr, ms);
  }
  /** The mix, 0 (dry) .. 1 (wet), held to that range: equal-power, and
   *  gliding once audio runs, as DryWetMixer::setMix(). Each channel glides
   *  on its own, so a stereo pair takes the glide setSampleRate() set, not
   *  half of it: one glide shared by both channels was stepped twice a
   *  frame. */
  void setMix(float mix) {
    for (DryWetMixer& m : mixer_) m.setMix(mix);
  }
  /** The mix's curve, as DryWetMixer::setLaw(): equal power until set. */
  void setLaw(PanLaw law) {
    for (DryWetMixer& m : mixer_) m.setLaw(law);
  }

  /** How late the wet path is, in samples. Call from prepare(): it clears the
   *  delay buffer, which is not something to do while audio is running. */
  void setWetLatency(int samples) {
    latency_ = samples < 0 ? 0 : (samples > MaxLatency ? MaxLatency : samples);
    reset();
  }
  /** The dry delay in samples, as setWetLatency() held it: 0 .. MaxLatency. */
  int wetLatency() const { return latency_; }

  /** Silence the dry delays and land the mix on its target: MaxChannels
   *  times MaxLatency writes, so from prepare() or a transport reset, not
   *  per block. */
  void reset() {
    for (int c = 0; c < MaxChannels; ++c) {
      for (int i = 0; i < MaxLatency; ++i) dry_[c][i] = 0.0f;
      write_[c] = 0;
    }
    for (DryWetMixer& m : mixer_) m.snap();
  }

  /** One sample of ONE channel.
   *
   *  The channel is explicit and each carries its own write cursor and its
   *  own mix glide, so this is correct however the caller nests its loops. A
   *  single shared cursor would work only for `for each sample { for each
   *  channel }` and would interleave the channels' histories the other way
   *  round, a bug that sounds like a subtle stereo smear and is invisible in
   *  mono. A channel outside 0 .. MaxChannels - 1 is mixed undelayed, through
   *  one more glide that every such channel shares. */
  inline float process(int channel, float dry, float wet) {
    if (channel < 0 || channel >= MaxChannels) return mixer_[MaxChannels].process(dry, wet);
    if (latency_ == 0) return mixer_[channel].process(dry, wet);
    float* line = dry_[channel];
    int& w = write_[channel];
    const float delayed = line[w];
    line[w] = dry;
    if (++w >= latency_) w = 0;
    return mixer_[channel].process(delayed, wet);
  }

private:
  /** One glide per channel, and the last for channels out of range. */
  DryWetMixer mixer_[MaxChannels + 1];
  float dry_[MaxChannels][MaxLatency] = {};
  int write_[MaxChannels] = {};
  int latency_ = 0;
};

namespace detail {
// What a voice can do beyond the four methods VoiceManager requires, asked at
// compile time. A voice that has none of these is the voice it always was; one
// that has them gets the matching behaviour, with nothing to register.
template <typename V, typename = void>
struct VoiceRendersMono : std::false_type {};
template <typename V>
struct VoiceRendersMono<V, std::void_t<decltype(std::declval<V&>().render())>> : std::true_type {};
template <typename V, typename = void>
struct VoiceRendersBlock : std::false_type {};
template <typename V>
struct VoiceRendersBlock<V, std::void_t<decltype(std::declval<V&>().renderBlock(
                                (float*) nullptr, (float*) nullptr, 0))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceRendersStereo : std::false_type {};
template <typename V>
struct VoiceRendersStereo<V, std::void_t<decltype(std::declval<V&>().render(std::declval<float&>(),
                                                                           std::declval<float&>()))>>
    : std::true_type {};
template <typename V, typename = void>
struct VoiceHasLegato : std::false_type {};
template <typename V>
struct VoiceHasLegato<V, std::void_t<decltype(std::declval<V&>().legatoTo(0, 0.0f))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasPitchBend : std::false_type {};
template <typename V>
struct VoiceHasPitchBend<V, std::void_t<decltype(std::declval<V&>().setPitchBend(0.0f))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasTuning : std::false_type {};
template <typename V>
struct VoiceHasTuning<V, std::void_t<decltype(std::declval<V&>().setTuning(0.0f))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasPressure : std::false_type {};
template <typename V>
struct VoiceHasPressure<V, std::void_t<decltype(std::declval<V&>().setPressure(0.0f))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasBrightness : std::false_type {};
template <typename V>
struct VoiceHasBrightness<V, std::void_t<decltype(std::declval<V&>().setBrightness(0.0f))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasModWheel : std::false_type {};
template <typename V>
struct VoiceHasModWheel<V, std::void_t<decltype(std::declval<V&>().setModWheel(0.0f))>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasKill : std::false_type {};
template <typename V>
struct VoiceHasKill<V, std::void_t<decltype(std::declval<V&>().kill())>> : std::true_type {};
template <typename V, typename = void>
struct VoiceHasParamMod : std::false_type {};
template <typename V>
struct VoiceHasParamMod<V, std::void_t<decltype(std::declval<V&>().setParamMod(0, 0.0f))>>
    : std::true_type {};
template <typename V, typename = void>
struct VoiceHasParamModWide : std::false_type {};
template <typename V>
struct VoiceHasParamModWide<V, std::void_t<decltype(std::declval<V&>().setParamModWide(0, 0.0f))>>
    : std::true_type {};
/** Whether a voice manager handed to applyMidi() takes poly aftertouch. A
 *  plugin's own, not a VoiceManager, may have been written without it. */
template <typename M, typename = void>
struct ManagerHasKeyPressure : std::false_type {};
template <typename M>
struct ManagerHasKeyPressure<M, std::void_t<decltype(std::declval<M&>().keyPressure(0, 0.0f, 0))>>
    : std::true_type {};
} // namespace detail

/**
 * Polyphonic voice manager.
 *
 * `VoiceType` must expose `noteOn(int note, float velocity)`, `noteOff()`,
 * `bool isActive()` and `float render()`. That contract has not changed and
 * does not need to: everything below is bookkeeping this class does on the
 * voices' behalf, so a DSP written against the old four methods gains all of
 * it without being touched.
 *
 * A voice MAY offer more, and is found to at compile time:
 *
 *   void render(float& left, float& right)   a stereo voice: panned, spread
 *                                            unison. Used by render(l, r) and
 *                                            renderVoices(); may replace the
 *                                            mono render() altogether.
 *   void renderBlock(float* left, float* right, int numSamples)
 *                                            ADD this many samples to both
 *                                            buffers: a stretch between two
 *                                            events, the voice's own loop.
 *                                            renderBlock() and renderVoices()
 *                                            use it; may stand in for render().
 *   void legatoTo(int note, float velocity)  move to a new note WITHOUT
 *                                            retriggering: what Legato mode
 *                                            calls, and where a glide starts.
 *   void setPitchBend(float semitones)       the channel's pitch wheel.
 *   void setTuning(float semitones)          this note's own bend (MPE).
 *   void setPressure(float 0..1)             this note's pressure: its own, or
 *                                            its channel's aftertouch.
 *   void setBrightness(float 0..1)           this note's timbre (MPE CC 74).
 *   void setModWheel(float 0..1)             CC 1.
 *   void kill()                              silent now: All Sound Off, a
 *                                            host's choke of this note, or
 *                                            reset().
 *   void setParamMod(int param, float amount)
 *                                            a host's offset to parameter
 *                                            `param` for this note alone
 *                                            (CLAP polyphonic modulation),
 *                                            replacing the plugin-wide one;
 *   void setParamModWide(int param, float amount)
 *                                            and the plugin-wide offset, for
 *                                            every note without its own. The
 *                                            two together, or neither:
 *                                            NoteModulation (synth.h) keeps
 *                                            them for a voice.
 *
 * Four things here are the difference between a voice manager and a synth a
 * player will tolerate:
 *
 * WHICH voice gets stolen. Taking the oldest is the obvious rule and it is
 * the wrong one: in a held chord the oldest note is usually the bass, so a
 * ninth note on an eight-voice synth silences the root and the chord falls
 * apart. This steals in the order a listener misses least -- a voice already
 * released (its tail is the quietest thing sounding), then a repeat of the
 * same key, then the oldest voice that is neither the lowest nor the highest
 * note down. Bass and melody are the two lines an ear tracks, so they are the
 * last to go.
 *
 * HOW it gets stolen. Restarting a voice that is mid-waveform puts a step in
 * the output, and a step is a click: every stolen voice in a fast passage,
 * every retrigger of a mono line. So the voice's next couple of milliseconds
 * are rendered first, faded out with a raised cosine, and played out under
 * the new note, which starts at once in the same voice. The listener hears
 * the old note leave and the new one arrive, never the seam.
 *
 * The SUSTAIN PEDAL. Without it a piano-style patch is unplayable: the player
 * holds the pedal, lifts their hands, and everything stops. CC 64 does not
 * reach a voice on its own -- a voice knows nothing about pedals -- so the
 * manager holds the release back instead, which is exactly what the damper on
 * a real instrument does. Sostenuto (CC 66) is the same trick applied only to
 * what was already down when the pedal fell.
 *
 * MONO and LEGATO. A bass or a lead is played one note at a time, and what
 * makes it playable is what happens between notes: which of the keys held
 * down sounds (the last, the lowest or the highest), what happens when that
 * key comes up while another is still down (the line returns to it, as a
 * trill needs), and whether an overlapping note retriggers the envelope
 * (Mono) or slides into the new pitch without one (Legato, through the
 * voice's legatoTo(), which is where a glide starts).
 */
template <typename VoiceType, int MaxVoices = 8>
class VoiceManager {
  static_assert(MaxVoices >= 1, "a voice manager needs at least one voice");
  // How a voice renders is asked only where the manager renders it -- render()
  // and the steal fade -- so a DSP that mixes its voices itself (the sampler
  // reads each channel through render(channel)) keeps using the bookkeeping.
  static constexpr bool kCanRender =
      detail::VoiceRendersMono<VoiceType>::value || detail::VoiceRendersStereo<VoiceType>::value;
  // A stretch at a time: through the voice's own renderBlock(), or its
  // per-sample render() run in a loop.
  static constexpr bool kCanRenderBlock = kCanRender || detail::VoiceRendersBlock<VoiceType>::value;

public:
  /** How many voices there are, MaxVoices: the range voice() is indexed by. */
  static constexpr int kNumVoices = MaxVoices;
  /** "Whichever voice is playing this key, on any channel." The default for
   *  every lookup, so a plain MIDI keyboard behaves exactly as it always did. */
  static constexpr int kAnyChannel = -1;
  /** The keys Mono and Legato remember, newest last: more fingers than hands. */
  static constexpr int kMaxHeldNotes = 32;
  /** The longest steal fade, in samples: 2 ms at 192 kHz. */
  static constexpr int kMaxStealFade = 384;

  /** How notes share the voices. */
  enum class Mode {
    Poly,   ///< every note its own voice, up to polyphony()
    Mono,   ///< one voice; every note starts it again
    Legato, ///< one voice; a note played over a held one moves it without a restart
  };
  /** Which held key a mono line plays. */
  enum class NotePriority {
    Last, ///< the most recent key: what most synths and most players expect
    Low,  ///< the lowest key held: a bass line under a hand that wanders
    High, ///< the highest key held: a lead over sustained lower notes
  };

  /** Every voice idle, Poly, all of them usable, the steal fade timed for
   *  48 kHz until setSampleRate() says otherwise. */
  VoiceManager() { setSampleRate(48000.0); }

  /** Voice `i`, 0 .. kNumVoices - 1, unchecked: to set every voice's
   *  parameters, or to reach the one voiceForNote() found. */
  VoiceType& voice(int i) { return voices_[i]; }
  /** As above, read-only. */
  const VoiceType& voice(int i) const { return voices_[i]; }

  /** The rate the steal fade is timed against: 2 ms, so the same fade at any
   *  rate. Call from prepare(); before it, 48 kHz is assumed. */
  void setSampleRate(double sampleRate) {
    int n = sampleRate > 0.0 ? (int) (0.002 * sampleRate) : 96;
    if (n < 16) n = 16;
    if (n > kMaxStealFade) n = kMaxStealFade;
    fadeLength_ = n;
    // A raised cosine from 1 to 0: no corner where it starts, none where it
    // ends, which a linear ramp has at both.
    if constexpr (kCanRenderBlock)
      for (int k = 0; k < n; ++k)
        fade_[k] = 0.5f * (1.0f + std::cos(3.14159265358979f * (float) (k + 1) / (float) n));
  }
  /** The steal fade's length, in samples. */
  int stealFadeSamples() const { return fadeLength_; }

  /** How many voices notes may use, 1 .. kNumVoices: a "Voices" control.
   *  Voices above a lowered limit are released, not cut, and stealing then
   *  happens within the limit. */
  void setPolyphony(int voices) {
    const int n = voices < 1 ? 1 : (voices > MaxVoices ? MaxVoices : voices);
    // `i < MaxVoices` is always implied by polyphony_ and says so to a
    // compiler's bounds check, which cannot see that it is.
    for (int i = n; i < polyphony_ && i < MaxVoices; ++i) {
      held_[i] = false;
      pedalHeld_[i] = false;
      sostenuto_[i] = false;
      releaseSlot(i);
    }
    polyphony_ = n;
  }
  /** The limit setPolyphony() set; kNumVoices until then. */
  int polyphony() const { return polyphony_; }

  /** Poly, Mono or Legato. A change releases what is sounding: a chord has
   *  no single note to become, and a note left over from the old mode would
   *  have no key to end it. */
  void setMode(Mode mode) {
    if (mode == mode_) return;
    allNotesOff();
    mode_ = mode;
  }
  /** The mode setMode() last set; Poly until then. */
  Mode mode() const { return mode_; }

  /** Which held key a Mono or Legato line plays. */
  void setNotePriority(NotePriority priority) { priority_ = priority; }
  /** The priority setNotePriority() last set; Last until then. */
  NotePriority notePriority() const { return priority_; }

  /** Whether bend and pressure arrive as per-note expression (MPE, decoded
   *  by the wrapper into kExprTuning and kExprPressure) rather than as
   *  channel messages. On, applyMidi() leaves the pitch wheel and channel
   *  pressure to the expression path, which has already folded them into
   *  each note: applying them again would bend every note twice. */
  void setMpe(bool on) { mpe_ = on; }
  /** Whether setMpe() turned MPE on. */
  bool isMpe() const { return mpe_; }

  /** Start a note.
   *
   *  The CHANNEL is recorded, and that is not bookkeeping. MPE puts every
   *  finger on its own channel, so two fingers landing on the SAME key are two
   *  separate notes that arrive as (60, ch2) and (60, ch3). Without the
   *  channel this class could not tell them apart: lifting one finger released
   *  both, and a bend on one bent whichever voice was found first.
   *
   *  `noteId` is the host's name for this note, where it has one (CLAP): kept
   *  with the voice so voiceForNoteId() finds it and drainEndedNotes() can
   *  say when it is gone.
   *
   *  `velocity` is 0..1 and `channel` 0-based. */
  void noteOn(int note, float velocity, int channel = 0, int32_t noteId = -1) {
    if (mode_ != Mode::Poly) {
      monoNoteOn(note, velocity, channel, noteId);
      return;
    }
    // A key struck again while a pedal holds its last note -- the key is up,
    // the note sounds on the pedal's account -- releases that note first, as
    // the reference does and as a re-struck string is damped and struck
    // again. Each strike took a voice of its own and the pedal kept the old
    // ones, so a note repeated under the pedal stacked copies of itself: on
    // a sustaining envelope, four strikes were four voices at full level
    // until the pedal came up. The same key on another channel is another
    // finger (MPE) and is left alone.
    for (int i = 0; i < MaxVoices; ++i)
      if (notes_[i] == note && channels_[i] == channel && voices_[i].isActive() && !held_[i] &&
          !released_[i])
        releaseSlot(i);
    int slot = -1;
    for (int i = 0; i < polyphony_; ++i) {
      if (!voices_[i].isActive()) {
        slot = i;
        break;
      }
    }
    if (slot < 0) {
      slot = voiceToSteal(note, channel);
      steal(slot);
    }
    start(slot, note, velocity, channel, noteId);
  }
  /** Not callable with a whole-number velocity. MidiMessage::noteOn() takes
   *  (channel, note, velocity), and that order here compiled and started the
   *  channel number as a note, middle C at 60 times full velocity. */
  template <typename Velocity, typename std::enable_if<std::is_integral<Velocity>::value, int>::type = 0>
  void noteOn(int, Velocity, int = 0, int32_t = -1) = delete;

  /** The voice sounding this key on this channel, or -1.
   *
   *  Key AND channel, because that pair is what identifies a finger under
   *  MPE. kAnyChannel is right for a keyboard that puts everything on one
   *  channel and wrong for a controller that does not.
   *
   *  Not for an event that carries the host's note id, as an expression can:
   *  that may be about an older note on the same key, still in its release.
   *  forEachVoiceOf() finds the voices such an event is for.
   *
   *  The NEWEST such voice. A key struck again while its last note is still
   *  in its release tail sounds on two voices, and the first one found was
   *  usually the old tail: the new note's bend and pressure -- and the
   *  sampler's reset of its tuning at the note-on -- went to the voice that
   *  was dying, so the note being played kept whatever bend its voice last
   *  had and ignored the wheel. What arrives for a key and channel, with no
   *  id, is about the note most recently started there. */
  int voiceForNote(int note, int channel = kAnyChannel) const {
    int found = -1;
    for (int i = 0; i < MaxVoices; ++i)
      if (notes_[i] == note && voices_[i].isActive() &&
          (channel == kAnyChannel || channels_[i] == channel) &&
          (found < 0 || age_[i] > age_[found]))
        found = i;
    return found;
  }

  /** The voice playing the note the host named `noteId`, or -1: how a CLAP
   *  host addresses one note among several on the same key. */
  int voiceForNoteId(int32_t noteId) const {
    if (noteId < 0) return -1;
    for (int i = 0; i < MaxVoices; ++i)
      if (noteIds_[i] == noteId && voices_[i].isActive()) return i;
    return -1;
  }

  /** The key voice `i` is playing (or last played). */
  int noteOf(int i) const { return notes_[i]; }
  /** The 0-based channel voice `i`'s note came on. */
  int channelOf(int i) const { return channels_[i]; }
  /** The host's id for voice `i`'s note; -1 where there was none. */
  int32_t noteIdOf(int i) const { return noteIds_[i]; }

  /**
   * Call `f(i)` for every sounding voice an address reaches: a note named the
   * way CLAP names one, by the host's id, its key and its channel, -1 for
   * any. How expression (applyExpression()) and per-note modulation
   * (paramMod()) find their voices.
   *
   *  - A voice the host named answers to its id alone: an address for a note
   *    that has ended does not land on a newer note that happens to share its
   *    key and channel.
   *  - A voice with no name (a format with no note ids, or notes a DSP
   *    started itself) answers to a key and channel, and only to an address
   *    that gives a key.
   *  - A key reaches the note most recently started on it, on each channel:
   *    not a release tail the key was struck again over. Two fingers on one
   *    key are on two channels (MPE), and both are reached.
   *  - No key and no id: every note, on the channel or on all of them.
   */
  template <typename F>
  void forEachVoiceOf(int32_t noteId, int key, int channel, F&& f) {
    if (key < 0) {
      // No key: every note on the channel, or every note -- but a named
      // voice still answers only to its own name.
      for (int i = 0; i < MaxVoices; ++i) {
        if (!voices_[i].isActive() || (channel >= 0 && channels_[i] != channel)) continue;
        if (noteId >= 0 && noteIds_[i] != noteId) continue;
        f(i);
      }
      return;
    }
    // A key: first the newest voice on it on each channel, in one pass.
    int newest[16];
    for (int& n : newest) n = -1;
    for (int i = 0; i < MaxVoices; ++i) {
      if (!voices_[i].isActive() || notes_[i] != key || (channel >= 0 && channels_[i] != channel)) continue;
      const int c = channels_[i] & 15;
      if (newest[c] < 0 || age_[i] > age_[newest[c]]) newest[c] = i;
    }
    for (int i = 0; i < MaxVoices; ++i) {
      if (!voices_[i].isActive() || notes_[i] != key || (channel >= 0 && channels_[i] != channel)) continue;
      if (noteId >= 0 && noteIds_[i] >= 0) { // named: the id decides
        if (noteIds_[i] == noteId) f(i);
        continue;
      }
      // A key restarted after the host was told its note ended answers to no
      // name: an address naming the old note does not land on it.
      if (noteId >= 0 && noteIds_[i] == kNameReported) continue;
      if (newest[channels_[i] & 15] == i) f(i); // not a tail the key was struck over
    }
  }

  /**
   * A host's offset to parameter `param`, to each voice's `setParamMod()`
   * where it has one: CLAP's per-note modulation.
   *
   * An address that names a note (see forEachVoiceOf()) gives the notes it
   * reaches an amount of their own, through setParamMod(). One that names
   * no note at all -- every field -1 -- is the plugin-wide offset, which
   * goes to EVERY voice, sounding or not, through setParamModWide(): the
   * voice keeps it for the notes it plays, and a note's own amount replaces
   * it for that note, as CLAP has it (the host's per-note amount includes
   * the plugin-wide signal). NoteModulation (synth.h) keeps that for a
   * voice.
   *
   * In Mono and Legato a note's own offset is also kept with its key while
   * the key is down -- the last eight parameters' -- so a line that goes
   * back to the key brings it back. A voice without setParamMod() is left
   * alone.
   */
  void paramMod(int32_t noteId, int key, int channel, int param, float amount) {
    if constexpr (detail::VoiceHasParamMod<VoiceType>::value) {
      static_assert(detail::VoiceHasParamModWide<VoiceType>::value,
                    "a voice that takes a note's own modulation takes the plugin-wide one too: "
                    "void setParamModWide(int param, float amount) -- see NoteModulation");
      if (noteId < 0 && key < 0 && channel < 0) {
        for (int i = 0; i < MaxVoices; ++i) voices_[i].setParamModWide(param, amount);
        return;
      }
      forEachVoiceOf(noteId, key, channel, [&](int i) { voices_[i].setParamMod(param, amount); });
      for (int h = 0; h < stackSize_; ++h)
        if (heldAddressed(stack_[h], noteId, key, channel)) keepMod(stack_[h], param, amount);
    } else {
      (void) noteId;
      (void) key;
      (void) channel;
      (void) param;
      (void) amount;
    }
  }

  /** Voices sounding now, release tails included: what a voice meter shows
   *  and what CLAP's voice-info and a DSP's activeVoices() report. */
  int activeVoices() const {
    int n = 0;
    for (int i = 0; i < MaxVoices; ++i)
      if (voices_[i].isActive()) ++n;
    return n;
  }

  /** Lift a key. With a channel, only the finger that played it; without one,
   *  every voice on that key.
   *
   *  The KEY coming up and the NOTE ending are different events, and a pedal
   *  is what separates them. So this always records that the key is up, and
   *  only releases the voice when nothing is holding it. */
  void noteOff(int note, int channel = kAnyChannel) {
    if (mode_ != Mode::Poly) {
      monoNoteOff(note, channel);
      return;
    }
    for (int i = 0; i < MaxVoices; ++i)
      if (notes_[i] == note && voices_[i].isActive() &&
          (channel == kAnyChannel || channels_[i] == channel)) {
        held_[i] = false;
        if (sustainDown_ || sostenuto_[i]) {
          pedalHeld_[i] = true; // still sounding, on the pedal's account
        } else {
          releaseSlot(i);
        }
      }
  }

  /**
   * The damper pedal, CC 64.
   *
   * Down, a key coming up stops damping its string; up, everything the pedal
   * was holding is released at once. Notes played WHILE it is down are held
   * too -- that is the pedal, not a memory of which keys were down when it
   * fell, which is the other pedal.
   */
  void sustainPedal(bool down) {
    sustainDown_ = down;
    if (down) return;
    for (int i = 0; i < MaxVoices; ++i)
      if (pedalHeld_[i] && !sostenuto_[i] && !held_[i]) releaseSlot(i);
  }

  /**
   * The sostenuto pedal, CC 66.
   *
   * Pins the notes that are down at the moment it falls and lets everything
   * played afterwards behave normally -- a held bass note under a moving
   * line. Rarer than the damper and worth having for the same reason: without
   * it the pedal simply does nothing, which a player reads as a broken plugin
   * rather than an unimplemented feature.
   */
  void sostenutoPedal(bool down) {
    // One press can be many messages: a continuous pedal sends its position
    // all the way down, and wobbles while it is held. Only the first is the
    // moment it fell.
    if (down && sostenutoDown_) return;
    sostenutoDown_ = down;
    // Mono and Legato pin the key, for the voice to take up while it plays it.
    for (int h = 0; h < stackSize_; ++h) stack_[h].pinned = down;
    if (down) {
      for (int i = 0; i < MaxVoices; ++i)
        if (held_[i] && voices_[i].isActive()) sostenuto_[i] = true;
      return;
    }
    for (int i = 0; i < MaxVoices; ++i) {
      if (!sostenuto_[i]) continue;
      sostenuto_[i] = false;
      if (!held_[i] && !sustainDown_) releaseSlot(i);
    }
  }

  /** Whether the damper pedal is down, as sustainPedal() last set it. */
  bool isSustainDown() const { return sustainDown_; }

  /** Release everything, pedals included. This is what CC 123 and a panic
   *  button mean: a voice still sounding afterwards because a pedal was down
   *  is the exact failure the user pressed the button to stop. The pedals
   *  themselves stay where the feet have them, for the notes played next;
   *  reset() lets them up. */
  void allNotesOff() {
    // A held key the line was not playing will never sound now. The one it
    // was playing ends with its release, as any note does.
    for (int r = 0; r < stackSize_; ++r)
      if (!voiceReports(stack_[r])) heldEnded(stack_[r]);
    stackSize_ = 0;
    for (int i = 0; i < MaxVoices; ++i) {
      held_[i] = false;
      pedalHeld_[i] = false;
      sostenuto_[i] = false;
      releaseSlot(i);
    }
  }

  /**
   * Start over: what a DSP calls from its prepare() and its reset().
   *
   * Every voice with kill() is silent at once, any other is released, no key
   * is down, both pedals are up and no steal is still fading out.
   * allNotesOff() is not enough here: it leaves the pedals down, and a host
   * that resets a plugin may never send their release. Every note played
   * afterwards was then held for good.
   *
   * What a host does not send again is kept: the wheels and the aftertouch.
   * So are the settings: mode, polyphony, bend range.
   */
  void reset() {
    if constexpr (detail::VoiceHasKill<VoiceType>::value) {
      for (int i = 0; i < MaxVoices; ++i) {
        voices_[i].kill();
        released_[i] = true; // there is no release left to start
      }
    }
    allNotesOff();
    sustainDown_ = false;
    sostenutoDown_ = false;
    for (int i = 0; i < MaxVoices; ++i) tailPos_[i] = tailLen_[i] = 0;
  }

  /** Silence now, CC 120 and a host's choke of every note: what allNotesOff()
   *  does, and a voice with kill() is stopped outright rather than left to its
   *  release, through the steal fade, so silence arrives without a click. */
  void allSoundOff() {
    if constexpr (detail::VoiceHasKill<VoiceType>::value) {
      for (int i = 0; i < MaxVoices; ++i)
        if (voices_[i].isActive()) {
          fadeOut(i);
          voices_[i].kill();
        }
    }
    allNotesOff();
  }

  /** Silence one note now, a host's choke: a closed hi-hat cutting the open
   *  one. Every voice on the key and channel, in its release or held by a
   *  pedal too, and with a `noteId` only the one of that name (or of none).
   *  Stopped as allSoundOff() stops all: a voice with kill() outright, any
   *  other through its release. In Mono and Legato the line goes back to a
   *  key still down, as when a key comes up. */
  void choke(int note, int channel = kAnyChannel, int32_t noteId = -1) {
    auto chosen = [&](int n, int c, int32_t id) {
      return n == note && (channel == kAnyChannel || c == channel) && (noteId < 0 || id < 0 || id == noteId);
    };
    bool down = false; // in the Mono and Legato stack, empty in Poly
    for (int h = 0; h < stackSize_; ++h)
      if (chosen(stack_[h].note, stack_[h].channel, stack_[h].noteId)) down = true;
    if (down) monoNoteOff(note, channel);
    for (int i = 0; i < MaxVoices; ++i) {
      if (!voices_[i].isActive() || !chosen(notes_[i], channels_[i], noteIds_[i])) continue;
      held_[i] = false;
      sostenuto_[i] = false;
      if constexpr (detail::VoiceHasKill<VoiceType>::value) {
        fadeOut(i);
        voices_[i].kill();
        pedalHeld_[i] = false;
        released_[i] = true;
      } else {
        releaseSlot(i);
      }
    }
  }

  /** The pitch wheel, in semitones, for one channel or for all of them. Voices
   *  with setPitchBend() hear it now, and a note started later on that channel
   *  (or a Legato line come to it) starts bent. */
  void pitchBend(float semitones, int channel = kAnyChannel) {
    for (int c = 0; c < 16; ++c)
      if (channel == kAnyChannel || channel == c) bend_[c] = semitones;
    if constexpr (detail::VoiceHasPitchBend<VoiceType>::value) {
      for (int i = 0; i < MaxVoices; ++i)
        if (voices_[i].isActive() && (channel == kAnyChannel || channels_[i] == channel))
          voices_[i].setPitchBend(semitones);
    }
  }
  /** A channel's wheel, as pitchBend() last set it; 0 for kAnyChannel. */
  float pitchBendOf(int channel) const { return channel >= 0 && channel < 16 ? bend_[channel] : 0.0f; }
  /** How far a full wheel throw bends, in semitones, for applyMidi(): 2 by
   *  default, as the MIDI spec has it and as most keyboards are set. */
  void setPitchBendRange(float semitones) { bendRange_ = semitones; }
  /** The range setPitchBendRange() last set: 2 until then. */
  float pitchBendRange() const { return bendRange_; }

  /** Channel aftertouch, 0 .. 1, to the voices on that channel that have
   *  setPressure(), and to a note started later on it: under a key pressed
   *  and held, or an automation lane that has come to rest, no other message
   *  comes. */
  void channelPressure(float pressure, int channel = kAnyChannel) {
    if constexpr (detail::VoiceHasPressure<VoiceType>::value) {
      // The first press says there is aftertouch at all, none so far on the
      // other channels. Before it a new note is told of no pressure: the
      // voice may start at one of its own, or the DSP drive setPressure()
      // itself. A 0 is not one: a DAW's stop sends that (CC 121).
      for (int c = 0; c < 16; ++c) {
        if (pressure_[c] < 0.0f && pressure > 0.0f) pressure_[c] = 0.0f;
        if ((channel == kAnyChannel || channel == c) && pressure_[c] >= 0.0f) pressure_[c] = pressure;
      }
      // It replaces what poly aftertouch gave the keys held on the channel.
      for (int h = 0; h < stackSize_; ++h)
        if (stack_[h].hasExpr[kHeldPressure] && (channel == kAnyChannel || stack_[h].channel == channel))
          stack_[h].expr[kHeldPressure] = pressure;
      for (int i = 0; i < MaxVoices; ++i)
        if (voices_[i].isActive() && (channel == kAnyChannel || channels_[i] == channel))
          voices_[i].setPressure(pressure);
    } else {
      (void) pressure;
      (void) channel;
    }
  }

  /** Poly aftertouch, 0 .. 1: how hard one key is pressed, to the note most
   *  recently started on it and that channel, through the voice's
   *  setPressure(). Kept with a held key in Mono and Legato, as
   *  noteExpression() has it. Returns false, with nothing done, for a voice
   *  without setPressure(). */
  bool keyPressure(int note, float pressure, int channel) {
    if constexpr (detail::VoiceHasPressure<VoiceType>::value) {
      // As channelPressure(): the first press says there is aftertouch, so
      // a note started later on this one's voice is not left with it.
      if (pressure > 0.0f) {
        keysPressed_ = true;
        for (float& p : pressure_)
          if (p < 0.0f) p = 0.0f;
      }
      NoteExpressionBuffer::Entry e;
      e.key = (int16_t) note;
      e.channel = (int16_t) channel;
      e.expression = kExprPressure;
      e.value = pressure;
      noteExpression(e);
      return true;
    } else {
      (void) note;
      (void) pressure;
      (void) channel;
      return false;
    }
  }

  /**
   * One note's expression, to the voices it addresses (forEachVoiceOf())
   * through applyExpressionTo(): what applyExpression() calls.
   *
   * In Mono and Legato a held key's tuning, pressure and brightness are kept
   * with it too, sounding or not, and the line plays with them whenever it
   * comes to that key: going back to one is not an event the controller sends
   * anything for.
   */
  void noteExpression(const NoteExpressionBuffer::Entry& e) {
    forEachVoiceOf(e.noteId, e.key, e.channel, [&](int i) { applyExpressionTo(voices_[i], e); });
    for (int h = 0; h < stackSize_; ++h) {
      if (!heldAddressed(stack_[h], e.noteId, e.key, e.channel)) continue;
      for (int k = 0; k < kHeldExprs; ++k)
        if (e.expression == kHeldExpr[k]) {
          stack_[h].hasExpr[k] = true;
          stack_[h].expr[k] = e.value;
        }
    }
  }

  /** The mod wheel, CC 1, 0 .. 1: kept, and passed to every voice that has
   *  setModWheel(), sounding or not, so a note started later starts with it. */
  void modWheel(float value) {
    modWheel_ = value;
    if constexpr (detail::VoiceHasModWheel<VoiceType>::value)
      for (int i = 0; i < MaxVoices; ++i) voices_[i].setModWheel(value);
  }
  /** The mod wheel as modWheel() last set it, 0 .. 1. */
  float modWheelValue() const { return modWheel_; }

  /** Sum every active voice for one sample: the mono mix. A stereo-only voice
   *  is folded to the middle. */
  inline float render() {
    static_assert(kCanRender, "VoiceManager::render() needs a voice with float render(), or "
                              "void render(float& left, float& right)");
    float sum = 0.0f;
    for (int i = 0; i < MaxVoices; ++i) {
      if (voices_[i].isActive()) {
        if constexpr (detail::VoiceRendersMono<VoiceType>::value) {
          sum += voices_[i].render();
        } else {
          float l = 0.0f, r = 0.0f;
          voices_[i].render(l, r);
          sum += 0.5f * (l + r);
        }
        sounding_[i] = true;
      } else if (sounding_[i]) {
        sounding_[i] = false;
        noteEnded(i);
      }
      if (tailPos_[i] < tailLen_[i]) {
        sum += tailStereo_ ? 0.5f * (tailL_[i][tailPos_[i]] + tailR_[i][tailPos_[i]])
                           : tailL_[i][tailPos_[i]];
        ++tailPos_[i];
      }
    }
    return sum;
  }

  /** Sum every active voice for one sample, in stereo. A mono voice sits in
   *  the middle, the same sample on both sides. */
  inline void render(float& left, float& right) {
    static_assert(kCanRender, "VoiceManager::render(l, r) needs a voice with float render(), or "
                              "void render(float& left, float& right)");
    float l = 0.0f, r = 0.0f;
    for (int i = 0; i < MaxVoices; ++i) {
      if (voices_[i].isActive()) {
        if constexpr (detail::VoiceRendersStereo<VoiceType>::value) {
          float vl = 0.0f, vr = 0.0f;
          voices_[i].render(vl, vr);
          l += vl;
          r += vr;
        } else {
          const float s = voices_[i].render();
          l += s;
          r += s;
        }
        sounding_[i] = true;
      } else if (sounding_[i]) {
        sounding_[i] = false;
        noteEnded(i);
      }
      if (tailPos_[i] < tailLen_[i]) {
        l += tailL_[i][tailPos_[i]];
        r += tailStereo_ ? tailR_[i][tailPos_[i]] : tailL_[i][tailPos_[i]];
        ++tailPos_[i];
      }
    }
    left = l;
    right = r;
  }

  /**
   * `numSamples` samples of every voice, ADDED into `left` and `right`: the
   * same sound, to the bit, as render(l, r) once per sample, and the call
   * renderVoices() makes for each stretch between two events.
   *
   * How it renders depends on the voice. One with only render() is run
   * sample by sample, every voice in turn at each sample, which is the FAST
   * order for most voices: a filter or an envelope is a chain of operations
   * that each wait for the last, and eight voices' chains interleaved keep
   * the processor busy where one voice's chain run to the end of the block
   * leaves it waiting. Measured on the example synth's voice (a ladder
   * filter, an envelope, a glide), eight voices one after the other took 1.7
   * times as long as eight interleaved, with MSVC and with GCC alike.
   *
   * A voice whose work does run better over a block -- a sample player or a
   * wavetable read in SIMD, coefficients computed once per stretch -- says so
   * by having renderBlock(), and is handed the stretch whole. It ADDS its
   * output, falls silent once it has finished, and keeps its state in locals
   * across its loop (a store through `left` could, for all a compiler knows,
   * be a store to the voice's own floats).
   *
   * A note whose voice finishes in the stretch is found ended by its end
   * (drainEndedNotes()).
   */
  void renderBlock(float* left, float* right, int numSamples) {
    static_assert(kCanRenderBlock, "VoiceManager::renderBlock() needs a voice with renderBlock(), "
                                   "float render() or void render(float& left, float& right)");
    if constexpr (detail::VoiceRendersBlock<VoiceType>::value) {
      for (int i = 0; i < MaxVoices; ++i) {
        if (voices_[i].isActive()) {
          voices_[i].renderBlock(left, right, numSamples);
          sounding_[i] = true;
        }
        if (sounding_[i] && !voices_[i].isActive()) {
          sounding_[i] = false;
          noteEnded(i);
        }
        if (tailPos_[i] < tailLen_[i]) {
          const int remaining = tailLen_[i] - tailPos_[i];
          const int m = remaining < numSamples ? remaining : numSamples;
          const float* tl = tailL_[i] + tailPos_[i];
          const float* tr = tailStereo_ ? tailR_[i] + tailPos_[i] : tl;
          for (int k = 0; k < m; ++k) {
            left[k] += tl[k];
            right[k] += tr[k];
          }
          tailPos_[i] += m;
        }
      }
    } else {
      for (int k = 0; k < numSamples; ++k) {
        float l = 0.0f, r = 0.0f;
        render(l, r);
        left[k] += l;
        right[k] += r;
      }
    }
  }


  /** A note that has stopped sounding: its key, channel and the host's id. */
  struct EndedNote {
    int note = 0;        ///< the key
    int channel = 0;     ///< the 0-based channel it came on
    int32_t noteId = -1; ///< the host's id for it, or -1
  };
  /** Hand every note that has finished since the last call to `f(EndedNote)`
   *  and forget them: voices whose release ran out, and notes a steal or All
   *  Sound Off cut short. A CLAP host needs to hear this (note end) to stop
   *  modulating a voice that is gone.
   *
   *  A note with no id is known by its key, so one whose key plays again is
   *  left out: its end would read as the end of the new note, whose own is
   *  reported when it comes. So is one whose key plays again under the same
   *  id, which a host may use again once it has let the note go.
   *
   *  At most `most` of them; the rest stay for the next call. Between calls
   *  there is room for every voice to end twice, and never less than 64;
   *  past that the newest are lost. */
  template <typename F>
  void drainEndedNotes(F&& f, int most = kMaxEnded) {
    int kept = 0;
    for (int i = 0; i < endedCount_; ++i) {
      EndedNote e = ended_[i];
      if (playsAgain(e)) continue;
      if (most > 0) {
        --most;
        f(e);
      } else {
        ended_[kept++] = e;
      }
    }
    endedCount_ = kept;
  }
  /** Notes have ended since drainEndedNotes() last ran: a check cheap enough
   *  for every sample. */
  bool hasEndedNotes() const { return endedCount_ > 0; }

private:
  void start(int slot, int note, float velocity, int channel, int32_t noteId) {
    // The voice's last note fell silent since the last render, which is where
    // that is noticed: a gate-style note-off, or a kill(), and this note on
    // the same frame. Said now, before its name is gone.
    if (sounding_[slot]) noteEnded(slot, false);
    notes_[slot] = note;
    channels_[slot] = channel;
    noteIds_[slot] = noteId;
    age_[slot] = ++counter_;
    held_[slot] = true;
    released_[slot] = false;
    pedalHeld_[slot] = false;
    // A key pressed while the sostenuto pedal is already down is NOT pinned:
    // that pedal holds what was down when it fell and nothing after.
    sostenuto_[slot] = false;
    sounding_[slot] = true;
    voices_[slot].noteOn(note, velocity);
    takeChannel(slot);
    if constexpr (detail::VoiceHasModWheel<VoiceType>::value) voices_[slot].setModWheel(modWheel_);
  }

  /** The wheel and the aftertouch of the voice's channel, on a note that has
   *  just come to it. Under MPE the aftertouch is the note's expression. */
  void takeChannel(int slot) {
    const int channel = channels_[slot];
    const bool known = channel >= 0 && channel < 16;
    if constexpr (detail::VoiceHasPitchBend<VoiceType>::value)
      voices_[slot].setPitchBend(known ? bend_[channel] : 0.0f);
    if constexpr (detail::VoiceHasPressure<VoiceType>::value)
      if (!mpe_ && known && pressure_[channel] >= 0.0f) voices_[slot].setPressure(pressure_[channel]);
    (void) known;
  }

  struct Held; // a key held in Mono or Legato; below
  /** A held key's own offsets back on the voice, which noteOn() or
   *  legatoTo() has just cleared. */
  void replayHeldMods(int slot, const Held& h) {
    if constexpr (detail::VoiceHasParamMod<VoiceType>::value) {
      for (int k = 0; k < h.numMods; ++k) voices_[slot].setParamMod(h.modParam[k], h.modAmount[k]);
    } else {
      (void) slot;
      (void) h;
    }
  }

  /** A held key's own bend, pressure and brightness back on the voice. After
   *  legatoTo() (`slid`), which leaves those of the finger the line came
   *  from, a bend or a pressure this one never sent goes to nothing under MPE.
   *  Not a brightness, which has no neutral value; and not without MPE, where
   *  the DSP may be driving them -- but for a pressure once poly aftertouch
   *  has come: the last key's own, which gives way to this one's channel's. */
  void replayHeldExpression(int slot, const Held& h, bool slid) {
    for (int k = 0; k < kHeldExprs; ++k) {
      const bool keysPress = !mpe_ && keysPressed_ && k == kHeldPressure;
      if (!h.hasExpr[k] && !(slid && ((mpe_ && kHeldExpr[k] != kExprBrightness) || keysPress))) continue;
      NoteExpressionBuffer::Entry e;
      e.expression = kHeldExpr[k];
      e.value = h.hasExpr[k] ? h.expr[k] : 0.0f;
      if (!h.hasExpr[k] && keysPress && h.channel >= 0 && h.channel < 16) e.value = pressure_[h.channel];
      applyExpressionTo(voices_[slot], e);
    }
  }

  void releaseSlot(int i) {
    pedalHeld_[i] = false;
    if (!released_[i]) {
      released_[i] = true;
      voices_[i].noteOff();
    }
  }

  /** A sounding voice is taken for another note: its note ends here, and its
   *  next moments are kept as a fade so the cut is not heard. */
  void steal(int slot) {
    if (!voices_[slot].isActive()) return;
    fadeOut(slot);
    sounding_[slot] = false;
    noteEnded(slot, false);
  }

  /** Render the voice's next fadeLength_ samples into its tail, faded to
   *  silence, so they play out under whatever the voice does next. Whatever
   *  is left of an earlier tail in the slot is carried into the new one.
   *
   *  A voice the manager cannot render is mixed by its DSP (the sampler reads
   *  each channel itself), and keeps its own counsel about steals: no fade. */
  void fadeOut(int slot) {
    if constexpr (kCanRenderBlock) fadeOutRendered(slot);
    else (void) slot;
  }

  void fadeOutRendered(int slot) {
    if (!voices_[slot].isActive()) return;
    float* tl = tailL_[slot];
    float* tr = tailR_[slot];
    const int left = tailLen_[slot] - tailPos_[slot];
    if (left > 0 && tailPos_[slot] > 0) {
      for (int k = 0; k < left; ++k) {
        tl[k] = tl[tailPos_[slot] + k];
        tr[k] = tr[tailPos_[slot] + k];
      }
    }
    const int carried = left > 0 ? left : 0;
    const int n = fadeLength_;
    if constexpr (detail::VoiceRendersBlock<VoiceType>::value) {
      // The voice's own loop, into silence, then faded onto what is carried.
      float vl[kMaxStealFade] = {}, vr[kMaxStealFade] = {};
      voices_[slot].renderBlock(vl, vr, n);
      for (int k = 0; k < n; ++k) {
        tl[k] = (k < carried ? tl[k] : 0.0f) + vl[k] * fade_[k];
        tr[k] = (k < carried ? tr[k] : 0.0f) + vr[k] * fade_[k];
      }
    } else {
      for (int k = 0; k < n; ++k) {
        const float g = fade_[k];
        float l = 0.0f, r = 0.0f;
        if constexpr (detail::VoiceRendersStereo<VoiceType>::value) {
          voices_[slot].render(l, r);
        } else {
          l = r = voices_[slot].render();
        }
        tl[k] = (k < carried ? tl[k] : 0.0f) + l * g;
        tr[k] = (k < carried ? tr[k] : 0.0f) + r * g;
      }
    }
    tailPos_[slot] = 0;
    tailLen_[slot] = n > carried ? n : carried;
    tailStereo_ = tailStereo_ || detail::VoiceRendersStereo<VoiceType>::value ||
                  detail::VoiceRendersBlock<VoiceType>::value;
  }

  /** `silent`: the voice ran out, rather than being taken for another note. */
  void noteEnded(int i, bool silent = true) {
    // In Mono and Legato a voice can fall silent under a key still down (a
    // one-shot, an envelope run out). Its note is reported now, and the key
    // remembers that, so its coming up does not report it again. A note the
    // voice is taken from has no key down: one that matches it is the same
    // key struck again, whose own end is still to come.
    if (silent && mode_ != Mode::Poly && i == 0)
      for (int r = 0; r < stackSize_; ++r)
        if (stack_[r].note == notes_[0] && stack_[r].channel == channels_[0] && stack_[r].noteId == noteIds_[0])
          stack_[r].ended = true;
    if (noteIds_[i] == kNameReported) return; // the host was told already
    if (endedCount_ >= kMaxEnded) return; // full: nobody drained; the oldest stay
    ended_[endedCount_].note = notes_[i];
    ended_[endedCount_].channel = channels_[i];
    ended_[endedCount_].noteId = noteIds_[i];
    ++endedCount_;
  }

  /** Whether the key of an ended note has a note on it again that its end
   *  would be taken for -- any, where it had no id, else one with the same
   *  id: one sounding, or in Mono and Legato a key down that the line is not
   *  playing. */
  bool playsAgain(const EndedNote& e) const {
    for (int i = 0; i < MaxVoices; ++i)
      if (voices_[i].isActive() && notes_[i] == e.note && channels_[i] == e.channel &&
          noteIds_[i] != kNameReported && (e.noteId < 0 || noteIds_[i] == e.noteId))
        return true;
    for (int h = 0; h < stackSize_; ++h)
      if (!stack_[h].ended && stack_[h].note == e.note && stack_[h].channel == e.channel &&
          (e.noteId < 0 || stack_[h].noteId == e.noteId))
        return true;
    return false;
  }

  /**
   * Which voice a listener will miss least.
   *
   * In order: one already in its release tail; a voice on the same key, since
   * a repeated note replacing itself is inaudible where replacing a different
   * note is not; then the oldest that is neither the lowest nor the highest
   * note sounding. The last rule is the one that matters -- an ear follows
   * the bass and the top line, and taking the oldest voice outright takes the
   * bass of every held chord. Within the polyphony limit.
   */
  int voiceToSteal(int note, int channel) const {
    int oldestReleased = -1, sameKey = -1, oldestInner = -1, oldest = 0;
    int lowest = 0, highest = 0;
    for (int i = 1; i < polyphony_; ++i) {
      if (notes_[i] < notes_[lowest]) lowest = i;
      if (notes_[i] > notes_[highest]) highest = i;
    }
    for (int i = 0; i < polyphony_; ++i) {
      if (age_[i] < age_[oldest]) oldest = i;
      if (released_[i] && (oldestReleased < 0 || age_[i] < age_[oldestReleased]))
        oldestReleased = i;
      if (notes_[i] == note && (channel == kAnyChannel || channels_[i] == channel) &&
          (sameKey < 0 || age_[i] < age_[sameKey]))
        sameKey = i;
      if (i != lowest && i != highest && (oldestInner < 0 || age_[i] < age_[oldestInner]))
        oldestInner = i;
    }
    if (oldestReleased >= 0) return oldestReleased;
    if (sameKey >= 0) return sameKey;
    if (oldestInner >= 0) return oldestInner;
    return oldest; // two voices, both of them extremes: something has to go
  }

  // ── Mono and Legato ──────────────────────────────────────────────────────
  // One voice, slot 0, and a stack of the keys that are down. The stack is
  // what makes a trill work: lift the top note of two and the line goes back
  // to the one still held, which a synth that only remembers one key cannot.

  // A key held is a note the host still has, sounding or not: it may sound
  // again when the keys above it come up. So it ends -- reported, for a host
  // that frees a note's modulation when it does -- only once it can no
  // longer sound: its key up while another plays, or the line leaving it
  // after its key came up, or the voice falling silent. Its per-note
  // modulation is kept with it, for when the line comes back.

  /** How many per-note offsets a held key keeps: none for a voice that takes
   *  no modulation. */
  static constexpr int kHeldMods = detail::VoiceHasParamMod<VoiceType>::value ? 8 : 1;
  /** The expression a held key keeps: what applyExpressionTo() hands on. */
  static constexpr int kHeldExprs = 3;
  static constexpr uint8_t kHeldExpr[kHeldExprs] = {kExprTuning, kExprPressure, kExprBrightness};
  static constexpr int kHeldPressure = 1; ///< kExprPressure's place in it

  /** One key held in Mono or Legato, as it was struck, and the latest offsets
   *  and expression it was given. */
  struct Held {
    int note;                   ///< the key
    float velocity;             ///< as it was struck, 0 .. 1
    int channel;                ///< 0-based
    int32_t noteId;             ///< the host's name for the note, or -1
    bool ended;                 ///< its note already ended, the key still down
    bool pinned;                ///< it was down when the sostenuto pedal fell
    bool hasExpr[kHeldExprs];   ///< whether each of these was ever sent
    float expr[kHeldExprs];     ///< and its value: kHeldExpr's, in that order
    int numMods;                ///< how many offsets are kept below
    int modParam[kHeldMods];    ///< each kept offset's parameter
    float modAmount[kHeldMods]; ///< and its amount
  };

  /** Whether `h` is the note the voice is playing now. */
  bool monoPlays(const Held& h) const {
    return voices_[0].isActive() && !released_[0] && notes_[0] == h.note && channels_[0] == h.channel &&
           noteIds_[0] == h.noteId;
  }
  /** Whether `h` is the voice's note, whose end the voice itself will report
   *  -- still sounding, or silenced (All Sound Off) and not yet noticed. */
  bool voiceReports(const Held& h) const {
    return sounding_[0] && notes_[0] == h.note && channels_[0] == h.channel && noteIds_[0] == h.noteId;
  }
  /** A held key's note is over without having sounded to the end -- once:
   *  one whose voice already fell silent under the key was reported then. */
  void heldEnded(const Held& h) {
    if (h.ended || endedCount_ >= kMaxEnded) return;
    ended_[endedCount_].note = h.note;
    ended_[endedCount_].channel = h.channel;
    ended_[endedCount_].noteId = h.noteId;
    ++endedCount_;
  }
  /** Whether an address reaches a held key, by the rules forEachVoiceOf()
   *  keeps for voices. */
  static bool heldAddressed(const Held& h, int32_t noteId, int key, int channel) {
    if (key >= 0 && h.note != key) return false;
    if (channel >= 0 && h.channel != channel) return false;
    if (noteId >= 0 && h.noteId >= 0) return h.noteId == noteId;
    if (noteId >= 0 && h.noteId == kNameReported) return false;
    return !(noteId >= 0 && key < 0);
  }
  /** The latest offset for one parameter, kept with a held key: replacing
   *  the one before, and past kHeldMods the oldest makes room. */
  static void keepMod(Held& h, int param, float amount) {
    for (int k = 0; k < h.numMods; ++k)
      if (h.modParam[k] == param) {
        h.modAmount[k] = amount;
        return;
      }
    if (h.numMods == kHeldMods) {
      for (int k = 1; k < kHeldMods; ++k) {
        h.modParam[k - 1] = h.modParam[k];
        h.modAmount[k - 1] = h.modAmount[k];
      }
      --h.numMods;
    }
    h.modParam[h.numMods] = param;
    h.modAmount[h.numMods] = amount;
    ++h.numMods;
  }

  /** Take the keys `note` (on `channel`) off the stack. One that is not the
   *  note playing will never sound now, and ends here. */
  void forgetHeld(int note, int channel) {
    int w = 0;
    for (int r = 0; r < stackSize_; ++r) {
      if (stack_[r].note == note && (channel == kAnyChannel || stack_[r].channel == channel)) {
        if (!voiceReports(stack_[r])) heldEnded(stack_[r]);
      } else {
        stack_[w++] = stack_[r];
      }
    }
    stackSize_ = w;
  }
  /** Whether the note the voice is playing is still a key held. */
  bool playingIsHeld() const {
    for (int r = 0; r < stackSize_; ++r)
      if (monoPlays(stack_[r])) return true;
    return false;
  }

  /** The key the line should play: an index into the stack, or -1. */
  int chosenHeld() const {
    if (stackSize_ == 0) return -1;
    int pick = stackSize_ - 1;
    if (priority_ == NotePriority::Low) {
      for (int i = 0; i < stackSize_; ++i)
        if (stack_[i].note < stack_[pick].note) pick = i;
    } else if (priority_ == NotePriority::High) {
      for (int i = 0; i < stackSize_; ++i)
        if (stack_[i].note > stack_[pick].note) pick = i;
    }
    return pick;
  }

  bool monoSounds(int note, int channel) const {
    return voices_[0].isActive() && !released_[0] && notes_[0] == note &&
           (channel == kAnyChannel || channels_[0] == channel);
  }

  void monoNoteOn(int note, float velocity, int channel, int32_t noteId) {
    // A voice that fell silent under its key since the last render, noticed
    // while the stack still has that key and not the new strike of it.
    if (sounding_[0] && !voices_[0].isActive()) {
      sounding_[0] = false;
      noteEnded(0);
    }
    // Overlapping: another key was still down when this one came. That, and
    // not the timing, is what legato means.
    const bool overlapping = stackSize_ > 0;
    forgetHeld(note, channel); // the same key's earlier strike, if still down
    if (stackSize_ == kMaxHeldNotes) { // more keys than fingers: forget the oldest
      if (!voiceReports(stack_[0])) heldEnded(stack_[0]);
      for (int i = 1; i < stackSize_; ++i) stack_[i - 1] = stack_[i];
      --stackSize_;
    }
    stack_[stackSize_] = Held{};
    stack_[stackSize_].note = note;
    stack_[stackSize_].velocity = velocity;
    stack_[stackSize_].channel = channel;
    stack_[stackSize_].noteId = noteId;
    ++stackSize_;
    Held& target = stack_[chosenHeld()];
    // A key that does not win the priority changes nothing audible: a low
    // note added under a High-priority lead is remembered, not played. Only
    // when the line already plays that very strike, with its key down: a
    // note only a pedal holds, or a key struck again, is a new note -- as in
    // Poly -- and the pedal coming up does not silence the key now down.
    if (monoPlays(target) && held_[0]) return;
    moveTo(target, overlapping);
  }

  void monoNoteOff(int note, int channel) {
    forgetHeld(note, channel);
    if (!monoSounds(note, channel)) return; // a key that was not the one sounding
    const int next = chosenHeld();
    if (next >= 0) {
      moveTo(stack_[next], true); // back to a key still down
      return;
    }
    held_[0] = false;
    if (sustainDown_ || sostenuto_[0]) pedalHeld_[0] = true;
    else releaseSlot(0);
  }

  /** The one voice to `target`: in Legato, while it is sounding and the
   *  voice can, without a restart; otherwise a fresh start, faded across.
   *  The note it leaves ends here unless its key is still down, and the
   *  target's kept modulation comes with it. */
  void moveTo(Held& target, bool overlapping) {
    const bool leavingHeld = playingIsHeld();
    // A key whose note the host was told had ended sounds again, but not
    // under that name -- the host let it go -- and is never reported again.
    if (target.ended) target.noteId = kNameReported;
    const int32_t name = target.noteId;
    bool slid = false;
    if constexpr (detail::VoiceHasLegato<VoiceType>::value) {
      if (mode_ == Mode::Legato && overlapping && voices_[0].isActive() && !released_[0]) {
        if (!leavingHeld) noteEnded(0, false); // the host's note is over, though the sound carries on
        const bool sameChannel = channels_[0] == target.channel;
        notes_[0] = target.note;
        channels_[0] = target.channel;
        noteIds_[0] = name;
        held_[0] = true;
        pedalHeld_[0] = false;
        sounding_[0] = true;
        voices_[0].legatoTo(target.note, target.velocity);
        if (!sameChannel) takeChannel(0);
        slid = true;
      }
    }
    if (!slid) {
      if (!leavingHeld) {
        steal(0);
      } else {
        fadeOut(0); // the key is still down: faded across, but not over
        sounding_[0] = false;
      }
      start(0, target.note, target.velocity, target.channel, name);
    }
    // Pinned by its key, not by the voice: a key struck after the pedal fell
    // is not, though the voice it slides was; one gone back to still is.
    sostenuto_[0] = target.pinned;
    replayHeldExpression(0, target, slid);
    if (!target.ended) replayHeldMods(0, target);
  }

  static constexpr int kMaxEnded = 2 * MaxVoices + kMaxHeldNotes > 64 ? 2 * MaxVoices + kMaxHeldNotes : 64;
  /** The name a voice plays under when its note was reported ended while its
   *  key stayed down: not the host's any more, and never reported again. */
  static constexpr int32_t kNameReported = -2;

  VoiceType voices_[MaxVoices];
  int channels_[MaxVoices] = {};
  int notes_[MaxVoices] = {0};
  int32_t noteIds_[MaxVoices] = {};
  uint64_t age_[MaxVoices] = {0};
  uint64_t counter_ = 0;
  /** The KEY is down. Distinct from the voice sounding, which a pedal can
   *  outlast, and from the voice being released, which a pedal can delay. */
  bool held_[MaxVoices] = {false};
  /** noteOff() has been passed on. Kept here rather than asked of the voice,
   *  because the VoiceType contract is four methods and widening it would
   *  break every DSP already written against it. */
  bool released_[MaxVoices] = {false};
  /** Sounding only because a pedal is down. */
  bool pedalHeld_[MaxVoices] = {false};
  /** Pinned by the sostenuto pedal. */
  bool sostenuto_[MaxVoices] = {false};
  /** Was active at the last render: how a note ending is noticed. */
  bool sounding_[MaxVoices] = {false};
  bool sustainDown_ = false;
  bool sostenutoDown_ = false;

  Mode mode_ = Mode::Poly;
  NotePriority priority_ = NotePriority::Last;
  int polyphony_ = MaxVoices;
  bool mpe_ = false;
  Held stack_[kMaxHeldNotes] = {};
  int stackSize_ = 0;

  float bend_[16] = {};
  float bendRange_ = 2.0f;
  float modWheel_ = 0.0f;
  /** Each channel's aftertouch; -1 until one arrives on any of them. */
  float pressure_[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
  /** Poly aftertouch has come: a voice's pressure can be its key's own. */
  bool keysPressed_ = false;

  // The steal fades: each slot's last notes, faded, playing out. Room for
  // them only where the manager can render a voice: one it cannot (the
  // sampler mixes its own) never fades, and would carry 3 KB a voice of
  // nothing.
  static constexpr int kTailCapacity = kCanRenderBlock ? kMaxStealFade : 1;
  float fade_[kTailCapacity] = {};
  int fadeLength_ = 96;
  float tailL_[MaxVoices][kTailCapacity] = {};
  float tailR_[MaxVoices][kTailCapacity] = {};
  int tailPos_[MaxVoices] = {};
  int tailLen_[MaxVoices] = {};
  bool tailStereo_ = false;

  EndedNote ended_[kMaxEnded];
  int endedCount_ = 0;

};

/**
 * Route the pedal controllers to a voice manager. Returns true if the message
 * was one of them and needs no further handling.
 *
 * The pedals are MIDI's, not any one synth's, and the numbers are easy to get
 * subtly wrong: CC 64 is down at 64 and above rather than at 127, and CC 123
 * is All Notes Off while CC 120 is All Sound Off. CC 121, Reset All
 * Controllers, lets both pedals up (applyMidi() also centres the wheels), and
 * the mode messages, CC 124 to 127, end every note as MIDI 1.0 says they do.
 * A DAW sends 121 when it stops or loops; ignored, a pedal down at the stop
 * held every note of the next pass. Written twice -- once in a
 * synth and once in a sampler -- those details drift apart, and the way that
 * shows up is one instrument in a project holding notes the other does not.
 *
 * Channel is ignored on purpose. A pedal is a foot, and a keyboard that sends
 * it on its global channel expects it to apply to everything it plays.
 */
template <typename VoiceManagerType>
inline bool applyPedals(VoiceManagerType& voices, const MidiMessage& m) {
  if (!m.isController()) return false;
  const int cc = m.getControllerNumber();
  const bool down = m.getControllerValue() >= 64; // the MIDI spec's threshold
  switch (cc) {
    case 64: voices.sustainPedal(down); return true;
    case 66: voices.sostenutoPedal(down); return true;
    case 120: // All Sound Off: now, a voice with kill() silenced outright
      voices.allSoundOff();
      return true;
    case 123: // All Notes Off: released, tails and all
    case 124: // ...and so are omni off, omni on, mono and poly (MIDI 1.0)
    case 125:
    case 126:
    case 127:
      voices.allNotesOff();
      return true;
    case 121: // Reset All Controllers: the pedals up (RP-015)
      voices.sustainPedal(false);
      voices.sostenutoPedal(false);
      return true;
    default: return false;
  }
}

/**
 * Everything a voice manager takes from MIDI, in one call: notes (with their
 * channel), the pedals and the panic messages, the pitch wheel at the
 * manager's bend range, channel and poly aftertouch and the mod wheel.
 * Returns true if the message was one of them. Poly aftertouch is left for the
 * DSP, and false returned, where the voice has no setPressure() or a voice
 * manager of the plugin's own has no keyPressure().
 *
 * Written once here because each synth used to write it again, and each one
 * got a different part of it wrong: a note-on at velocity 0 that is really a
 * note-off, the wheel's centre at 8192 rather than 8191.5, a channel off by
 * one. Under MPE (setMpe(true)) the wheel and pressure are left alone: the
 * wrapper has already turned them into each note's own expression.
 */
template <typename VoiceManagerType>
inline bool applyMidi(VoiceManagerType& voices, const MidiMessage& m, int32_t noteId = -1) {
  const int channel = m.getChannel() - 1;
  if (m.isController() && m.getControllerNumber() == 121) {
    // Reset All Controllers, as RP-015 has it: the mod wheel down, and the
    // channel's wheel centred and pressure let go, then the pedals up
    // (applyPedals). A wheel left bent at a DAW's stop stayed bent.
    voices.modWheel(0.0f);
    if (!voices.isMpe()) {
      voices.pitchBend(0.0f, channel);
      voices.channelPressure(0.0f, channel);
    }
  }
  if (applyPedals(voices, m)) return true;
  if (m.isNoteOn()) { // velocity 0 is a note-off, and isNoteOn() says so
    voices.noteOn(m.getNoteNumber(), m.getFloatVelocity(), channel, noteId);
    return true;
  }
  if (m.isNoteOff()) {
    voices.noteOff(m.getNoteNumber(), channel);
    return true;
  }
  if (m.isController() && m.getControllerNumber() == 1) {
    voices.modWheel((float) m.getControllerValue() / 127.0f);
    return true;
  }
  if (voices.isMpe()) return false;
  if (m.isPitchWheel()) {
    const int v = m.getPitchWheelValue();
    // Centred at 8192, and a full throw either way is the range: down to 0 is
    // -8192 steps and up to 16383 is +8191, so each side divides by its own.
    const float t = v >= 8192 ? (float) (v - 8192) / 8191.0f : (float) (v - 8192) / 8192.0f;
    voices.pitchBend(t * voices.pitchBendRange(), channel);
    return true;
  }
  if (m.isChannelPressure()) {
    voices.channelPressure((float) m.getChannelPressureValue() / 127.0f, channel);
    return true;
  }
  if constexpr (detail::ManagerHasKeyPressure<VoiceManagerType>::value)
    if (m.isPolyPressure())
      return voices.keyPressure(m.getNoteNumber(), (float) m.getPolyPressureValue() / 127.0f, channel);
  return false;
}

/**
 * One note's expression, to the voice playing it: tuning (semitones),
 * pressure and brightness, through the voice's setTuning(), setPressure() and
 * setBrightness() where it has them. Found by the host's note id when there is
 * one, by key and channel otherwise.
 */
template <typename VoiceType>
inline void applyExpressionTo(VoiceType& voice, const NoteExpressionBuffer::Entry& e) {
  switch (e.expression) {
    case kExprTuning:
      if constexpr (detail::VoiceHasTuning<VoiceType>::value) voice.setTuning(e.value);
      break;
    case kExprPressure:
      if constexpr (detail::VoiceHasPressure<VoiceType>::value) voice.setPressure(e.value);
      break;
    case kExprBrightness:
      if constexpr (detail::VoiceHasBrightness<VoiceType>::value) voice.setBrightness(e.value);
      break;
    default:
      break;
  }
  (void) voice;
  (void) e;
}

/** One note expression to the voices it addresses (VoiceManager::
 *  forEachVoiceOf()): by the host's note id, by key and channel, or with no
 *  key every note on the channel. */
template <typename VoiceManagerType>
inline void applyExpression(VoiceManagerType& voices, const NoteExpressionBuffer::Entry& e) {
  voices.noteExpression(e);
}

/**
 * A note's offset to one parameter (ParamModBuffer), to the voices it
 * addresses (VoiceManager::paramMod()), through each one's
 * `setParamMod(int param, float amount)` where it has one.
 *
 * The voice keeps the amount and adds it to the parameter's value, as
 * process() is handed it, for itself alone. A new note starts with none:
 * clear the offsets in noteOn() and legatoTo(), and the host sends the new
 * note its own. One addressed by key or channel reaches the notes sounding
 * when it arrives; a note started later starts with its own.
 */
template <typename VoiceManagerType>
inline void applyParamMod(VoiceManagerType& voices, const ParamModBuffer::Entry& e) {
  voices.paramMod(e.noteId, e.key, e.channel, (int) e.param, e.amount);
}

/**
 * The notes the voice manager has seen end, into `out` at frame
 * `samplePosition`: what a wrapper tells a host that wants to know (CLAP's
 * NOTE_END). renderVoices() does this itself; a DSP that renders its voices
 * by hand calls it once per block with `*ctx.endedNotes`, when that is not
 * null. What `out` has no room for waits in the manager for the next block.
 */
template <typename VoiceManagerType>
inline void reportEndedNotes(VoiceManagerType& voices, NoteIdBuffer& out, int samplePosition) {
  voices.drainEndedNotes(
      [&](const typename VoiceManagerType::EndedNote& e) {
        out.add(samplePosition, e.note, e.channel, e.noteId);
      },
      NoteIdBuffer::kMaxEntries - out.getNumEntries());
}

/**
 * A host's choke of one note. `event` is taken, and true returned, if it is a
 * note-off that `chokes` (ProcessContext::chokes, null where the format has
 * none) says is one: VoiceManager::choke(), and the note is silent now.
 * renderVoices() does this itself; a DSP that hands its MIDI to the manager
 * by hand calls it for each event ahead of its own note-off.
 */
template <typename VoiceManagerType>
inline bool applyChoke(VoiceManagerType& voices, const MidiBuffer::Entry& event, NoteIdBuffer* chokes) {
  const MidiMessage& m = event.getMessage();
  int32_t noteId = -1;
  if (!chokes || !m.isNoteOff() ||
      !chokes->takeAt(event.samplePosition, m.getNoteNumber(), m.getChannel() - 1, &noteId))
    return false;
  voices.choke(m.getNoteNumber(), m.getChannel() - 1, noteId);
  return true;
}

/**
 * A whole instrument block: the block's MIDI, note expression and per-note
 * modulation applied at their exact frames, and the voices rendered between
 * them into the main bus (stereo voices in stereo, mono voices in the middle;
 * a mono bus gets the fold). Overwrites the bus: an instrument's output
 * starts from nothing.
 *
 * Sample-accurate, which is what keeps a synth tight: a note at frame 37
 * starts at frame 37, not at the top of the block. The voices are rendered a
 * stretch at a time -- the frames between one event and the next, at most
 * 128 -- through VoiceManager::renderBlock(), which a voice can take over.
 *
 * The host's ids for the block's notes go to the voice manager with their
 * notes (ctx.noteIds), and the notes that end are reported (ctx.endedNotes):
 * a note a steal cut short at the frame of the steal, one whose release ran
 * out at the end of the stretch it ran out in. A choke of one note
 * (ctx.chokes) silences it at its frame.
 */
template <typename VoiceManagerType>
inline void renderVoices(VoiceManagerType& voices, ProcessContext& ctx) {
  AudioBlock<float>& io = ctx.main;
  const size_t n = io.getNumSamples();
  const size_t channels = io.getNumChannels();
  if (channels == 0) return;
  // Not L and R: a C library included ahead of this (stb_vorbis's
  // implementation) defines both as macros.
  float* outL = io.getChannelPointer(0);
  float* outR = channels > 1 ? io.getChannelPointer(1) : nullptr;
  auto event = ctx.midi.begin();
  const auto eventEnd = ctx.midi.end();
  const NoteExpressionBuffer::Entry* expr = ctx.expression ? ctx.expression->begin() : nullptr;
  const NoteExpressionBuffer::Entry* exprEnd = ctx.expression ? ctx.expression->end() : nullptr;
  const ParamModBuffer::Entry* mod = ctx.paramMods ? ctx.paramMods->begin() : nullptr;
  const ParamModBuffer::Entry* modEnd = ctx.paramMods ? ctx.paramMods->end() : nullptr;
  constexpr size_t kStretch = 128;
  float bufL[kStretch], bufR[kStretch];
  for (size_t i = 0; i < n;) {
    // Everything due by this frame.
    while (event != eventEnd && (size_t) event->samplePosition <= i) {
      const MidiMessage& m = event->getMessage();
      // The host's name for the note goes with it, so its expression, its
      // modulation and its end can all be addressed by that name.
      const int32_t id =
          ctx.noteIds && m.isNoteOn() ? ctx.noteIds->take(m.getNoteNumber(), m.getChannel() - 1) : -1;
      // The end of a note earlier in the block, not yet with the host, would
      // end the one that starts here on its key, with no id or the same one.
      if (ctx.endedNotes && m.isNoteOn())
        ctx.endedNotes->dropReplaced(m.getNoteNumber(), m.getChannel() - 1, id);
      if (!applyChoke(voices, *event, ctx.chokes)) applyMidi(voices, m, id);
      ++event;
    }
    while (expr != exprEnd && (size_t) expr->samplePosition <= i) {
      applyExpression(voices, *expr);
      ++expr;
    }
    while (mod != modEnd && (size_t) mod->samplePosition <= i) {
      applyParamMod(voices, *mod);
      ++mod;
    }
    // A steal ends its note here, at the frame of the note that stole it.
    if (ctx.endedNotes && voices.hasEndedNotes()) reportEndedNotes(voices, *ctx.endedNotes, (int) i);

    // The stretch: up to the next event, the scratch's length, or the end.
    size_t end = i + kStretch < n ? i + kStretch : n;
    if (event != eventEnd && (size_t) event->samplePosition < end) end = (size_t) event->samplePosition;
    if (expr != exprEnd && (size_t) expr->samplePosition < end) end = (size_t) expr->samplePosition;
    if (mod != modEnd && (size_t) mod->samplePosition < end) end = (size_t) mod->samplePosition;
    const size_t len = end - i;
    for (size_t k = 0; k < len; ++k) bufL[k] = bufR[k] = 0.0f;
    voices.renderBlock(bufL, bufR, (int) len);
    if (outR) {
      for (size_t k = 0; k < len; ++k) {
        outL[i + k] = bufL[k];
        outR[i + k] = bufR[k];
      }
    } else {
      for (size_t k = 0; k < len; ++k) outL[i + k] = 0.5f * (bufL[k] + bufR[k]);
    }
    // A release that ran out in the stretch: over by its end.
    if (ctx.endedNotes && voices.hasEndedNotes())
      reportEndedNotes(voices, *ctx.endedNotes, (int) (end < n ? end : n - 1));
    i = end;
  }
  // Any further channels of a wide bus get silence rather than whatever the
  // host left in them.
  for (size_t c = 2; c < channels; ++c) {
    float* out = io.getChannelPointer(c);
    for (size_t k = 0; k < n; ++k) out[k] = 0.0f;
  }
}

} // namespace sonore

// Composite effects, musical time and the frequency domain build on the
// primitives above, and are included here so `#include <sonore/dsp.h>` stays
// the single entry point a generated plugin needs.
// Rate conversion first: effects.h uses the oversampler.
// The toolkit headers below lean on everything above and are only ever
// included from here; each says so if it is included on its own.
#define SONORE_DSP_H_INCLUDED 1
#include "resample.h"
#include "effects.h"
#include "transport.h"
#include "fft.h"
// Shaping and FIR come last: they use DcBlocker and flushDenormal from above.
#include "shaping.h"
#include "fir.h"
// The 2026-08-29 round: metering, the rest of dynamics, lo-fi, an FDN, pitch,
// a processable STFT, the synth parts, tone controls. Each uses primitives
// from above and from the headers just chained (dynamics.h needs the
// crossover from effects.h; stft.h and synth.h need Fft from fft.h; lofi.h
// needs the oversampler), so the order here is the dependency order.
#include "metering.h"
#include "dynamics.h"
#include "lofi.h"
#include "fdn.h"
#include "pitch.h"
#include "stft.h"
#include "synth.h"
#include "tone.h"
// The second round, same day: the machines a plugin is NAMED after. delay.h
// needs transport.h, tape.h needs lofi.h's Oversampled<> and random.h,
// crossover.h needs effects.h's LinkwitzRiley, tube.h needs DcBlocker,
// granular.h needs Random and the Catmull-Rom tap, phase_vocoder.h needs
// Fft, spring.h needs DelayLine and OnePole, vocoder.h needs SVF and the
// envelope follower.
#include "delay.h"
#include "tape.h"
#include "tube.h"
#include "crossover.h"
#include "va_filters.h"
#include "granular.h"
#include "phase_vocoder.h"
#include "spring.h"
#include "vocoder.h"
// The hardware compressors: opto, FET, VCA. Need Biquad and the dB helpers.
#include "compressors.h"
// The things a plugin is asked for by name that were still being rebuilt:
// the EQ machine (matched biquads + the FIR designer), the diode clipper
// (Oversampled<>), the Hilbert pair and shifter, the modulation family
// (Chorus, DelayLine, Oscillator).
#include "eq.h"
#include "clipper.h"
#include "hilbert.h"
#include "modulation.h"
// ...and the compositions: multiband dynamics (splitter + compressors), a
// room's early reflections, pitch correction (detector + vocoder), the
// distortion object (Oversampled<> + DcBlocker + OnePole).
#include "multiband.h"
#include "reflections.h"
#include "pitch_correct.h"
#include "distortion.h"
// ...and the circuit tier: the nodal DK engine, the Fuzz Face that runs on
// it, and the Pultec-style program EQ.
#include "circuit.h"
#include "fuzz.h"
#include "passive_eq.h"
// ...and the 2026-08-30 second round: the band that compresses itself, the
// true-peak ceiling, the Dattorro plate, and the op-amp tier of circuits.
#include "dynamic_eq.h"
#include "limiting.h"
#include "plate.h"
#include "screamer.h"
