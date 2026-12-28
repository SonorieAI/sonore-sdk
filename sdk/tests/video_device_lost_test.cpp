// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a video whose output device is unplugged while it plays goes on
// with sound on the next one.
//
// WasapiOutput ends its render thread when the device goes and says so through
// takeDeviceLost(), which its owner has to ask. VideoComponent never did: the
// picture ran on and the soundtrack was silent to the end, with the device
// said to be open and no error.
//
// Nothing is unplugged and nothing is heard here. video.h is compiled against a
// stand-in for WasapiOutput that keeps the same contract -- the thread ends,
// the loss is told once -- and the clip is the one modules_test decodes,
// written by Media Foundation's own encoder.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// The real one under another name, so that the name is free for the stand-in.
#define WasapiOutput SystemWasapiOutput
#include <sonore/audio_wasapi.h>
#undef WasapiOutput

static std::atomic<int> g_opens{0}, g_loudBlocks{0};
static std::atomic<bool> g_unplug{false};
static std::atomic<int> g_refusals{0}; // how many of the next opens find no device

namespace sonore {
namespace standalone {
class WasapiOutput {
public:
  using RenderFn = std::function<void(float*, uint32_t, uint32_t)>;
  ~WasapiOutput() { stop(); }
  double sampleRate() const { return 48000.0; }
  uint32_t channels() const { return 2; }
  const std::string& error() const { return error_; }
  bool takeDeviceLost() { return lost_.exchange(false); }
  bool open(RenderFn render) {
    if (g_refusals > 0) {
      --g_refusals;
      error_ = "no output device";
      return false;
    }
    render_ = std::move(render);
    ++g_opens;
    return true;
  }
  bool run() {
    running_ = true;
    thread_ = std::thread([this] {
      std::vector<float> block(480 * 2);
      while (running_) {
        if (g_unplug.exchange(false)) {
          lost_ = true;
          return;
        }
        render_(block.data(), 480, 2);
        bool loud = false;
        for (const float v : block) loud = loud || v > 0.01f || v < -0.01f;
        if (loud) ++g_loudBlocks;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
    return true;
  }
  void stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
  }

private:
  RenderFn render_;
  std::thread thread_;
  std::atomic<bool> running_{false}, lost_{false};
  std::string error_;
};
} // namespace standalone
} // namespace sonore

#include <sonore/gfx/video.h>

#include "temp_path.h"
#include "video_test_file.h"

static int g_failures = 0;
static void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

int main() {
  using namespace sonore::gfx;
  std::printf("video: the output device goes away\n");
  detail::mf::ComScope com(COINIT_APARTMENTTHREADED);
  detail::mf::Startup startup;
  const std::string file = sonoretest::tempPath("video_device_lost.mp4");
  std::string why;
  if (!startup.ok() || !video_fixture::write(file, why)) {
    std::printf("  SKIPPED: this Windows has no H.264 and AAC encoder to write the clip with %s\n", why.c_str());
    return 0;
  }
  {
    VideoComponent v;
    check(v.load(file), "the clip loads");
    v.setAudioEnabled(true);
    // While it plays, and not after: play() asked again opens a device again.
    const auto whilePlaying = [&](const std::function<bool()>& done) {
      while (!done() && v.isPlaying()) {
        v.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return done();
    };
    // The clip is a second long, so a machine that was busy elsewhere for most
    // of it gets another go.
    bool sounded = false, lost = false, wentOn = false;
    int opened = 0;
    for (int attempt = 0; attempt < 5 && !wentOn; ++attempt) {
      v.setPlayPosition(0.0);
      v.play();
      const int first = g_loudBlocks;
      if (!whilePlaying([&] { return g_loudBlocks > first + 3; })) continue;
      sounded = true;
      const int opensBefore = g_opens;
      g_refusals = 1; // Windows has not named another default yet
      g_unplug = true;
      if (!whilePlaying([] { return !g_unplug.load(); })) continue;
      lost = true;
      const int before = g_loudBlocks;
      wentOn = whilePlaying([&] { return g_loudBlocks > before + 3; });
      opened = g_opens - opensBefore;
    }
    check(sounded, "and plays with sound");
    check(lost, "the device goes away");
    check(wentOn, "and the sound goes on, on another");
    check(opened == 1 && g_refusals == 0, "asked for again when there was none at first, and opened once");
    check(v.stats().audioDeviceOpen && v.stats().audioError.empty(), "which is what the component says");

    // And with nothing else to play on: said, and not asked for ever.
    g_refusals = 1 << 20;
    g_unplug = true;
    const auto from = std::chrono::steady_clock::now();
    while (v.stats().audioError.empty() && std::chrono::steady_clock::now() - from < std::chrono::seconds(20)) {
      if (!v.isPlaying()) {
        v.setPlayPosition(0.0);
        v.play();
      }
      v.update();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(v.stats().audioError == "no output device" && !v.stats().audioDeviceOpen,
          "with no other device the component says that instead");
  }
  sonore::pathio::remove(file.c_str());
  std::printf(g_failures == 0 ? "VIDEO DEVICE LOST TEST PASSED\n" : "VIDEO DEVICE LOST TEST FAILED\n");
  return g_failures == 0 ? 0 : 1;
}
