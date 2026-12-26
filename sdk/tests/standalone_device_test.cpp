// SPDX-License-Identifier: Apache-2.0
// The standalone on a machine whose sound card comes and goes.
//
// Run with LD_LIBRARY_PATH at the stand-ins in linux_audio_fakes.cpp, which is
// what CTest does: a real card cannot be unplugged by a test.
#define SONORE_BUILD_STANDALONE 1
#define SONORE_STANDALONE_NO_MAIN 1
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

static std::atomic<int> g_blocks{0};

/** What came in, as much later as it says. */
struct SonoreDsp {
  static constexpr size_t kAhead = 480;
  std::vector<float> held[2];
  size_t at = 0;
  void prepare(const sonore::ProcessSpec&) {
    for (auto& h : held) h.assign(kAhead, 0.0f);
    at = 0;
  }
  int latencySamples() const { return (int) kAhead; }
  void process(sonore::ProcessContext& ctx, const float*) {
    for (size_t i = 0; i < ctx.main.getNumSamples(); ++i, at = (at + 1) % kAhead)
      for (size_t c = 0; c < ctx.main.getNumChannels() && c < 2; ++c)
        std::swap(ctx.main.getChannelPointer(c)[i], held[c][at]);
    ++g_blocks;
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.device", "Device", "Sonorie", "1.0.0", "Counts its blocks.",
    "https://sonorie.com", false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr,
    nullptr, 2, 2,
};

#include <sonore/clap_wrapper.h>
#include <sonore/standalone.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static bool plays() {
  const int from = g_blocks;
  for (int i = 0; i < 1000 && g_blocks < from + 10; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  return g_blocks >= from + 10;
}

int main() {
  using namespace sonore::standalone;
  std::printf("-- the standalone and its sound card --\n");
  // The devices somebody chose here last time are not this test's business.
  char home[] = "/tmp/sonore_device_XXXXXX";
  if (!mkdtemp(home)) return 1;
  setenv("XDG_CONFIG_HOME", home, 1);
  setenv("HOME", home, 1);

  void* jack = dlopen("libjack.so.0", RTLD_LAZY);
  void* alsa = dlopen("libasound.so.2", RTLD_LAZY);
  const auto noServer = jack ? (void (*)(int)) dlsym(jack, "fake_jack_absent") : nullptr;
  const auto unplug = alsa ? (void (*)(int)) dlsym(alsa, "fake_alsa_unplug") : nullptr;
  if (!noServer || !unplug) {
    std::printf("  FAIL the stand-ins were not the libraries that loaded\n");
    return 1;
  }
  noServer(1);
  unplug(1);

  App app;
  PlatformAudio audio;
  check(!startLiveAudio(app, audio, -1), "with nothing plugged in, nothing plays");
  DeviceHub hub{app, audio};
  hub.begin(/*asked=*/false, /*input=*/0);
  int found = 0;
  for (int poll = 0; poll < 200; ++poll) found += hub.serviceNoOutput();
  check(found == 0 && !hub.open, "nor however long it looks");

  unplug(0);
  int polls = 0;
  while (polls < 200 && !hub.serviceNoOutput()) ++polls;
  check(hub.open && polls <= 10 && plays(), "the headphones go in, and it plays through them");
  check(!hub.name.empty() && hub.sampleRate() > 0.0, "and says through what");
  check(app.inputOpen && hub.inputIndex == 0, "with the input it was started with");
  check(!hub.serviceNoOutput(), "and is content");

  unplug(1);
  for (int i = 0; i < 1000 && hub.open; ++i) {
    hub.serviceDeviceLost();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  check(!hub.open && !hub.serviceNoOutput(), "the last output pulled out leaves silence");
  unplug(0);
  for (polls = 0; polls < 200 && !hub.serviceNoOutput(); ++polls) {
  }
  check(hub.open && polls <= 10 && plays(), "and plays again when it is back");

  unplug(1);
  check(!hub.select("system", 0, std::string()), "a device somebody picks may refuse");
  unplug(0);
  for (found = 0, polls = 0; polls < 200; ++polls) found += hub.serviceNoOutput();
  check(found == 0 && !hub.open, "and nothing else is played through in its place");

  // The keyboard goes in after the program has started, and out again.
  {
    const std::string file = std::string(home) + "/clients";
    sonore::alsaseqdetail::clientsFile() = file;
    const auto connected = (const char* (*) ()) dlsym(alsa, "fake_seq_connected");
    const auto feed = (void (*)(int, int, const uint8_t*, int)) dlsym(alsa, "fake_seq_feed");
    const auto plug = [&](const char* clients) {
      if (std::FILE* f = std::fopen(file.c_str(), "w")) {
        std::fputs(clients, f);
        std::fclose(f);
      }
    };
    startMidi(app);
    check(app.midiOpen && connected && !*connected() && !followMidi(app), "with no keyboard, it waits for one");
    plug("Client  20 : \"Keys\" [Kernel Legacy]\n  Port   0 : \"Keys MIDI 1\" (RWeX) [In/Out]\n");
    check(followMidi(app) && app.midiOpen && std::string(connected()) == "20:0 ", "plugged in, it plays");
    const uint8_t note[] = {0x90, 60, 100};
    if (feed) feed(20, 0, note, 3);
    plug("");
    check(followMidi(app) && app.midiOpen && !*connected() && app.midiReleaseAll.load(),
          "pulled out, what it held is released, and the next one is waited for");
    stopMidi(app);
  }

  hub.stopAll();
  if (!app.inputOpen) startLiveInput(app, 0, 48000.0);
  const std::string take = std::string(home) + "/take.wav";
  const uint64_t frames = captureLive(app, 0.25, take.c_str());
  sonore::WavData heard;
  const bool read = sonore::readWav(take.c_str(), &heard);
  float quietest = 1.0f;
  if (read)
    for (size_t i = 0; i < heard.samples.size(); ++i) quietest = std::min(quietest, std::fabs(heard.samples[i]));
  check(frames == 12000 && read && heard.samples.size() == 24000, "a recording is as long as was asked");
  check(quietest > 0.2f, "and is the performance from end to end, not the plugin's wait before it");
  app.inputOpen = false;
  app.audioInput.stop();
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
