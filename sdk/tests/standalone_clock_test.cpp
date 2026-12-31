// SPDX-License-Identifier: Apache-2.0
// What the standalone tells a plugin about musical time.
//
// It told every plugin nothing, even while playing it a MIDI file whose tempo
// it had just used to place the notes. A synced delay ran at 120 whatever the
// song was. No example asks for the transport, so no example could show it;
// this plugin does nothing but write down what it was told.
//
// The offline half only: no device is opened and no window.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <new>
#include <thread>
#include <vector>

static std::vector<sonore::TransportInfo> g_heard;
static bool g_anyoneListening = false;
static size_t g_heardAtPrepare = 0;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) { g_heardAtPrepare = g_heard.size(); }
  int tailSamples() const { return 0; } // so a render runs a block to ask for it
  void setTransport(const sonore::TransportInfo& t) { g_heard.push_back(t); }
  void process(sonore::ProcessContext& ctx, const float*) {
    ctx.main.clear();
    g_anyoneListening = g_anyoneListening || ctx.sidechainActive || ctx.isAuxActive(0);
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::AuxBusInfo kAuxOutputs[] = {{"Copy", 2}};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.clock", "Clock", "Sonorie", "1.0.0",
    "Writes down where the song is.", "https://sonorie.com",
    true, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr, nullptr,
    2, 2, kAuxOutputs, 1,
};

#include <sonore/clap_wrapper.h>
// The program's own main() is one of the things under test.
#define main standaloneMain
#include <sonore/standalone.h>
#undef main

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

/** The last block that began at or before `seconds`. */
static sonore::TransportInfo heardAt(double seconds) {
  const size_t block = (size_t) (seconds * 48000.0 / 128.0);
  return block < g_heard.size() ? g_heard[block] : sonore::TransportInfo{};
}

/** A sequencer clocking a device whose buffer is played in slices, as the
 *  standalone does, for `seconds`: the tempo read over the last of them. */
struct Clocked {
  double low = 1e9, high = 0.0, beats = 0.0;
};
static Clocked clockedBy(double bpm, double rate, int buffer, double unevenness, double underrunAt = -1.0) {
  static sonore::midiin::MessageQueue queue;
  queue.~MessageQueue();
  new (&queue) sonore::midiin::MessageQueue;
  static sonore::MidiBuffer midi;
  sonore::MidiClock clock;
  clock.prepare(rate);
  const double step = 60.0 / bpm / 24.0, seconds = 12.0, epoch = 5000.0;
  double next = 0.0137, late = 0.0;
  uint32_t random = 1;
  Clocked heard;
  queue.push(0xFA, 0, 0, epoch + next - 0.001);
  for (int64_t done = 0; (double) done / rate < seconds;) {
    // The device calls when its buffer is wanted, or somewhat after.
    random = (random * 1103515245u + 12345u) & 0x7fffffffu;
    double now = (double) done / rate + unevenness * (double) (random % 1000) / 1000.0;
    if (underrunAt > 0.0 && now > underrunAt) {
      late = 0.06;
      underrunAt = -1.0;
    }
    now += late;
    for (; next <= now; next += step) queue.push(0xF8, 0, 0, epoch + next);
    for (int left = buffer; left > 0;) {
      const int n = left < 256 ? left : 256;
      midi.clear();
      queue.drain(midi, n, rate, epoch + now);
      clock.process(midi, (uint32_t) n);
      left -= n;
      done += n;
    }
    if ((double) done / rate > seconds - 4.0) {
      heard.low = std::fmin(heard.low, clock.bpm());
      heard.high = std::fmax(heard.high, clock.bpm());
    }
  }
  heard.beats = clock.ppqPosition();
  return heard;
}

