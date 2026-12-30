// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: musical time.
//
// The host tells us the tempo, the position and whether it is playing on every
// block. A tempo-synced delay, an LFO locked to eighth notes, a gate that
// restarts on the bar: all of it needs this, and a plugin that ignores it is
// limited to knob-in-milliseconds designs.
//
// `TransportInfo` is filled by the format wrapper before process() and handed
// to the DSP; `NoteLength` converts a musical division into seconds at the
// current tempo, which is the calculation every synced effect gets slightly
// wrong when it writes its own.
#pragma once
#include <cmath>
#include <cstdint>
#include "audio.h"
#include "special.h"

namespace sonore {

/** What the host knows about musical time at the start of this block. */
struct TransportInfo {
  /** The host's transport is running. False when the host says nothing, which
   *  is how a free-running host (or one that sends no transport) reads. */
  bool isPlaying = false;
  /** The host is recording. Reported by CLAP, VST3 and AU; LV2 leaves it false. */
  bool isRecording = false;
  /** The host's loop (cycle) is switched on. Where it is lies in
   *  `loopStartBeats` and `loopEndBeats`, valid when `hasLoop`. */
  bool isLooping = false;
  /** Beats per minute. Valid only when `hasTempo`. */
  double tempo = 120.0;
  /** `tempo` is the host's. When false it is the 120 BPM default, which is
   *  also what secondsPerBeat() falls back to. */
  bool hasTempo = false;
  /** Position in quarter notes from the song start. Valid when `hasBeats`. */
  double positionBeats = 0.0;
  /** `positionBeats` is the host's. barStartBeats and barNumber have no flag
   *  of their own: they stay 0 when the host does not give them. */
  bool hasBeats = false;
  /** Position in seconds from the song start. Valid when `hasSeconds`. */
  double positionSeconds = 0.0;
  /** `positionSeconds` is the host's, or derived from its sample position. */
  bool hasSeconds = false;
  /** Quarter-note position where the current bar began. */
  double barStartBeats = 0.0;
  /** The bar that began there, counted from 0 at the song's start. */
  int32_t barNumber = 0;
  /** The host's loop, in quarter notes, when it says (`hasLoop`): what a
   *  looper or a synced delay needs to wrap WITH the host rather than a beat
   *  after it. `isLooping` says whether it is on; these say where it is. */
  double loopStartBeats = 0.0, loopEndBeats = 0.0; ///< End of the host's loop, in quarter notes; valid when `hasLoop`.
  /** The host reported a loop whose end is after its start, so
   *  `loopStartBeats` and `loopEndBeats` are its; when false both are 0. */
  bool hasLoop = false;
  /** Time signature, beats per bar as written (the 6 of 6/8). 4/4 when the
   *  host gives none; beatsPerBar() turns the pair into quarter notes. */
  int timeSigNumerator = 4;
  /** Time signature, the note value of one beat (the 8 of 6/8). */
  int timeSigDenominator = 4;

  /** Seconds per quarter note. Falls back to 120 BPM when the host said
   *  nothing, so a synced effect still produces a musical result rather than a
   *  division by zero. */
  double secondsPerBeat() const {
    // An infinite tempo is no tempo either: it was 0 seconds a beat, and an
    // LFO synced to it ran at an infinite rate into a NaN phase.
    const double bpm = (hasTempo && tempo > 1.0 && std::isfinite(tempo)) ? tempo : 120.0;
    return 60.0 / bpm;
  }

  /** A bar, in QUARTER NOTES -- which is what `positionBeats` counts.
   *
   *  Six eight is six eighths, and an eighth is half a quarter, so the bar is
   *  THREE and not six. Reading the numerator as the bar length is the mistake
   *  that puts every bar-synced shape a third out in three four and twice out
   *  in six eight, and it is a mistake worth having one place to make.
   *
   *  It was inline in barPhase() and nowhere else, so the wasm ABI -- which
   *  builds barNumber and barStartBeats -- had its own copy that said four,
   *  always. */
  double beatsPerBar() const {
    const int d = timeSigDenominator > 0 ? timeSigDenominator : 4;
    const int n = timeSigNumerator > 0 ? timeSigNumerator : 4;
    return (double) n * (4.0 / (double) d);
  }

