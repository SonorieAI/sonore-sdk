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

#include <cstdio>
#include <memory>
#include <vector>

static std::vector<sonore::TransportInfo> g_heard;
static bool g_anyoneListening = false;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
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

int main() {
  using namespace sonore;
  using standalone::App;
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

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  std::printf(g_failures ? "SONORE STANDALONE CLOCK TEST FAILED\n"
                         : "SONORE STANDALONE CLOCK TEST PASSED\n");
  return g_failures ? 1 : 0;
}
