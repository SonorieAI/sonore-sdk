// SPDX-License-Identifier: Apache-2.0
// Sonore SDK example: a convolution reverb, and the integration proof for
// the other half of the toolkit.
//
// The sampler example proved the sample path. This one proves the convolution
// path, and it is the first plugin here that has to be honest about BOTH of a
// host's timing questions at once:
//
//   LATENCY: a partitioned convolver answers one block late. A host that is
//   not told compensates by the wrong amount, and the reverb sits behind the
//   dry signal in every parallel mix it is used in.
//
//   TAIL: a reverb keeps sounding after its input stops. A host that is not
//   told cuts the decay dead when the transport stops or when it renders, and
//   the user hears a reverb that works live and is truncated on export.
//
// Both are declared here, and both are checked by the host tests against the
// numbers this plugin actually produces.
#define SONORE_NUM_PARAMS 4
#define SONORE_UI_WIDTH 640
#define SONORE_UI_HEIGHT 400

#include <atomic>
#include <string>
#include <vector>

#include <sonore/dsp.h>
#include <sonore/files.h>
#include <sonore/fft.h>
#include <sonore/impulse.h>
#include <sonore/state_bag.h>
#include <sonore/waveform.h>

#include "../feeds.h"

// 512-sample partitions, 192 of them: half a second of impulse at 192 kHz, and
// two seconds at 48. There were 48 of them, which was half a second at 48 kHz
// only: at 96 the end of the room was missing, and at 192 most of it was. Those
// not in use cost memory and no work. The partition size is the latency, so it
// is the other half of the same trade.
using RoomConvolver = sonore::Convolver<512, 192>;

struct SonoreDsp {
  example::Feeds feeds; // what the panel shows
  /** The two convolvers, as ONE object the audio thread can be handed whole.
   *
   *  A state load is [main-thread] and may come while process() runs -- CLAP
   *  and VST3 both allow it, and a host loading a preset does it. Loading an
   *  impulse rewrites a convolver's spectra and resets its history, so doing
   *  that to the pair process() is reading was a race: a torn impulse, a
   *  burst of garbage on somebody else's machine. So a new impulse is loaded
   *  into a Room of its own on the main thread and PUBLISHED; process() adopts
   *  it at the top of a block and hands the old one back to be freed. The
   *  sampler example's bank handover, for the same reason. */
  struct Room {
    RoomConvolver left, right;
    Room* next = nullptr; // link in the retired stack
  };
  Room* room = nullptr;                // process()'s, between prepares
  std::atomic<Room*> pending{nullptr}; // main -> audio, at most one waiting
  std::atomic<Room*> retired{nullptr}; // audio -> main, a stack, freed on the next load
  /** The response being loaded, between a build or a file read and the Room
   *  it goes into: loadInto() lets the samples go once the convolvers hold
   *  them as spectra, and keeps only the length. Held after that, they were
   *  the instance's third-largest buffer and read by nothing -- 0.45 s of
   *  stereo at the session's rate, 691 KB at 192 kHz. */
  sonore::ImpulseResponse impulse;
  size_t impulseLength = 0; // of the response the room was last loaded with
  sonore::WaveformPeaks peaks;
  // Compensated, because the convolver answers a block late: see the comment
  // on CompensatedDryWetMixer for what mixing a late wet against an undelayed
  // dry actually sounds like. The pre-delay is deliberately NOT compensated:
  // it is the creative offset, not the technical one.
  sonore::CompensatedDryWetMixer<2, 1024> mixer;
  sonore::Smooth outSm;
  // Pre-delay and send glide too: the read point jumping to a new delay was a
  // click at every automation step, and the send a zipper.
  sonore::Smooth preDelaySm, sendSm;
  bool snapControls = true; // the first block after a (re)start lands on them
  // 48000 samples covers the 200 ms control even at 192 kHz, and the line is
  // a fixed-size member: sizing it for a rate no one runs would cost every
  // instance the memory whether or not the control is ever moved.
  sonore::DelayLine<48000> preDelayL, preDelayR;
  std::string impulsePath; // empty means the built-in room
  // A file the session asked for that this machine does not have. The room
  // plays instead, and the name is saved again: it was forgotten, and a
  // session opened once on a laptop without the file had lost it for good
  // when it went back to the studio.
  std::string missingPath;