static void aSequencerAtTheInput() {
  using namespace sonore;
  std::printf("── a sequencer at the MIDI input ──\n");
  char line[200];
  for (const double rate : {44100.0, 48000.0})
    for (const int buffer : {64, 480, 512, 1024, 2048}) {
      double worst = 0.0, beats = 0.0;
      for (const double bpm : {70.0, 90.0, 120.0, 140.0, 174.0}) {
        const Clocked c = clockedBy(bpm, rate, buffer, 0.0);
        worst = std::fmax(worst, std::fmax(std::fabs(c.low - bpm), std::fabs(c.high - bpm)));
        beats = std::fmax(beats, std::fabs(c.beats - 12.0 * bpm / 60.0) * 60.0 / bpm);
      }
      std::snprintf(line, sizeof(line), "%d frames at %.0f: the tempo is right to %.2f BPM, the position to %.0f ms", buffer,
                    rate, worst, beats * 1000.0);
      check(worst < 0.3 && beats < 0.03 + 1.1 * buffer / rate, line);
    }
  const Clocked uneven = clockedBy(120.0, 48000.0, 512, 0.004);
  std::snprintf(line, sizeof(line), "called up to 4 ms late, it is %.1f to %.1f", uneven.low, uneven.high);
  check(uneven.low > 118.0 && uneven.high < 122.0, line);
  const Clocked stopped = clockedBy(120.0, 48000.0, 512, 0.0, 5.0);
  std::snprintf(line, sizeof(line), "and 3 seconds after a dropout %.1f to %.1f", stopped.low, stopped.high);
  check(stopped.low > 119.5 && stopped.high < 120.5, line);

  // Who sends no clock is heard at once, and who does keeps its order.
  static midiin::MessageQueue queue;
  static MidiBuffer midi;
  const auto block = [&](double now) {
    midi.clear();
    queue.drain(midi, 512, 48000.0, now);
  };
  const double t = 100.0, period = 512.0 / 48000.0;
  for (int i = 0; i < 100; ++i) block(t + i * period);
  queue.push(0x90, 60, 100, t + 99.7 * period);
  block(t + 100 * period);
  check(midi.end() - midi.begin() == 1 && midi.begin()->samplePosition == 0, "a keyboard's note is at the start of the next block");
  queue.push(0x90, 61, 100, t + 100.2 * period);
  queue.push(0xF8, 0, 0, t + 100.5 * period);
  queue.push(0x90, 62, 100, t + 100.75 * period);
  block(t + 101 * period);
  int at[3] = {-1, -1, -1}, n = 0;
  for (const auto& e : midi)
    if (n < 3) at[n++] = e.samplePosition;
  check(n == 3 && at[0] == 0 && at[1] == 256 && at[2] == 384, "a sequencer's are where they came, in the order they came");
  queue.push(0x90, 63, 100, t + 102.5 * period); // stamped after this block's time
  block(t + 102 * period);
  const bool waits = midi.isEmpty();
  block(t + 103 * period);
  check(waits && midi.end() - midi.begin() == 1 && midi.begin()->samplePosition == 256, "what belongs to the next block waits for it");
  for (int i = 104; i < 400; ++i) block(t + i * period);
  queue.push(0x90, 64, 100, t + 399.5 * period);
  block(t + 400 * period);
  check(midi.end() - midi.begin() == 1 && midi.begin()->samplePosition == 0, "a sequencer gone for two seconds is a keyboard again");
}

/** The whole of it: a plugin in the standalone, in real time. */
static bool pluginHearsTheSequencer(char* line, size_t size) {
  using namespace sonore;
  std::unique_ptr<standalone::App> app(new standalone::App);
  standalone::prepare(*app, 48000.0, 256);
  app->midiOpen = true;
  static float out[2048];
  const double start = midiin::MessageQueue::now(), step = 60.0 / 90.0 / 24.0;
  int sent = 0;
  g_heard.clear();
  for (int buffer = 0; buffer < 80; ++buffer) { // 1024 frames each: 1.7 s
    const double due = start + buffer * 1024.0 / 48000.0;
    while (midiin::MessageQueue::now() < due) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (buffer == 10) app->midiQueue.push(0xFA, 0, 0, start + sent * step - 0.001);
    for (; start + sent * step < due; ++sent) app->midiQueue.push(0xF8, 0, 0, start + sent * step);
    standalone::renderInterleaved(*app, out, 1024, 2);
  }
  const TransportInfo t = g_heard.back();
  // Then it is switched off without a word.
  for (int buffer = 0; buffer < 30; ++buffer) standalone::renderInterleaved(*app, out, 1024, 2);
  const TransportInfo gone = g_heard.back();
  // And the input is closed.
  standalone::stopMidi(*app);
  standalone::renderInterleaved(*app, out, 1024, 2);
  const TransportInfo closed = g_heard.back();
  std::snprintf(line, size, "a plugin is told %.1f of 90 BPM and beat %.2f of 2.2 in bar %d; then that it stopped; then nothing",
                t.tempo, t.positionBeats, (int) t.barNumber);
  return t.hasTempo && std::fabs(t.tempo - 90.0) < 2.0 && t.isPlaying && t.hasBeats &&
         std::fabs(t.positionBeats - 2.2) < 0.15 && t.barNumber == 0 && gone.hasTempo && !gone.isPlaying &&
         !closed.hasTempo;
}