  /** How far into the current bar we are, 0..1. Useful for bar-synced shapes. */
  double barPhase() const {
    if (!hasBeats) return 0.0;
    const double beatsPerBar = this->beatsPerBar();
    if (beatsPerBar <= 0.0) return 0.0;
    const double into = positionBeats - barStartBeats;
    const double phase = into / beatsPerBar;
    return phase - std::floor(phase);
  }
};

namespace transportdetail {
/** A host's transport with every number that is not finite taken as not
 *  sent: its flag cleared and the value back at its default. Each format's
 *  reader ends with it. An infinite tempo was 0 seconds a beat, and a NaN
 *  position a NaN phase in whatever counted from it -- SyncedLfo stood still
 *  for good once the transport stopped. A bar start that is not finite is 0;
 *  it has no flag of its own. */
inline void keepFinite(TransportInfo& t) {
  if (!std::isfinite(t.tempo)) {
    t.tempo = 120.0;
    t.hasTempo = false;
  }
  if (!std::isfinite(t.positionBeats)) {
    t.positionBeats = 0.0;
    t.hasBeats = false;
  }
  if (!std::isfinite(t.barStartBeats)) t.barStartBeats = 0.0;
  if (!std::isfinite(t.positionSeconds)) {
    t.positionSeconds = 0.0;
    t.hasSeconds = false;
  }
  if (!std::isfinite(t.loopStartBeats) || !std::isfinite(t.loopEndBeats)) {
    t.loopStartBeats = t.loopEndBeats = 0.0;
    t.hasLoop = false;
  }
}

/** The bar a downbeat `beats` into the song begins, counted from 0 in bars of
 *  `perBar` beats, for a host that gives the downbeat but not its number. 0
 *  where that is no int: a NaN, infinite or far-off downbeat cast to an int
 *  was undefined. */
inline int32_t barAt(double beats, double perBar) {
  const double bar = perBar > 0.0 ? std::floor(beats / perBar + 0.5) : 0.0;
  return bar > -2.0e9 && bar < 2.0e9 ? (int32_t) bar : 0;
}

/** The time signature a host gave as numbers of its own kind, into `t`. Only
 *  one that is a signature: 3e9 beats to the bar, cast to an int, was
 *  undefined, and a NaN too. Otherwise what `t` has stays. */
inline void setSignature(TransportInfo& t, double numerator, double denominator) {
  if (!(numerator > 0.0 && numerator < 1e6 && denominator >= 1.0 && denominator < 1e6)) return;
  t.timeSigNumerator = (int) (numerator + 0.5);
  t.timeSigDenominator = (int) (denominator + 0.5);
}

/** `t` as it will be `seconds` later at an even tempo: the position, and the
 *  bar it is in. Stopped, it stays where it is. Backwards for a negative
 *  `seconds`. It does not wrap at the end of a loop. */
inline void advance(TransportInfo& t, double seconds) {
  if (!t.isPlaying) return;
  if (t.hasSeconds) t.positionSeconds += seconds;
  if (!t.hasBeats || !t.hasTempo) return;
  t.positionBeats += seconds * t.tempo / 60.0;
  const double perBar = t.beatsPerBar();
  const double bars = std::floor((t.positionBeats - t.barStartBeats) / perBar);
  if (bars != 0.0 && bars > -2e9 && bars < 2e9) { // an int's worth, and NaN out
    t.barStartBeats += bars * perBar;
    const double number = (double) t.barNumber + bars;
    t.barNumber = number > -2.0e9 && number < 2.0e9 ? (int32_t) number : 0;
  }
}

/** A transport fit to hand to a plugin: finite, a tempo above zero, a
 *  signature and a loop that are one, and the bar worked out from the
 *  position where the one given does not hold it -- a caller that knows only
 *  how far in the song is leaves bar 0 there, 17 beats in. */
inline void complete(TransportInfo& t) {
  keepFinite(t);
  if (!(t.tempo > 0.0)) {
    t.tempo = 120.0;
    t.hasTempo = false;
  }
  if (t.timeSigNumerator < 1 || t.timeSigNumerator > 65535 || t.timeSigDenominator < 1 ||
      t.timeSigDenominator > 65535)
    t.timeSigNumerator = t.timeSigDenominator = 4;
  if (t.hasLoop && !(t.loopEndBeats > t.loopStartBeats)) t.hasLoop = false;
  if (!t.hasBeats) return;
  const double perBar = t.beatsPerBar();
  const double into = t.positionBeats - t.barStartBeats;
  if (!(into >= 0.0 && into < perBar)) {
    t.barStartBeats = std::floor(t.positionBeats / perBar) * perBar;
    t.barNumber = barAt(t.barStartBeats, perBar);
  } else if (t.barNumber == 0 && t.barStartBeats != 0.0) {
    t.barNumber = barAt(t.barStartBeats, perBar);
  }
}

/** The beat a host's plugins are told where nobody said which it is and the
 *  format has no way to leave it out: counted on at the tempo while it plays,
 *  from the last one known. A 0 there is the song's start, in every block. */
struct BeatCount {
  double next = 0.0;
  /** `t`, already complete, with this beat if it has none. */
  void fill(TransportInfo& t) const {
    if (t.hasBeats) return;
    t.positionBeats = next;
    t.barStartBeats = 0.0;
    t.barNumber = 0;
    t.hasBeats = true;
    complete(t);
  }
  /** `t`, filled, was what `seconds` of sound began with. */
  void ran(const TransportInfo& t, double seconds) {
    next = t.positionBeats + (t.isPlaying ? seconds * t.tempo / 60.0 : 0.0);
  }
};
} // namespace transportdetail

/** A musical division. `Straight` is the plain note, `Dotted` is 1.5x,
 *  `Triplet` is 2/3: the three every synced control offers. */
enum class NoteFlavour {
  Straight, ///< the plain note: a 1/8 is half a beat
  Dotted,   ///< one and a half times the plain note
  Triplet   ///< two thirds of the plain note: three in the time of two
};

/**
 * Musical note lengths in beats. A quarter note is 1 beat by definition, so
 * everything else scales from there. Kept as free functions rather than a table
 * so a generated plugin can ask for "1/16 dotted" without a lookup it has to
 * get right.
 */
inline double noteLengthInBeats(int denominator, NoteFlavour flavour = NoteFlavour::Straight) {
  // 1/4 == 1 beat; 1/8 == 0.5; 1/1 == 4.
  const double beats = 4.0 / (double) (denominator > 0 ? denominator : 4);
  switch (flavour) {
    case NoteFlavour::Dotted: return beats * 1.5;
    case NoteFlavour::Triplet: return beats * (2.0 / 3.0);
    case NoteFlavour::Straight:
    default: return beats;
  }
}

/** Seconds for a musical division at the transport's tempo. */
inline double noteLengthInSeconds(const TransportInfo& t, int denominator,
                                  NoteFlavour flavour = NoteFlavour::Straight) {
  return noteLengthInBeats(denominator, flavour) * t.secondsPerBeat();
}

/** Samples for a musical division: what a delay line actually needs. */
inline double noteLengthInSamples(const TransportInfo& t, double sampleRate, int denominator,
                                  NoteFlavour flavour = NoteFlavour::Straight) {
  return noteLengthInSeconds(t, denominator, flavour) * sampleRate;
}

/** Hertz for a division: what an LFO actually needs. */
inline double noteRateInHz(const TransportInfo& t, int denominator,
                           NoteFlavour flavour = NoteFlavour::Straight) {
  const double secs = noteLengthInSeconds(t, denominator, flavour);
  return secs > 1e-9 ? 1.0 / secs : 1.0;
}

/**
 * An LFO that stays locked to the host's timeline.
 *
 * Free-running phase drifts: stop and restart playback, or loop a bar, and a
 * plain oscillator is wherever it happened to be. This derives phase from the
 * transport's beat position instead, so the same bar always sounds the same,
 * which is the entire reason a producer syncs a modulation in the first place.
 * When the host isn't playing (or reports no beats) it free-runs, so the plugin
 * still moves while auditioning.
 */
class SyncedLfo {
public:
  /** The rate nextPhase() advances at, in Hz. A rate of 1 or less is taken
   *  as 48000. Takes effect at the next update(). */
  void setSampleRate(double sr) { sampleRate_ = ::sonore::detail::usableSampleRate(sr); }

