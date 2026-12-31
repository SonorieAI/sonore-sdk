// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the Mac's own audio output, opened and run. It plays silence:
// what is measured is that the device asks, for as much as it should and no
// longer than it is meant to. Nothing here can say that it is heard.
//
//   core_audio_test
#include <sonore/dsp.h>
#include <sonore/audio_coreaudio.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

int main() {
  std::printf("── CoreAudio ──\n");
  using Output = sonore::standalone::CoreAudioOutput;
  const auto devices = Output::listDevices();
  if (devices.empty()) {
    std::printf("  no output device here; nothing to open\n");
    return 0;
  }
  bool named = true;
  for (const auto& name : devices) named = named && !name.empty();
  check(named, "every device has a name");
  check(devices.size() > 1 && devices[0] == "System default", "after the default, which is first");
  if (devices.size() > 1) {
    Output second;
    second.setDeviceIndex(1);
    check(second.open([](float* out, uint32_t n, uint32_t c) { std::memset(out, 0, (size_t) n * c * sizeof(float)); }) &&
              second.deviceName() == devices[1],
          "and the number a name is listed at is the number that opens it");
  }

  std::atomic<long> frames{0}, calls{0}, wrong{0};
  Output out;
  const auto silence = [&](float* interleaved, uint32_t n, uint32_t channels) {
    if (channels != out.channels() || n == 0) ++wrong;
    std::memset(interleaved, 0, (size_t) n * channels * sizeof(float));
    frames += n;
    ++calls;
  };
  const auto wait = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
  for (int round = 0; round < 3; ++round) {
    if (!out.open(silence)) {
      std::printf("  ---- %s ----\n", out.error().c_str());
      check(false, "the default device opens");
      break;
    }
    check(!out.deviceName().empty() && out.sampleRate() >= 8000.0 && !out.takeDeviceLost(),
          round ? "and again" : "the default device opens, with a name and a rate");
    const long before = calls;
    wait(50);
    check(calls == before, "nothing is asked for until it is run");
    check(out.run(), "it runs");
    for (int i = 0; i < 100 && calls == before; ++i) wait(20); // a device takes a while to wake
    const long from = frames;
    const auto start = std::chrono::steady_clock::now();
    wait(1000);
    const long got = frames - from;
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("  ---- %ld frames in %.2f s, at %.0f Hz ----\n", got, seconds, out.sampleRate());
    check((double) got > 0.8 * seconds * out.sampleRate() &&
              (double) got < 1.2 * seconds * out.sampleRate(),
          "it is asked for a second's sound in a second");
    out.stop();
    const long after = calls;
    wait(100);
    check(calls == after, "and for no more once it has stopped");
  }
  check(wrong == 0, "always as many channels as it said");

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE COREAUDIO TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