  double hostRate = 48000.0;

  /** Built at CONSTRUCTION, not at prepare(): a host may save state before it
   *  ever prepares, and state that depends on when it was asked for is state a
   *  host cannot trust. The sampler example learned this from clap-validator. */
  SonoreDsp() {
    room = new Room();
    buildDemoImpulse(48000.0);
    loadInto(*room);
  }
  ~SonoreDsp() {
    delete room;
    delete pending.exchange(nullptr);
    collectRetired();
  }
  SonoreDsp(const SonoreDsp&) = delete;
  SonoreDsp& operator=(const SonoreDsp&) = delete;

  void prepare(const sonore::ProcessSpec& spec) {
    // Never concurrent with process(), so whatever is in flight is settled
    // here directly.
    if (Room* next = pending.exchange(nullptr)) {
      delete room;
      room = next;
    }
    collectRetired();
    // An impulse recorded at one rate and played at another is TRANSPOSED, so
    // the response is rebuilt whenever the session rate changes.
    if (spec.sampleRate != hostRate || impulseLength == 0) {
      hostRate = spec.sampleRate;
      if (impulsePath.empty()) {
        buildDemoImpulse(hostRate);
      } else if (!impulse.loadFromFile(impulsePath.c_str(), hostRate)) {
        missingPath = impulsePath; // gone since it was loaded
        buildDemoImpulse(hostRate);
      }
      loadInto(*room);
    }
    room->left.reset();
    room->right.reset();
    preDelayL.reset();
    preDelayR.reset();
    outSm.setup((float) spec.sampleRate, 12.0f);
    preDelaySm.setup((float) spec.sampleRate, 60.0f);
    sendSm.setup((float) spec.sampleRate, 20.0f);
    feeds.prepare(spec.sampleRate);
    snapControls = true;
    mixer.setSampleRate((float) spec.sampleRate);
    mixer.setWetLatency((int) RoomConvolver::latency());
  }

  /** A host's "start over", on the audio thread: forget what is ringing and
   *  keep the room. Without this the wrappers call prepare() there, which
   *  settles a pending room -- a delete -- and may rebuild the impulse. */
  void reset() {
    room->left.reset();
    room->right.reset();
    preDelayL.reset();
    preDelayR.reset();
    mixer.reset();
    snapControls = true;
  }

  /** A synthetic room: an early reflection pattern over an exponentially
   *  decaying noise tail. Not a recording of anywhere, but a real impulse
   *  response: it has a direct hit, discrete early reflections and a diffuse
   *  tail, which is what makes the latency and tail numbers meaningful.
   *
   *  Made at one rate and converted to the session's, like a file. Made at the
   *  session's, it was another room at each: noise is as wide as the rate lets
   *  it be, and at 192 kHz most of this was above what anybody hears. */
  void buildDemoImpulse(double sessionRate) {
    const double rate = 48000.0;
    const size_t length = (size_t) (rate * 0.45);
    std::vector<float> ir(length * 2, 0.0f); // stereo, interleaved
    uint32_t seed = 0x9E3779B9;
    auto noise = [&seed]() {
      seed = seed * 1664525u + 1013904223u;
      return (float) ((int32_t) (seed >> 8) % 20001 - 10000) / 10000.0f;
    };

    for (size_t i = 0; i < length; ++i) {
      const double t = (double) i / rate;
      const float decay = (float) std::exp(-6.5 * t);
      // The tail is decorrelated between channels: identical noise on both
      // sides is a reverb that collapses to the centre.
      ir[i * 2] = noise() * decay * 0.35f;
      ir[i * 2 + 1] = noise() * decay * 0.35f;
    }
    ir[0] = ir[1] = 1.0f; // the direct hit
    // Early reflections, at times that are not multiples of each other, so
    // they do not stack into a ringing comb.
    const double taps[] = {0.011, 0.017, 0.023, 0.031, 0.043, 0.057};
    float level = 0.6f;
    for (double tap : taps) {
      const size_t at = (size_t) (tap * rate);
      if (at < length) {
        ir[at * 2] += level;
        ir[at * 2 + 1] += level * 0.8f;
      }
      level *= 0.72f;
    }

    impulse.loadFromSamples(ir.data(), length, 2, rate, sessionRate,
                            sonore::ImpulseNormalise::Energy);
    impulsePath.clear();
  }

