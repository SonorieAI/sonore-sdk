// SPDX-License-Identifier: Apache-2.0
// One bad sample must not be the end of a plugin.
//
// A NaN has to come from somewhere: a neighbour with a bug, a host that hands
// over a buffer it never cleared, a division by zero three plugins back. It is
// one sample. But a recursive filter that has met one computes every sample
// after it from it, and all of them are NaN -- for as long as the project is
// open, whatever is played, with the bypass in as much as out, because nought
// times a NaN is a NaN.
//
// So: two of everything, fed the same signal. One is given a single sample that
// is not audio. Within a second the two have to be making the same sound again.
// Then the same with a control set to nonsense and set back. And since it is two
// of everything: a reset has to leave nothing of what was played before it.
//
// A finite sample no audio has -- 1e38 -- is one of the four: it is what a
// neighbour's overflow sends, and the NaN guards do not see it.
#include <sonore/dsp.h>
#include <sonore/filter_design.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static int g_part = 0, g_parts = 1, g_next = 0;
static float kRate = 48000.0f;

static float noise(uint32_t& s) {
  s = s * 1664525u + 1013904223u;
  return (float) (int32_t) s / 2147483648.0f;
}

static void say(bool ok, const char* name, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %-24s %s\n", ok ? "ok  " : "FAIL", name, what);
}

template <typename T, typename = void>
struct HasReset : std::false_type {};
template <typename T>
struct HasReset<T, std::void_t<decltype(std::declval<T&>().reset())>> : std::true_type {};

template <typename T, typename = void>
struct HasRate : std::false_type {};
template <typename T>
struct HasRate<T, std::void_t<decltype(std::declval<T&>().setSampleRate(1.0f))>> : std::true_type {};
template <typename T, typename = void>
struct HasSpec : std::false_type {};
template <typename T>
struct HasSpec<T, std::void_t<decltype(std::declval<T&>().prepare(ProcessSpec{}))>> : std::true_type {};

/** `setup(D&)` leaves it playing something, `step(D&, x)` is one sample, and
 *  `spoil(D&, v)`, if there is one, sets every control to v. */
/** Off while a setup is only being repeated: what is said to it from prepare()
 *  is not said again. */
static bool g_first = true;

/** A rate that is no rate -- NaN, infinite, 0, negative, past 10 MHz -- given
 *  to setSampleRate() or prepare() is 48 kHz, so what is set up at it plays.
 *  Before, "> 1" was the only test, and an infinite rate passed it: five of
 *  these played NaN for good, and in five more the rate became a delay
 *  length through an int conversion that is undefined behaviour (which
 *  verify:sanitize's float-cast-overflow reports). */
template <typename D, typename Setup, typename Step>
static void badRate(const char* name, Setup setup, Step step) {
  const float inf = std::numeric_limits<float>::infinity();
  const float rates[] = {std::nanf(""), inf, -inf, 0.0f, -48000.0f, 1e20f};
  const char* const what[] = {"NaN", "inf", "-inf", "0", "-48000", "1e20"};
  const float good = kRate;
  std::string failed;
  for (int k = 0; k < 6; ++k) {
    kRate = rates[k];
    g_first = true;
    auto d = std::make_unique<D>();
    setup(*d);
    uint32_t seed = 3;
    bool finite = true;
    for (int i = 0; i < 2048; ++i)
      if (!std::isfinite(step(*d, 0.3f * noise(seed)))) finite = false;
    if (!finite) failed += std::string(" ") + what[k];
  }
  kRate = good;
  g_first = true;
  ++g_checks;
  if (!failed.empty()) ++g_failures;
  std::printf("  %s %-24s a rate that is no rate%s\n", failed.empty() ? "ok  " : "FAIL", name, failed.c_str());
}