  /** Call once per block. `beatsPerCycle` comes from noteLengthInBeats(). */
  void update(const TransportInfo& t, double beatsPerCycle) {
    beatsPerCycle_ = beatsPerCycle > 1e-6 ? beatsPerCycle : 1.0;
    locked_ = t.hasBeats && t.isPlaying;
    if (locked_) {
      // A position that is not a finite number is no position: the phase
      // runs on from where it was. Taken, it was NaN, and the LFO stood
      // still at 0 for good once the transport stopped.
      const double cycles = t.positionBeats / beatsPerCycle_;
      if (std::isfinite(cycles)) phase_ = cycles - std::floor(cycles);
    }
    const double hz = 1.0 / (beatsPerCycle_ * t.secondsPerBeat());
    increment_ = hz / sampleRate_;
    if (!std::isfinite(increment_)) increment_ = 0.0;
  }

  /** Advance one sample and return the phase, 0..1. */
  inline float nextPhase() {
    // In float the last hair under a turn rounds up to a whole one, and a
    // cycle shorter than a sample goes round more than once in a step.
    const float p = phase_ < 0.99999994 ? (float) phase_ : 0.99999994f;
    phase_ += increment_;
    if (phase_ >= 1.0) phase_ -= std::floor(phase_);
    return p;
  }

