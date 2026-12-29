// SPDX-License-Identifier: Apache-2.0
// The standalone on "System default", and the system's default moved to another
// device while it plays, as it is when headphones go in.
//
// A test must not move anybody's default. So the program plays silence through
// the real one, and is then told that what it opened was another's: from there
// on everything is what a moved default does. Nothing to do on a machine with no
// sound output.
#define SONORE_STANDALONE_NO_MAIN 1
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

static std::atomic<int> g_blocks{0};

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& block, const float*) {
    block.clear();
    ++g_blocks;
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.default-output";
  d.name = "Default Output";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/standalone.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

namespace sonore {
namespace standalone {
struct DefaultOutputTest {
  static void wasAnother(PlatformAudio& audio) {
#if defined(_WIN32)
    audio.defaultId_ = L"{another}";
#else
    audio.device_ ^= 0x40000000u;
#endif
  }
#if defined(__APPLE__)
  static AudioDeviceID device(const PlatformAudio& audio) { return audio.device_; }
  static void isAgain(PlatformAudio& audio, AudioDeviceID id) { audio.device_ = id; }
#endif
};
} // namespace standalone
} // namespace sonore

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static bool plays() {
  const int from = g_blocks;
  for (int i = 0; i < 2000 && g_blocks < from + 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  return g_blocks >= from + 5;
}

int main() {
  using namespace sonore::standalone;
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("-- the default output moves --\n");
  std::unique_ptr<App> app(new App);
  PlatformAudio audio;
  if (!startAudio(*app, audio, -1, /*remember=*/false)) {
    std::printf("  ---- no sound output here (%s): not exercised ----\n", audio.error().c_str());
    return 0;
  }
#if defined(_WIN32)
  sonore::asio::AsioOutput asio;
  DeviceHub hub{*app, audio, asio};
#else
  DeviceHub hub{*app, audio};
#endif
  hub.index = app->outputDevice;
  hub.name = audio.deviceName();
  hub.open = true;
  hub.learnNames();
  check(plays() && !audio.defaultMoved() && !hub.followDefaultOutput(), "where the default is, it stays");

#if defined(__APPLE__)
  const AudioDeviceID real = DefaultOutputTest::device(audio);
#endif
  DefaultOutputTest::wasAnother(audio);
  check(audio.defaultMoved(), "the default is another device: it is seen");
#if defined(__APPLE__)
  // stop() takes its listener off the device it put it on.
  const bool moved = audio.defaultMoved();
  DefaultOutputTest::isAgain(audio, real);
  if (moved) hub.reopenOutput();
#else
  const bool moved = hub.followDefaultOutput();
#endif
  check(moved && hub.open && plays(), "...and the sound goes there");
  check(hub.index <= 0 && !hub.wantsOutput && !audio.defaultMoved() && !hub.followDefaultOutput(),
        "...once, and it is still the default that is chosen");

  // A device somebody chose is where it plays, whatever the default does.
  hub.stopAll();
  const int chosen = (int) PlatformAudio::listDevices().size() - 1;
  if (startAudio(*app, audio, chosen, /*remember=*/false)) {
    hub.index = chosen;
    hub.open = true;
#if defined(__APPLE__)
    const AudioDeviceID its = DefaultOutputTest::device(audio);
    DefaultOutputTest::wasAnother(audio);
    const bool follows = audio.defaultMoved();
    DefaultOutputTest::isAgain(audio, its);
    check(!follows, "a device that was chosen is not left for the default");
#else
    check(!audio.defaultMoved() && !hub.followDefaultOutput(), "a device that was chosen is not left for the default");
#endif
  }
  hub.stopAll();
  check(!audio.defaultMoved(), "and nothing open has nowhere to go");

  // --play for a minute, and Ctrl+C: the end comes at once, and it is the
  // program's own, which is when --midi-out-file is written.
  {
    Options opt;
    opt.playOnly = true;
    opt.seconds = 60.0;
    std::thread terminal([] {
      plays();
#if defined(_WIN32)
      consoleAsksToEnd(CTRL_C_EVENT); // as Windows calls it, on a thread that is not the program's
#else
      kill(getpid(), SIGINT);
#endif
    });
    const auto start = std::chrono::steady_clock::now();
    const int result = runInteractive(*app, opt);
    terminal.join();
    check(result == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(30),
          "asked to end while it plays, it ends by itself");
#if defined(_WIN32)
    check(!consoleAsksToEnd(CTRL_C_EVENT), "asked again, it is ended by Windows");
#endif
  }
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