template <typename D, typename Setup, typename Step>
static void sample(const char* name, Setup setup, Step step, std::function<void(D&, float)> spoil = {}) {
  if (g_next++ % g_parts != g_part) return; // the test in parts, to run beside each other
  badRate<D>(name, setup, step);
  const float inf = std::numeric_limits<float>::infinity();
  const float bad[] = {std::nanf(""), inf, -inf, 1e38f};
  const char* const what[] = {"NaN", "inf", "-inf", "1e38"};
  for (int way = 0; way < (spoil ? 2 : 1); ++way) {
    std::string failed;
    for (int k = 0; k < 4; ++k) {
      auto a = std::make_unique<D>(), b = std::make_unique<D>();
      setup(*a);
      setup(*b);
      uint32_t seed = 1;
      const int before = 6000, heal = 48000, listen = 4000;
      double wrong = 0.0, right = 0.0;
      bool finite = true;
      for (int i = 0; i < before + heal + listen; ++i) {
        const float x = 0.25f * noise(seed) + 0.2f * std::sin((float) (i % 48000) * 0.0288f);
        float given = x;
        if (i == before && way == 0) given = bad[k];
        if (i == before && way == 1) spoil(*a, bad[k]);
        // Both, because setting up starts an LFO over and a sweep has a level.
        if (i == before + 64 && way == 1) setup(*a), setup(*b);
        const float ya = step(*a, given), yb = step(*b, x);
        if (i < before + heal) continue;
        if (!std::isfinite(ya)) finite = false;
        else wrong += (double) ya * ya;
        right += (double) yb * yb;
      }
      const double ratio = std::sqrt((wrong + 1e-12) / (right + 1e-12));
      if (!finite) failed += std::string(" ") + what[k] + ":for-ever";
      else if (ratio < 0.7 || ratio > 1.4)
        failed += std::string(" ") + what[k] + ":level x" + std::to_string(ratio);
    }
    ++g_checks;
    if (!failed.empty()) ++g_failures;
    std::printf("  %s %-24s %s%s\n", failed.empty() ? "ok  " : "FAIL", name,
                way ? "a control" : "a sample", failed.c_str());
  }

  // And a reset is a reset. One has had a second of noise, stopped mid-swing,
  // and the other has never played; both are reset; from there they are the
  // same, or a song bounced twice is two different files. It is a NEW one and
  // not one that heard silence: dice that have been thrown as often agree.
  if constexpr (HasReset<D>::value) {
    auto a = std::make_unique<D>(), b = std::make_unique<D>();
    setup(*a);
    setup(*b);
    uint32_t seed = 7;
    for (int i = 0; i < 48123; ++i) step(*a, 0.8f * noise(seed));
    a->reset();
    b->reset();
    double worst = 0.0, level = 0.0;
    for (int i = 0; i < 24000; ++i) {
      const float x = 0.25f * noise(seed);
      const double ya = step(*a, x), yb = step(*b, x);
      worst = std::fmax(worst, std::fabs(ya - yb));
      level = std::fmax(level, std::fabs(yb));
    }
    ++g_checks;
    const bool same = worst <= 1e-4 * level;
    if (!same) ++g_failures;
    std::printf("  %s %-24s a reset", same ? "ok  " : "FAIL", name);
    if (!same) std::printf(": %g left over, of %g", worst, level);
    std::printf("\n");
  }

  // And told again what it is already set to, which is how a plugin that reads
  // its parameters every block does it, it goes on as if nothing was said.
  {
    auto a = std::make_unique<D>(), b = std::make_unique<D>();
    setup(*a);
    setup(*b);
    g_first = false;
    uint32_t seed = 7;
    double worst = 0.0, level = 0.0;
    for (int i = 0; i < 24000; ++i) {
      if (i % 128 == 0) setup(*b);
      const float x = 0.25f * noise(seed);
      const double ya = step(*a, x), yb = step(*b, x);
      worst = std::fmax(worst, std::fabs(ya - yb));
      level = std::fmax(level, std::fabs(ya));
    }
    g_first = true;
    ++g_checks;
    const bool same = worst <= 5e-3 * level;
    if (!same) ++g_failures;
    std::printf("  %s %-24s set to what it is", same ? "ok  " : "FAIL", name);
    if (!same) std::printf(": %g apart, of %g", worst, level);
    std::printf("\n");
  }

  // And one that has been played with its controls elsewhere, and had them put
  // back, is one they were never moved on. What is left of the other setting is a
  // preset that sounds different for the one that was loaded before it.
  if constexpr (HasReset<D>::value) {
    std::string failed;
    for (float v : {0.0f, 0.3f, 1.0f, 7.0f, 900.0f}) {
      if (!spoil) break;
      auto a = std::make_unique<D>(), b = std::make_unique<D>();
      setup(*a);
      setup(*b);
      spoil(*b, v);
      uint32_t seed = 7;
      for (int i = 0; i < 6000; ++i) step(*b, 0.5f * noise(seed));
      g_first = false;
      setup(*b);
      g_first = true;
      a->reset();
      b->reset();
      double worst = 0.0, level = 0.0;
      for (int i = 0; i < 12000; ++i) {
        const float x = 0.25f * noise(seed);
        const double ya = step(*a, x), yb = step(*b, x);
        worst = std::fmax(worst, std::fabs(ya - yb));
        level = std::fmax(level, std::fabs(ya));
      }
      // Not nothing: a Baxandall finds each pot's place with the other where it is,
      // which is a hundredth of a decibel.
      if (!(worst <= 1.5e-3 * level))
        failed += " " + std::to_string(v) + ": " + std::to_string(worst) + " apart, of " + std::to_string(level);
    }
    ++g_checks;
    if (!failed.empty()) ++g_failures;
    std::printf("  %s %-24s been elsewhere%s\n", failed.empty() ? "ok  " : "FAIL", name, failed.c_str());
  }

}