int main() {
  using namespace sonore;
  using standalone::App;
  aSequencerAtTheInput();
  {
    // In real time, so a machine that stops for a quarter second gets another go.
    char line[200] = "";
    bool heard = false;
    for (int go = 0; go < 3 && !heard; ++go) heard = pluginHearsTheSequencer(line, sizeof(line));
    check(heard, line);
  }
  std::printf("── what the standalone says about the song ──\n");

  {
    std::unique_ptr<App> app(new App);
    g_heard.clear();
    standalone::renderOffline(*app, 0.1);
    bool still = !g_heard.empty();
    for (const TransportInfo& t : g_heard) still = still && !t.isPlaying && !t.hasTempo;
    check(still, "with no tempo and no file, nothing is playing");
    check(!g_anyoneListening, "and nobody hears an extra output, or plays into a sidechain");
  }

  const char* kSong = "sonore-clock-test.mid";
  {
    MidiFileData file;
    file.tempoChanges = {{0, 90.0}, {480 * 6, 180.0}};
    file.timeSignatures = {{0, 3, 4}, {480 * 6, 6, 8}};
    MidiTrack track;
    track.events.push_back({0, MidiMessage::noteOn(0, 60, 100)});
    track.events.push_back({480 * 12, MidiMessage::noteOff(0, 60)});
    file.tracks.push_back(track);
    MidiFileData back;
    check(writeMidiFile(kSong, file) && readMidiFile(kSong, &back), "a song is written and read");
    std::remove(kSong);

    std::unique_ptr<App> app(new App);
    app->midiIn = MidiSequence::fromMidiFile(back);
    app->midiFileLoaded = true;
    standalone::prepare(*app, 48000.0, 128);
    g_heard.clear();
    standalone::renderOffline(*app, 0.0);
    // The silent block that asks for the tail, before the render itself.
    bool waits = g_heardAtPrepare == 1 && g_heard.size() > 1;
    waits = waits && g_heard[0].hasTempo && std::fabs(g_heard[0].tempo - 90.0) < 1e-3 && !g_heard[0].isPlaying;
    check(waits && g_heard[1].isPlaying, "the song starts with the render, not with the block that asks for the tail");
    g_heard.erase(g_heard.begin()); // heardAt() counts the render's blocks

    // Two bars of three four at 90 take four seconds; 48000 does not divide by
    // 128, so a position is right to the start of its block.
    const TransportInfo slow = heardAt(3.0);
    check(slow.isPlaying && slow.hasTempo && slow.hasBeats && std::fabs(slow.tempo - 90.0) < 1e-3,
          "a MIDI file brings its tempo");
    check(std::fabs(slow.positionBeats - 4.5) < 1e-3 && slow.barNumber == 1 &&
              slow.barStartBeats == 3.0 && slow.timeSigNumerator == 3,
          "...and its bars, in three four");
    const TransportInfo fast = heardAt(4.5);
    check(std::fabs(fast.tempo - 180.0) < 1e-3 && std::fabs(fast.positionBeats - 7.5) < 0.01 &&
              fast.barNumber == 2 && fast.barStartBeats == 6.0 && fast.timeSigDenominator == 8,
          "...and what it changes to on the way");

    // The device was changed for one at twice the rate.
    const double before = g_heard.back().positionBeats;
    standalone::prepare(*app, 96000.0, 128);
    float left[128], right[128];
    standalone::processBlock(*app, left, right, 128);
    // One block on: 128 frames at the old rate, at 180.
    check(std::fabs(g_heard.back().positionBeats - before - 128.0 / 48000.0 * 3.0) < 1e-3,
          "a device at another rate carries on from the same place");
  }

  // Another device is another rate, not another patch.
  {
    std::unique_ptr<App> app(new App);
    standalone::prepare(*app, 48000.0, 256);
    check(app->instance.params[0] == 0.0f, "the knobs start where they should");
    app->instance.params[0] = -12.0f;
    standalone::prepare(*app, 44100.0, 256);
    check(app->instance.params[0] == -12.0f, "and stay where they are for another device");

    // A key was down when the keyboard was closed.
    app->midiOpen = true;
    app->midiQueue.push(0x90, 60, 100);
    standalone::stopMidi(*app);
    float left[256], right[256];
    standalone::processBlock(*app, left, right, 256);
    int on = 0, off = 0;
    for (const auto& entry : app->instance.midi) {
      const MidiMessage& m = entry.message;
      if (m.isNoteOn()) ++on;
      if (m.isController() && m.getChannel() == 1 && m.getControllerNumber() == 123) ++off;
    }
    check(on == 1 && off == 1, "a keyboard that is closed lets go of its notes");
  }

  // Its page. The values of the last run are back before the window opens, and
  // the page was handed the defaults to draw its first frame from.
  {
    std::unique_ptr<App> app(new App);
    app->instance.params[0] = -12.5f;
    const std::string js = standalone::standaloneBridge(app->instance);
    check(js.find(",default:0,") != std::string::npos && js.find(",value:-12.5,") != std::string::npos,
          "a page opens on the values the standalone has, not on its defaults");
    // The rule bridgeScript() has: WebView2 runs a script in frames as well.
    check(standalone::standaloneChromeScript().find("if(window.top!==window)return;") < 20,
          "the device button is put in the page, and not in each of its frames");
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  std::printf(g_failures ? "SONORE STANDALONE CLOCK TEST FAILED\n"
                         : "SONORE STANDALONE CLOCK TEST PASSED\n");
  return g_failures ? 1 : 0;
}