  void loadInto(Room& target) {
    if (impulse.length() == 0) return;
    target.left.loadImpulse(impulse.channel(0), impulse.length());
    target.right.loadImpulse(impulse.channel(impulse.numChannels() > 1 ? 1 : 0),
                             impulse.length());
    peaks.build(impulse.channel(0), impulse.length(), 1, 256);
    impulseLength = impulse.length();
    impulse = sonore::ImpulseResponse();
  }

  /** [main-thread] Load the current impulse into a fresh Room and hand it to
   *  the audio thread, which never has to free anything itself. */
  void publishImpulse() {
    collectRetired();
    Room* next = new Room();
    loadInto(*next);
    // One still waiting was never seen by the audio thread -- the exchange is
    // the proof -- so it is this thread's to free.
    delete pending.exchange(next, std::memory_order_acq_rel);
  }

  /** [main-thread] Free what the audio thread has finished with. A stack,
   *  because it may retire two between two loads: a Room waiting while this
   *  ran, and the one published a moment later. With a slot for one, the
   *  first of them was lost, three megabytes at a time. */
  void collectRetired() {
    for (Room* r = retired.exchange(nullptr, std::memory_order_acquire); r;) {
      Room* next = r->next;
      delete r;
      r = next;
    }
  }

  /** What the host must compensate for. One block, because that is what a
   *  partitioned convolver costs, whatever the impulse is. */
  int latencySamples() const { return (int) RoomConvolver::latency(); }

  /** How long the reverb keeps sounding after its input stops.
   *
   *  This started as `impulse.length() + latency()`, which reads right and is
   *  wrong twice. The host test measured 22682 samples against that
   *  declaration of 22112, and both halves of the 570-sample gap matter:
   *
   *  TWO blocks of latency, not one. A partitioned convolver buffers a whole
   *  block of input before it transforms anything, AND answers a block late.
   *  The last input sample's contribution therefore finishes two blocks after
   *  the impulse's own length, not one.
   *
   *  Plus the PRE-DELAY, which sits ahead of the convolution and so pushes the
   *  whole response later. It is a parameter, so the honest number is its
   *  MAXIMUM rather than its current value: reporting what it happens to be
   *  right now understates the tail the instant the user turns the control up,
   *  and a host believes the declaration. Overstating costs a fraction of a
   *  second of extra render; understating is a reverb that is clipped on
   *  export and fine while monitoring, which is the worst way for a user to
   *  find a bug. */
  int tailSamples() const {
    const size_t maxPreDelay = (size_t) (0.200 * hostRate); // the control's top end
    // What the convolver plays, which is less than the impulse when the
    // impulse is longer than it holds (past two seconds at 48 kHz).
    const size_t played = impulseLength < RoomConvolver::maxImpulseLength()
                              ? impulseLength
                              : RoomConvolver::maxImpulseLength();
    return (int) (maxPreDelay + played + 2 * RoomConvolver::latency());
  }

  void saveState(sonore::StateBag& bag) const {
    bag.setFile("impulsePath", impulsePath.empty() ? missingPath : impulsePath);
    if (impulsePath.empty() && !missingPath.empty()) bag.setBool("impulseMissing", true); // for a page
  }

  void loadState(const sonore::StateBag& bag) {
    const std::string path = bag.getString("impulsePath", "");
    if (!path.empty() && path == impulsePath) return; // nothing changed; do not rebuild
    if (path.empty() && impulsePath.empty()) { // the room already
      missingPath.clear();
      return;
    }
    missingPath.clear();
    // Where it was, or where it is now: the project may be another machine's.
    const std::string found = sonore::findMovedFile(path, {sonore::homeDirectory()});
    if (!found.empty() && found == impulsePath) return;
    if (!found.empty() && impulse.loadFromFile(found.c_str(), hostRate)) {
      impulsePath = found;
      publishImpulse();
      return;
    }
    // It is nowhere here. The built-in room means the plugin still
    // reverberates, which beats a bypass the user cannot diagnose. Where it
    // plays already it is left alone: a host restores the state at every undo,
    // and a new room cut the tail of the old one each time.
    missingPath = path;
    if (impulsePath.empty()) return;
    buildDemoImpulse(hostRate);
    publishImpulse();
  }

