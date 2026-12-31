// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: an application hosting a plugin, on the two threads it has.
//
// concurrency_test holds the PLUGIN side to this. Here it is the host's: the
// audio callback calls process() while the main thread turns knobs, asks what
// the plugin's own face did, loads presets and saves. Every one of those meets
// the audio thread somewhere inside HostedPlugin.
//
// Plain, it checks that nothing is lost: where a knob was left is where the
// plugin ends up. Under ThreadSanitizer it checks how; TSan has to
// see the plugins too, so build them with it as well.
//
//   host_threads_test <folder of plugins> [seconds per format]
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <sonore/host.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout);
}

using sonore::host::HostedPlugin;
using sonore::host::ParamEdit;

static bool isAt(const HostedPlugin& plugin, int index, double want) {
  const auto& p = plugin.parameter(index);
  return std::fabs(plugin.parameterValue(index) - want) <= 1e-4 * (p.maxValue - p.minValue);
}

static void block(HostedPlugin& plugin, bool& finite) {
  float l[128], r[128];
  for (int i = 0; i < 128; ++i) l[i] = r[i] = 0.2f * (float) std::sin(i * 0.2);
  float* io[2] = {l, r};
  sonore::AudioBlock<float> audio(io, 2, 128);
  plugin.process(audio);
  for (int i = 0; i < 128; ++i)
    if (!std::isfinite(l[i]) || !std::isfinite(r[i])) finite = false;
}

int main(int argc, char** argv) {
  std::printf("── a hosted plugin, two threads ──\n");
  if (argc < 2) return 2;
  const double seconds = argc > 2 ? std::atof(argv[2]) : 1.0;
  const auto found = sonore::host::scanDirectory(argv[1]);
  int formats = 0;

  for (const char* format : {"CLAP", "VST3", "LV2"}) {
    std::printf("\n-- %s --\n", format);
    const sonore::host::PluginDescription* pick = nullptr;
    for (const auto& d : found)
      if (d.format == format && d.name.find("Saturator") != std::string::npos) pick = &d;
    if (!pick) {
      std::printf("  ---- SKIPPED: none here ----\n");
      continue;
    }
    ++formats;
    auto plugin = sonore::host::loadPlugin(*pick);
    const bool ready = plugin && plugin->prepare(48000.0, 128, 2) && plugin->numParameters() > 1;
    check(ready, "the plugin loads");
    if (!ready) continue;
    const int count = plugin->numParameters();
    bool finite = true;

    // ── Nobody processing: a slider dragged in a stopped project ──
    const auto& first = plugin->parameter(0);
    const double span = first.maxValue - first.minValue;
    bool taken = true;
    for (int i = 0; i <= 500; ++i)
      taken = plugin->setParameterValue(0, first.minValue + span * i / 500.0) && taken;
    check(taken, "five hundred moves with no block between them are all taken");
    block(*plugin, finite);
    check(isAt(*plugin, 0, first.maxValue), "and the plugin is where the last one left it");
    // The same with no block at all: collecting edits is what a stopped host
    // still does, and it is enough. In time, since the last block was just now.
    std::vector<ParamEdit> edits;
    plugin->setParameterValue(0, first.minValue);
    for (int i = 0; i < 100 && !isAt(*plugin, 0, first.minValue); ++i) {
      plugin->drainParameterEdits(edits);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(isAt(*plugin, 0, first.minValue), "a move is heard with no block to hear it");
    plugin->setParameterValue(0, first.maxValue);
    block(*plugin, finite);

    // What was set before a state was loaded is not set after it.
    std::vector<uint8_t> state;
    check(plugin->saveState(state), "the state saves");
    plugin->setParameterValue(0, first.minValue);
    check(plugin->loadState(state.data(), state.size()), "and loads");
    for (int i = 0; i < 4; ++i) block(*plugin, finite);
    check(isAt(*plugin, 0, first.maxValue), "over a move that had not been heard yet");

    // ── And now with the audio running ──
    std::atomic<bool> stop{false}, audioFinite{true};
    std::atomic<uint64_t> blocks{0};
    std::thread audio([&] {
      bool ok = true;
      while (!stop.load(std::memory_order_relaxed)) {
        block(*plugin, ok);
        blocks.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
      audioFinite = ok;
    });

    std::vector<double> left((size_t) count);
    bool sane = true;
    uint32_t seed = 1;
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    for (int turn = 0; std::chrono::steady_clock::now() < until; ++turn) {
      for (int i = 0; i < count; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const auto& p = plugin->parameter(i);
        const double at = (double) ((seed >> 16) & 255) / 255.0;
        plugin->setParameterValue(i, p.minValue + (p.maxValue - p.minValue) * at);
      }
      if (turn % 7 == 0 && plugin->numPresets() > 0)
        plugin->loadPreset((int) (seed >> 24) % plugin->numPresets());
      if (turn % 11 == 0) plugin->saveState(state);
      if (turn % 13 == 0) plugin->loadState(state.data(), state.size());
      edits.clear();
      plugin->drainParameterEdits(edits);
      for (const auto& e : edits)
        if (e.index < 0 || e.index >= count || !std::isfinite(e.value)) sane = false;
      if (plugin->takeRestartRequest()) sane = false; // its latency does not move
      if (plugin->latencySamples() > 100000 || plugin->tailSamples() > 100000000) sane = false;
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    // Let go of everything, and see where it all ends up.
    // All but the preset, which a VST3 lists as a parameter: setting it moves
    // the others, as it should. And a meter, which is nobody's to set.
    const auto isKnob = [&](int i) {
      return plugin->parameter(i).name != "Preset" && !plugin->parameter(i).readOnly;
    };
    int astray = 0;
    for (int round = 0; round < 20; ++round) {
      for (int i = 0; i < count; ++i) {
        if (!isKnob(i)) continue;
        const auto& p = plugin->parameter(i);
        left[(size_t) i] = ((round + i) & 1) ? p.maxValue : p.minValue;
        plugin->setParameterValue(i, left[(size_t) i]);
      }
      const uint64_t from = blocks.load();
      while (blocks.load() < from + 3) std::this_thread::yield();
      for (int i = 0; i < count; ++i)
        if (isKnob(i) && !isAt(*plugin, i, left[(size_t) i])) ++astray;
    }
    stop = true;
    audio.join();
    std::printf("  ---- %llu blocks ----\n", (unsigned long long) blocks.load());
    check(astray == 0, "every knob ends where it was left");
    check(sane, "what the plugin reports makes sense throughout");
    check(finite && audioFinite, "and it never puts out a number that is not one");
  }

  check(formats > 0, "there was a plugin to do it with");
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE HOST THREADS TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