#define STEREO [](auto& d, float x) { float l = x, r = -0.7f * x; d.process(l, r); return l + 0.5f * r; }
#define MONO [](auto& d, float x) { return d.process(x); }
#define RATE if (g_first) d.setSampleRate(kRate)
#define SPEC if (g_first) d.prepare(ProcessSpec{kRate, 128, 2})

int main(int argc, char** argv) {
  if (argc == 3) g_part = std::atoi(argv[1]), g_parts = std::atoi(argv[2]);
  std::printf("── one bad sample, or one bad setting, and then a second ──\n");

  sample<Biquad>("Biquad", [](auto& d) { RATE; d.lowpass(1000, 0.7f); }, MONO, [](auto& d, float v) { d.lowpass(v, v); });
  sample<SVF>("SVF", [](auto& d) { RATE; d.set(1000, 0.7f); }, [](auto& d, float x) { d.process(x); return d.lp; }, [](auto& d, float v) { d.set(v, v); });
  sample<LadderFilter>("LadderFilter", [](auto& d) { RATE; d.setDrive(0.5f); d.setSaturation(1.0f); d.set(1000, 0.5f); }, MONO, [](auto& d, float v) { d.set(v, v); d.setDrive(v); d.setSaturation(v); });
  sample<DcBlocker>("DcBlocker", [](auto& d) { RATE; }, MONO);
  sample<EnvFollower>("EnvFollower", [](auto& d) { RATE; d.setTimes(5, 50); }, MONO, [](auto& d, float v) { d.setTimes(v, v); });
  sample<Smooth>("Smooth", [](auto& d) { d.setup(kRate, 8); }, [](auto& d, float x) { return d.next(x); });
  sample<LogSmooth>("LogSmooth", [](auto& d) { d.setup(kRate, 8); }, [](auto& d, float x) { return d.next(std::fabs(x) + 0.1f); });
  sample<Compressor>("Compressor", [](auto& d) { RATE; d.setThreshold(-20); d.setRatio(4); d.setAttack(5); d.setRelease(50); d.setKnee(6); d.setMakeup(3); }, MONO, [](auto& d, float v) { d.setThreshold(v); d.setRatio(v); d.setAttack(v); d.setRelease(v); d.setKnee(v); d.setMakeup(v); });
  sample<OptoCompressor>("OptoCompressor", [](auto& d) { RATE; d.setPeakReduction(0.6f); d.setMakeup(3); d.setEmphasis(0.3f); }, MONO, [](auto& d, float v) { d.setPeakReduction(v); d.setMakeup(v); d.setEmphasis(v); });
  // Not its input knob: 360 dB of drive is a signal, and a real envelope takes
  // forty release times to let go of one.
  sample<FetCompressor>("FetCompressor", [](auto& d) { RATE; d.setInput(6); d.setOutput(-3); d.setAttackMicroseconds(100); d.setRelease(100); d.setGrain(0.1f); }, MONO, [](auto& d, float v) { d.setAttackMicroseconds(v); d.setRelease(v); d.setGrain(v); });
  sample<VcaCompressor>("VcaCompressor", [](auto& d) { RATE; d.setThreshold(-20); d.setRatio(4); d.setKnee(6); d.setAttack(5); d.setRelease(50); d.setMakeup(3); d.setRmsTime(10); d.setAutoRelease(true); }, MONO, [](auto& d, float v) { d.setThreshold(v); d.setRatio(v); d.setKnee(v); d.setAttack(v); d.setRelease(v); d.setMakeup(v); d.setRmsTime(v); });
  sample<Expander>("Expander", [](auto& d) { RATE; d.setThreshold(-20); d.setRatio(2); d.setKnee(6); d.setRange(-40); d.setAttack(5); d.setRelease(50); }, MONO, [](auto& d, float v) { d.setThreshold(v); d.setRatio(v); d.setKnee(v); d.setRange(v); d.setAttack(v); d.setRelease(v); });
  sample<UpwardCompressor>("UpwardCompressor", [](auto& d) { RATE; d.setThreshold(-20); d.setRatio(2); d.setKnee(6); d.setMaxGain(12); d.setAttack(5); d.setRelease(50); }, MONO, [](auto& d, float v) { d.setThreshold(v); d.setRatio(v); d.setKnee(v); d.setMaxGain(v); d.setAttack(v); d.setRelease(v); });
  sample<TransientShaper>("TransientShaper", [](auto& d) { RATE; d.setAttack(0.5f); d.setSustain(-0.3f); }, MONO, [](auto& d, float v) { d.setAttack(v); d.setSustain(v); });
  sample<DeEsser>("DeEsser", [](auto& d) { SPEC; d.setFrequency(6000); d.setThreshold(-30); d.setRatio(4); d.setAttack(1); d.setRelease(50); }, MONO, [](auto& d, float v) { d.setFrequency(v); d.setThreshold(v); d.setRatio(v); d.setAttack(v); d.setRelease(v); });
  sample<NoiseGate>("NoiseGate", [](auto& d) { SPEC; d.setThreshold(-40); d.setHysteresis(6); d.setTimes(1, 10, 50); }, MONO, [](auto& d, float v) { d.setThreshold(v); d.setHysteresis(v); d.setTimes(v, v, v); });
  sample<Limiter<>>("Limiter", [](auto& d) { SPEC; d.setCeiling(-6); d.setRelease(50); d.setLookahead(2); }, STEREO, [](auto& d, float v) { d.setCeiling(v); d.setRelease(v); d.setLookahead(v); });
  sample<TruePeakLimiter>("TruePeakLimiter", [](auto& d) { SPEC; d.setCeiling(-6); d.setRelease(50); d.setLookahead(2); }, STEREO, [](auto& d, float v) { d.setCeiling(v); d.setRelease(v); d.setLookahead(v); });
  sample<MultibandDynamics<>>("MultibandDynamics", [](auto& d) { SPEC; d.setCrossover(0, 200); d.setCrossover(1, 2000); }, STEREO, [](auto& d, float v) { d.setCrossover(0, v); });
  sample<DynamicEq<>>("DynamicEq", [](auto& d) { RATE; DynamicEq<>::Band b; b.staticGainDb = 3; b.ratio = 3; d.setBand(0, b); }, MONO, [](auto& d, float v) { DynamicEq<>::Band b; b.hz = b.q = b.staticGainDb = b.thresholdDb = b.ratio = b.kneeDb = b.attackMs = b.releaseMs = b.rangeDb = v; d.setBand(0, b); });
  sample<ParametricEq<>>("ParametricEq", [](auto& d) { RATE; ParametricEq<>::Band b; b.gainDb = 6; b.enabled = true; d.setBand(0, b); }, MONO, [](auto& d, float v) { ParametricEq<>::Band b; b.enabled = true; b.gainDb = b.hz = b.q = v; d.setBand(0, b); });
  sample<PassiveEq>("PassiveEq", [](auto& d) { RATE; d.setLowBoost(0.5f); d.setHighBoost(0.5f); d.setLowFrequency(60); d.setHighFrequency(8000); d.setBandwidth(0.5f); d.setHighCut(0.2f); d.setHighCutFrequency(10000); d.setLowCut(0.2f); }, MONO, [](auto& d, float v) { d.setLowBoost(v); d.setHighBoost(v); d.setLowFrequency(v); d.setHighFrequency(v); d.setBandwidth(v); d.setHighCut(v); d.setHighCutFrequency(v); d.setLowCut(v); });
  sample<TiltEq>("TiltEq", [](auto& d) { RATE; d.setPivot(800); d.setTilt(4); }, MONO, [](auto& d, float v) { d.setPivot(v); d.setTilt(v); });
  sample<Baxandall>("Baxandall", [](auto& d) { RATE; d.setBass(6); d.setTreble(-3); }, MONO, [](auto& d, float v) { d.setBass(v); d.setTreble(v); d.setBassPot(v); d.setTreblePot(v); });
  sample<LinkwitzRiley>("LinkwitzRiley", [](auto& d) { RATE; d.setCrossover(800); }, [](auto& d, float x) { float l, h; d.process(x, l, h); return l + h; }, [](auto& d, float v) { d.setCrossover(v); });
  sample<LinkwitzRileyN<>>("LinkwitzRileyN", [](auto& d) { RATE; d.setCrossover(800, 4); }, [](auto& d, float x) { float l, h; d.process(x, l, h); return l + h; }, [](auto& d, float v) { d.setCrossover(v, 4); });
  sample<Reverb>("Reverb", [](auto& d) { SPEC; d.setParameters({}); }, STEREO, [](auto& d, float v) { Reverb::Parameters p; p.roomSize = p.damping = p.width = p.mix = v; d.setParameters(p); });
  sample<FdnReverb<>>("FdnReverb", [](auto& d) { SPEC; d.setParameters(FdnReverb<>::Parameters{}); }, STEREO, [](auto& d, float v) { FdnReverb<>::Parameters p; p.size = p.decay = p.damping = p.modulation = p.preDelayMs = p.width = p.mix = v; d.setParameters(p); });
  sample<PlateReverb>("PlateReverb", [](auto& d) { SPEC; d.setParameters(PlateReverb::Parameters{}); }, STEREO, [](auto& d, float v) { PlateReverb::Parameters p; p.predelayMs = p.bandwidthHz = p.dampingHz = p.decay = p.modDepth = p.modRateHz = p.mix = v; d.setParameters(p); });
  sample<SpringReverb<>>("SpringReverb", [](auto& d) { SPEC; d.setParameters(SpringReverb<>::Parameters{}); }, STEREO, [](auto& d, float v) { SpringReverb<>::Parameters p; p.decay = p.tension = p.transitionHz = p.resonanceDb = p.damping = p.size = p.mix = v; d.setParameters(p); });
  sample<EarlyReflections<>>("EarlyReflections", [](auto& d) { SPEC; }, [](auto& d, float x) { float l = 0, r = 0; d.process(x, l, r); return l + r; });
  sample<Chorus>("Chorus", [](auto& d) { SPEC; d.setRate(0.5f); d.setDepth(3); d.setCentreDelay(12); d.setFeedback(0.4f); d.setMix(0.5f); }, STEREO, [](auto& d, float v) { d.setRate(v); d.setDepth(v); d.setCentreDelay(v); d.setFeedback(v); d.setMix(v); });
  sample<Phaser>("Phaser", [](auto& d) { SPEC; d.setRate(0.5f); d.setDepth(0.7f); d.setFeedback(0.6f); d.setMix(0.5f); }, STEREO, [](auto& d, float v) { d.setRate(v); d.setDepth(v); d.setFeedback(v); d.setMix(v); });
  sample<Flanger>("Flanger", [](auto& d) { SPEC; d.setRate(0.5f); d.setDepth(2); d.setMinimumDelay(1); d.setFeedback(0.6f); d.setMix(0.5f); }, STEREO, [](auto& d, float v) { d.setRate(v); d.setDepth(v); d.setMinimumDelay(v); d.setFeedback(v); d.setMix(v); });
  sample<StereoDelay<>>("StereoDelay", [](auto& d) { SPEC; d.setParameters(StereoDelay<>::Parameters{}); }, STEREO, [](auto& d, float v) { StereoDelay<>::Parameters p; p.timeMs = p.timeRightMs = p.feedback = p.dampingHz = p.lowCutHz = p.modDepthMs = p.modRateHz = p.mix = v; d.setParameters(p); });
  sample<Tremolo>("Tremolo", [](auto& d) { RATE; d.setRate(5); d.setDepth(0.5f); }, MONO, [](auto& d, float v) { d.setRate(v); d.setDepth(v); d.setStereoPhase(v); });
  sample<Vibrato<>>("Vibrato", [](auto& d) { RATE; d.setRate(5); d.setDepthCents(20); }, MONO, [](auto& d, float v) { d.setRate(v); d.setDepthCents(v); });
  sample<RingModulator>("RingModulator", [](auto& d) { RATE; d.setCarrier(300); d.setMix(0.5f); }, MONO, [](auto& d, float v) { d.setCarrier(v); d.setMix(v); });
  sample<FrequencyShifter>("FrequencyShifter", [](auto& d) { RATE; d.setShift(100); }, MONO, [](auto& d, float v) { d.setShift(v); });
  sample<PitchShifter<>>("PitchShifter", [](auto& d) { RATE; d.setWindowMs(40); d.setSemitones(3); }, MONO, [](auto& d, float v) { d.setSemitones(v); });
  sample<PitchCorrector>("PitchCorrector", [](auto& d) { RATE; d.setRetune(20); d.setAmount(1); }, MONO, [](auto& d, float v) { d.setRetune(v); d.setAmount(v); d.setReference(v); });
  sample<PhaseVocoder<>>("PhaseVocoder", [](auto& d) { if (g_first) d.prepare(); d.setSemitones(3); }, MONO, [](auto& d, float v) { d.setSemitones(v); });
  sample<Distortion<>>("Distortion", [](auto& d) { RATE; d.setDrive(12); d.setBias(0.1f); d.setTone(5000); d.setMix(0.8f); d.setAutoGain(true); }, MONO, [](auto& d, float v) { d.setDrive(v); d.setBias(v); d.setTone(v); d.setMix(v); });
  sample<DiodeClipper>("DiodeClipper", [](auto& d) { RATE; d.setInputGain(5); }, MONO, [](auto& d, float v) { d.setInputGain(v); });
  sample<OversampledDiodeClipper<>>("OversampledDiodeClipper", [](auto& d) { RATE; }, MONO);
  sample<FuzzFace>("FuzzFace", [](auto& d) { RATE; d.setFuzz(0.7f); d.setVolume(0.5f); d.setSourceImpedance(10000); }, MONO, [](auto& d, float v) { d.setFuzz(v); d.setVolume(v); d.setSourceImpedance(v); });
  sample<TubeScreamer>("TubeScreamer", [](auto& d) { RATE; d.setDrive(0.6f); d.setTone(0.5f); d.setLevel(0.5f); }, MONO, [](auto& d, float v) { d.setDrive(v); d.setTone(v); d.setLevel(v); });
  sample<TubeStage>("TubeStage", [](auto& d) { RATE; d.setInputGain(1); d.setOutputGain(1); }, MONO, [](auto& d, float v) { d.setInputGain(v); d.setOutputGain(v); });
  sample<ToneStack>("ToneStack", [](auto& d) { RATE; d.setBass(0.5f); d.setMid(0.5f); d.setTreble(0.5f); }, MONO, [](auto& d, float v) { d.setBass(v); d.setMid(v); d.setTreble(v); });
  sample<TapeSaturator>("TapeSaturator", [](auto& d) { RATE; TapeSaturator::Parameters p; d.setParameters(p); }, MONO, [](auto& d, float v) { TapeSaturator::Parameters p; p.driveDb = p.width = p.hysteresis = p.speedIps = p.spacingUm = p.gapUm = p.thicknessUm = p.wow = p.flutter = v; d.setParameters(p); });
  sample<JilesAtherton>("JilesAtherton", [](auto& d) { d.setDrive(1); d.setWidth(0.5f); d.setHysteresis(0.3f); }, MONO, [](auto& d, float v) { d.setDrive(v); d.setWidth(v); d.setHysteresis(v); });
  sample<DiodeLadder>("DiodeLadder", [](auto& d) { RATE; d.setCutoff(1000); d.setResonance(0.5f); d.setSaturation(1); }, MONO, [](auto& d, float v) { d.setCutoff(v); d.setResonance(v); d.setSaturation(v); });
  sample<SallenKeyFilter>("SallenKeyFilter", [](auto& d) { RATE; d.setCutoff(1000); d.setResonance(0.5f); d.setSaturation(1); }, MONO, [](auto& d, float v) { d.setCutoff(v); d.setResonance(v); d.setSaturation(v); });
  sample<BitCrusher>("BitCrusher", [](auto& d) { d.setBits(6); }, MONO, [](auto& d, float v) { d.setBits(v); });
  sample<Decimator>("Decimator", [](auto& d) { RATE; d.setRate(8000); }, MONO, [](auto& d, float v) { d.setRate(v); });
  sample<WaveFolder>("WaveFolder", [](auto& d) { d.setDrive(3); d.setBias(0.1f); }, MONO, [](auto& d, float v) { d.setDrive(v); d.setBias(v); });
  sample<BallisticsFilter>("BallisticsFilter", [](auto& d) { RATE; d.setAttack(5); d.setRelease(50); }, MONO, [](auto& d, float v) { d.setAttack(v); d.setRelease(v); });
  sample<ChannelVocoder<>>("ChannelVocoder", [](auto& d) { RATE; d.setRange(100, 8000); d.setTimes(5, 50); d.setOutputGain(1); }, [](auto& d, float x) { return d.process(x, x * 0.5f); }, [](auto& d, float v) { d.setRange(v, v); d.setTimes(v, v); d.setOutputGain(v); });
  sample<FormantFilter>("FormantFilter", [](auto& d) { RATE; d.setVowel(1.5f); }, MONO, [](auto& d, float v) { d.setVowel(v); });
  sample<ModalResonator<>>("ModalResonator", [](auto& d) { RATE; d.setNumModes(3); for (int i = 0; i < 3; ++i) d.setMode(i, 300.0f * (float) (i + 1), 0.3f, 0.5f); }, MONO, [](auto& d, float v) { for (int i = 0; i < 3; ++i) d.setMode(i, v, v, v); });
  sample<Convolver<>>("Convolver", [](auto& d) { if (!g_first) return; std::vector<float> ir(1000); for (int i = 0; i < 1000; ++i) ir[(size_t) i] = std::exp(-0.01f * (float) i) * 0.1f; d.loadImpulse(ir.data(), ir.size()); }, MONO);
  sample<KWeighting>("KWeighting", [](auto& d) { RATE; }, MONO);
  sample<TruePeakMeter>("TruePeakMeter", [](auto&) {}, MONO);
  sample<CorrelationMeter>("CorrelationMeter", [](auto& d) { RATE; d.setTime(100); }, [](auto& d, float x) { d.process(x, 0.9f * x); return d.value(); });
  sample<Lfo>("Lfo", [](auto& d) { RATE; d.setRate(12); d.setPhaseOffset(0.1f); }, [](auto& d, float) { return d.next(); }, [](auto& d, float v) { d.setRate(v); d.setPhaseOffset(v); });
  sample<Oscillator>("Oscillator", [](auto& d) { RATE; d.setFreq(440); }, [](auto& d, float) { return d.saw(); }, [](auto& d, float v) { d.setFreq(v); });
  sample<UnisonOscillator<>>("UnisonOscillator", [](auto& d) { RATE; d.setVoices(3); d.setDetune(10); d.setSpread(0.5f); d.setFreq(440); }, [](auto& d, float) { float l = 0, r = 0; d.render(l, r); return l; }, [](auto& d, float v) { d.setDetune(v); d.setSpread(v); d.setFreq(v); });
  sample<HardSyncOscillator>("HardSyncOscillator", [](auto& d) { RATE; d.setMasterFreq(200); d.setRatio(1.7f); }, [](auto& d, float) { return d.next(); }, [](auto& d, float v) { d.setMasterFreq(v); d.setRatio(v); });
  sample<FmOperator>("FmOperator", [](auto& d) { RATE; d.setFreq(440); d.setFeedback(0.5f); d.setLevel(1); }, [](auto& d, float x) { return d.render(x); }, [](auto& d, float v) { d.setFreq(v); d.setFeedback(v); d.setLevel(v); });
  sample<CompensatedDryWetMixer<>>("CompensatedDryWetMixer", [](auto& d) { d.setMix(0.5f); if (g_first) d.setWetLatency(10); }, [](auto& d, float x) { return d.process(0, x, x); }, [](auto& d, float v) { d.setMix(v); });
  sample<StereoWidener>("StereoWidener", [](auto& d) { d.setWidth(1.5f); }, STEREO, [](auto& d, float v) { d.setWidth(v); });
  sample<Panner>("Panner", [](auto& d) { d.setPan(0.3f); }, [](auto& d, float x) { float l, r; d.process(x, l, r); return l + r; }, [](auto& d, float v) { d.setPan(v); });
  sample<GrainEngine<>>("GrainEngine", [](auto& d) { RATE; d.setParameters(GrainEngine<>::Parameters{}); }, [](auto& d, float x) { float l = 0, r = 0; d.write(x); d.render(l, r); return l; }, [](auto& d, float v) { GrainEngine<>::Parameters p; p.sizeMs = p.density = p.position = p.jitter = p.pitch = p.pitchJitter = p.spread = p.reverse = v; d.setParameters(p); });

  // The ones with dice in them, which have no level to compare.
  sample<Lfo>("Lfo, sample and hold", [](auto& d) { RATE; d.setRate(12); d.setShape(Lfo::Shape::SampleHold); }, [](auto& d, float) { return d.next(); });
  sample<Lfo>("Lfo, smooth random", [](auto& d) { RATE; d.setRate(12); d.setShape(Lfo::Shape::SmoothRandom); }, [](auto& d, float) { return d.next(); });
  sample<VelvetNoise>("VelvetNoise", [](auto& d) { RATE; }, [](auto& d, float) { return d.next(); });
  sample<KarplusStrong<>>("KarplusStrong", [](auto& d) { RATE; }, [](auto& d, float) { if (!d.isActive()) d.noteOn(110, 1); return d.render(); });
  sample<TapeSaturator>("TapeSaturator, worn", [](auto& d) { RATE; TapeSaturator::Parameters p; p.wow = p.flutter = 1; d.setParameters(p); }, MONO);

  // Three that a level could not catch.
  if (g_part == 0) {
    auto grains = std::make_unique<GrainEngine<>>();
    grains->setSampleRate(kRate);
    grains->setParameters(GrainEngine<>::Parameters{});
    const float nothing = 0.0f;
    grains->load(&nothing, 0);
    float l = 0.0f, r = 0.0f, most = 0.0f;
    for (int i = 0; i < 4800; ++i) {
      grains->render(l, r);
      most = std::fmax(most, std::fabs(l) + std::fabs(r));
    }
    say(most == 0.0f, "GrainEngine", "an empty sample is silence, and it comes back from it");

    Decimator held;
    held.setSampleRate(kRate);
    held.setRate(std::nanf(""));
    held.process(1.0f);
    held.setRate(8000.0f);
    int moved = 0;
    float last = 0.0f;
    for (int i = 0; i < 600; ++i) {
      const float y = held.process((float) i);
      moved += y != last;
      last = y;
    }
    say(moved >= 99, "Decimator", "a rate that was not a number does not freeze it");

    float loudest = 0.0f, after = 0.0f;
    for (float rate : {8000.0f, 48000.0f}) {
      Phaser p;
      p.setRate(1000.0f);
      p.prepare(ProcessSpec{rate, 128, 2});
      p.setDepth(1.0f);
      p.setFeedback(0.95f);
      p.setMix(1.0f);
      uint32_t seed = 1;
      const int second = (int) rate;
      for (int i = 0; i < 3 * second; ++i) {
        float a = i < second ? 0.5f * noise(seed) : 0.0f, b = a;
        p.process(a, b);
        loudest = std::fmax(loudest, std::fabs(a));
        if (i >= 3 * second - 1000) after = std::fmax(after, std::fabs(a));
      }
    }
    say(loudest < 50.0f && after < 1e-4f, "Phaser", "swept as fast as it will go with the feedback up, it dies away");
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE BAD AUDIO TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