  void process(sonore::AudioBlock<float>& io, const float* p) {
    // A new impulse, if the main thread published one. Adopted whole at a
    // block boundary; the old Room goes back to be freed there, not here.
    if (Room* next = pending.exchange(nullptr, std::memory_order_acq_rel)) {
      Room* old = room;
      room = next;
      // A CAS, because the main thread may take the whole stack meanwhile.
      old->next = retired.load(std::memory_order_relaxed);
      while (!retired.compare_exchange_weak(old->next, old, std::memory_order_release,
                                            std::memory_order_relaxed)) {
      }
    }
    RoomConvolver& left = room->left;
    RoomConvolver& right = room->right;
    const size_t n = io.getNumSamples();
    float* L = io.getChannelPointer(0);
    float* R = io.getNumChannels() > 1 ? io.getChannelPointer(1) : L;

    const float preDelayTarget = 1.0f + (float) (p[0] * 0.001 * hostRate); // milliseconds to samples
    // Once per block: the control is constant across it, and the smoother
    // does the ramp, so the dB-to-gain power need not run per sample.
    const float outTarget = sonore::dbToGain(p[3]);
    if (snapControls) {
      outSm.snap(outTarget);
      preDelaySm.snap(preDelayTarget);
      sendSm.snap(p[2]);
      snapControls = false;
    }
    mixer.setMix(p[1] * 0.01f);

    for (size_t i = 0; i < n; ++i) {
      const float dryL = L[i], dryR = R[i];

      // Pre-delay ahead of the convolution: delaying the WET path is what
      // separates a room from a slap, and delaying the whole thing instead
      // would just push the dry signal late too.
      preDelayL.write(dryL);
      preDelayR.write(dryR);
      const float preDelaySamples = preDelaySm.next(preDelayTarget);
      const float sendL = preDelayL.readCubic(preDelaySamples);
      const float sendR = preDelayR.readCubic(preDelaySamples);

      const float wetL = left.process(sendL);
      const float wetR = right.process(sendR);

      const float gain = outSm.next(outTarget);
      const float send = sendSm.next(p[2]);
      L[i] = mixer.process(0, dryL, wetL * send) * gain;
      R[i] = mixer.process(1, dryR, wetR * send) * gain;
    }
    feeds.push(io);
  }

  // The panel: defined below, once the descriptor exists.
  std::unique_ptr<sonore::gfx::AudioProcessorEditor> createEditor(const sonore::gfx::EditorHost& host);
};

// A test may want the DSP WITHOUT the wrappers -- tests/reverb_stress_test.cpp
// drives this struct from two threads to prove the impulse handover -- and it
// says so with this macro. A real build never defines it.
#if !defined(SONORE_EXAMPLE_DSP_ONLY)

#include <sonore/plugin.h>

#include "../panel.h"

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"predelay", "Pre-delay", "ms", 0.0f, 200.0f, 12.0f, 0, "Space"},
    {"mix", "Mix", "%", 0.0f, 100.0f, 30.0f, 0, "Space"},
    {"send", "Send", "", 0.0f, 4.0f, 1.0f, 0, "Space"},
    {"output", "Output", "dB", -24.0f, 12.0f, 0.0f, 0, "Output"},
};

static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.example.reverb",
    "Sonore Reverb",
    "Sonorie",
    "1.0.0",
    "Convolution reverb: a real impulse response, with honest latency and tail.",
    "https://sonorie.com",
    false, // effect
    kParamTable,
    SONORE_NUM_PARAMS,
    nullptr,
    0,
    "reverb",
};

inline std::unique_ptr<sonore::gfx::AudioProcessorEditor> SonoreDsp::createEditor(
    const sonore::gfx::EditorHost& host) {
  return std::unique_ptr<sonore::gfx::AudioProcessorEditor>(new example::Panel(kDesc, host, &feeds));
}

#include <sonore/formats.h> // CLAP, and every format this target is built as

#endif // !SONORE_EXAMPLE_DSP_ONLY