  // ── Shapes ──────────────────────────────────────────────────
  //
  // ALL of them run -1..1. That is worth stating because it did not use to be
  // true: sine was bipolar and triangle ran 0..1, so a plugin offering a
  // shape switch changed the modulation's depth AND its centre when the user
  // moved it -- a vibrato that jumped up an octave on the way past triangle.
  // Nothing had called either of them, which is the only reason it was safe
  // to make them agree.
  //
  // Depth and offset belong to the caller: `centre + depth * lfo.nextSine()`
  // says what it does, where a shape that quietly arrives pre-offset does
  // not. For the 0..1 form a modulation target usually wants, unipolar().

  /** Turn any shape into 0..1, for a target that has no negative half. */
  static inline float unipolar(float bipolar) { return 0.5f * (bipolar + 1.0f); }

  /** The phase is already in turns, so the polynomial sine takes it as is:
   *  one call per sample, no multiply by 2*pi, no library sine. */
  inline float nextSine() { return fastmath::sinTurns(nextPhase()); }

  /** Triangle, -1 at the start of the cycle, +1 halfway, back to -1. */
  inline float nextTriangle() {
    const float p = nextPhase();
    // Up from -1 to +1 over the first half, back down over the second.
    return p < 0.5f ? (p * 4.0f - 1.0f) : (3.0f - p * 4.0f);
  }

  /** Rising sawtooth. The falling one is its negative, which is cheaper for a
   *  caller to write than for this to offer twice. */
  inline float nextSaw() { return nextPhase() * 2.0f - 1.0f; }

  /** Square, and the one shape here with a real caveat: it steps. Modulating
   *  an amplitude or a filter cutoff with it clicks unless the target is
   *  smoothed, which is the caller's decision and not something an LFO can
   *  make on their behalf. */
  inline float nextSquare() { return nextPhase() < 0.5f ? 1.0f : -1.0f; }

  /** True when the last update() saw the host playing with a beat position,
   *  so the phase follows the timeline; false while it free-runs. */
  bool isLocked() const { return locked_; }
  /** Phase back to the start of the cycle. While locked, the next update()
   *  sets the phase from the transport anyway; this matters for free-running. */
  void reset() { phase_ = 0.0; }

private:
  double sampleRate_ = 48000.0;
  double phase_ = 0.0;
  double increment_ = 0.0;
  double beatsPerCycle_ = 1.0;
  bool locked_ = false;
};

} // namespace sonore
