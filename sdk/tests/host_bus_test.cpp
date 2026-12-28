// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: sonore/host.h hands a CLAP plugin the ports it declared.
//
// One buffer per declared audio port, each as wide as its port, whatever the
// caller's own channel count: CLAP requires it, and a plugin reading its
// sidechain or its second channel without checking is within its rights. The
// caller's channels meet the MAIN ports -- a mono caller is heard on both
// sides of a stereo port, a mono port takes the caller's first channel, and a
// mono output fills every channel the caller has. Aux inputs are silent, aux
// outputs are the plugin's own business and never reach the caller.
//
// The fixture plugins count every block whose shape does not match what they
// declared (read-only parameter 0) and leave it untouched; one that matches
// comes out at twice its main input, plus the sidechain.
//
// And CLAP's start_processing() and reset() are the audio thread's: blocks run
// on a thread of their own here, as an audio callback's do, and the fixture
// counts a call that came from any other (parameter 1). A plugin that refuses
// to start is not processed -- its blocks are left as they came in -- and is
// asked again on the next one.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <sonore/host.h>

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

struct Result {
  int violations = -1;
  std::vector<float> first; // each caller channel's first output sample
  std::vector<float> blockFirst; // channel 0's first output sample, block by block
  int wrongThread = -1;
  int resets = -1;
};

/** One block of `inputs` (one constant per caller channel) through a plugin of
 *  the fixture prepared for that many channels. */
static Result run(const std::vector<sonore::host::PluginDescription>& found, const char* id,
                  const std::vector<float>& inputs) {
  Result r;
  const sonore::host::PluginDescription* description = nullptr;
  for (const auto& d : found)
    if (d.id == id) description = &d;
  if (!description) return r;
  auto plugin = sonore::host::loadPlugin(*description);
  if (!plugin) return r;
  const uint32_t chans = (uint32_t) inputs.size();
  if (!plugin->prepare(48000.0, 64, chans)) return r;

  std::vector<std::vector<float>> buffers(chans);
  std::vector<float*> ptrs(chans);
  for (uint32_t c = 0; c < chans; ++c) {
    buffers[c].assign(64, inputs[c]);
    ptrs[c] = buffers[c].data();
  }
  // Two blocks on one thread, a reset() from this one with that thread gone,
  // two blocks on another: an audio callback's thread can change across a
  // stop, and every call that belongs to it must follow it.
  auto blocks = [&](int count) {
    std::thread audio([&] {
      for (int block = 0; block < count; ++block) {
        for (uint32_t c = 0; c < chans; ++c) buffers[c].assign(64, inputs[c]);
        sonore::AudioBlock<float> io(ptrs.data(), (int) chans, 64);
        plugin->process(io, nullptr);
        r.blockFirst.push_back(buffers[0][0]);
      }
    });
    audio.join();
  };
  blocks(2);
  plugin->reset();
  blocks(2);
  r.violations = (int) plugin->parameterValue(0);
  r.wrongThread = (int) plugin->parameterValue(1);
  r.resets = (int) plugin->parameterValue(2);
  for (uint32_t c = 0; c < chans; ++c) r.first.push_back(buffers[c][0]);
  plugin->release();
  return r;
}

static bool same(float a, float b) { return std::fabs(a - b) < 1e-6f; }

struct Logged {
  int messages = 0;
  std::string plugin, text;
  sonore::host::PluginLogLevel level = sonore::host::PluginLogLevel::kDebug;
};

/** Ports and parameters that change after it was loaded: a session with a
 *  sidechain in it. They were read once, at load, and it was handed the
 *  buffers of the ports it no longer had. */
static void testGrows(const std::vector<sonore::host::PluginDescription>& found) {
  char line[240];
  const sonore::host::PluginDescription* d = nullptr;
  for (const auto& candidate : found)
    if (candidate.id == "com.sonorie.test.bus.grows") d = &candidate;
  if (!d) {
    check(false, "the plugin that grows is described");
    return;
  }
  Logged logged;
  sonore::host::setPluginLog(
      [](void* context, const char* id, sonore::host::PluginLogLevel level, const char* message) {
        auto* l = static_cast<Logged*>(context);
        ++l->messages;
        l->plugin = id;
        l->level = level;
        l->text = message;
      },
      &logged);
  const uint8_t state = 1;
  for (const bool running : {true, false}) {
    auto plugin = sonore::host::loadPlugin(*d);
    if (!plugin) {
      check(false, "the plugin that grows loads");
      return;
    }
    const char* when = running ? "while it runs" : "before it is prepared";
    std::vector<float> l(64), r(64), side(64, 0.125f);
    float* ch[2] = {l.data(), r.data()};
    float* fed[1] = {side.data()};
    const auto block = [&] {
      std::fill(l.begin(), l.end(), 0.25f);
      std::fill(r.begin(), r.end(), -0.5f);
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
    };
    if (running) {
      plugin->prepare(48000.0, 64, 2);
      block();
    }
    plugin->takeRestartRequest();
    plugin->loadState(&state, 1);
    if (running) {
      std::snprintf(line, sizeof(line), "loaded %s, it keeps what it was prepared with (%zu buses, %d "
                    "parameters), and asks for a restart", when, plugin->buses(true).size(),
                    plugin->numParameters());
      block();
      check(plugin->takeRestartRequest() && plugin->buses(true).size() == 1 && plugin->numParameters() == 3 &&
                plugin->parameterValue(0) == 0.0, line);
    }
    plugin->release(); // from here on buses() are the new ones, to ask for
    plugin->setBusActive(true, 1, true);
    const bool ready = plugin->prepare(48000.0, 64, 2);
    const auto buses = plugin->buses(true);
    std::snprintf(line, sizeof(line), "loaded %s, it is prepared with its sidechain, its aux output, its "
                  "notes and its new parameter (%zu buses, %d parameters)", when, buses.size(),
                  plugin->numParameters());
    check(ready && buses.size() == 2 && buses[1].name == "Sidechain" && buses[1].channels == 1 &&
              plugin->buses(false).size() == 2 && plugin->acceptsMidi() && plugin->numParameters() == 4,
          line);
    const bool set = plugin->numParameters() == 4 && plugin->setParameterValue(3, 0.75);
    plugin->feedBus(1, sonore::AudioBlock<float>(fed, 1, 64));
    block();
    std::snprintf(line, sizeof(line), "...given all of it (%g mismatched blocks), the sidechain heard "
                  "(%.3f)", plugin->parameterValue(0), l[0]);
    check(plugin->parameterValue(0) == 0.0 && same(l[0], 0.625f) && same(r[63], -0.875f), line);
    std::snprintf(line, sizeof(line), "...and what is set of the new parameter arrives (%.2f)",
                  set ? plugin->parameterValue(3) : -1.0);
    check(set && plugin->parameterValue(3) == 0.75, line);
    check(!plugin->takeRestartRequest(), "...with no second restart asked for");
  }
  std::snprintf(line, sizeof(line), "what it logged is the application's to show (%d from \"%s\": \"%s\")",
                logged.messages, logged.plugin.c_str(), logged.text.c_str());
  check(logged.messages == 2 && logged.plugin == d->id && logged.text == "the sidechain is there now" &&
            logged.level == sonore::host::PluginLogLevel::kWarning, line);
  sonore::host::setPluginLog(nullptr);
  auto plugin = sonore::host::loadPlugin(*d);
  check(plugin && plugin->loadState(&state, 1) && logged.messages == 2, "...until it says it shows none");
}

/** The caller's width, asked of a plugin that has more than one: nothing was,
 *  and a 5.1 plugin ran in stereo for a 5.1 caller. */
static void testWidths(const std::vector<sonore::host::PluginDescription>& found) {
  char line[240];
  for (const char* id : {"com.sonorie.test.bus.asks", "com.sonorie.test.bus.menu"}) {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == id) d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    check(plugin != nullptr, id);
    if (!plugin) continue;
    // Four channels it has no layout for: it stays as it is.
    const struct { uint32_t caller, plugin; } steps[] = {{2, 2}, {6, 6}, {4, 6}, {1, 1}, {4, 1}, {2, 2}};
    for (const auto& step : steps) {
      const bool ready = plugin->prepare(48000.0, 64, step.caller);
      std::vector<std::vector<float>> buffers(step.caller);
      std::vector<float*> ptrs;
      for (uint32_t c = 0; c < step.caller; ++c) {
        buffers[c].assign(64, 0.125f * (float) (c + 1));
        ptrs.push_back(buffers[c].data());
      }
      sonore::AudioBlock<float> io(ptrs.data(), (int) step.caller, 64);
      plugin->process(io, nullptr);
      const auto ins = plugin->buses(true), outs = plugin->buses(false);
      bool own = true; // each channel the plugin has comes back as itself, doubled
      for (uint32_t c = 0; c < (std::min)(step.caller, step.plugin); ++c)
        own = own && same(buffers[c][63], 0.25f * (float) (c + 1));
      std::snprintf(line, sizeof(line), "...prepared for %u channels, it has %u (%zu bus, %g mismatched blocks)",
                    step.caller, ins.empty() ? 0u : (unsigned) ins[0].channels, ins.size(), plugin->parameterValue(0));
      check(ready && ins.size() == 1 && outs.size() == 1 && ins[0].channels == step.plugin &&
                outs[0].channels == step.plugin && own && plugin->parameterValue(0) == 0.0, line);
    }
  }
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::printf("usage: host_bus_test <SonoreBusFixture.clap>\n");
    return 2;
  }
  std::printf("── CLAP audio ports, as declared: %s ──\n", argv[1]);
  const auto found = sonore::host::describeFile(argv[1]);
  check(found.size() == 8, "all eight fixture plugins are described");

  char line[240];
  testWidths(found);
  {
    // Left, right, centre, subwoofer and the two surrounds, each to come back
    // from the loudspeaker it was sent to.
    const Result r = run(found, "com.sonorie.test.bus.film", {0.01f, 0.02f, 0.03f, 0.04f, 0.05f, 0.06f});
    const float want[6] = {0.01f, 0.04f, 0.09f, 0.16f, 0.5f, 0.66f};
    bool right = r.violations == 0 && r.first.size() == 6;
    for (size_t c = 0; right && c < 6; ++c) right = same(r.first[c], want[c]);
    check(right, "a 5.1 plugin with a cinema's channel order hears each loudspeaker as the one it is");
    const Result two = run(found, "com.sonorie.test.bus.film", {0.01f, 0.02f});
    check(two.violations == 0 && two.first.size() == 2 && same(two.first[0], 0.01f) && same(two.first[1], 0.04f),
          "...a stereo caller's two in its left and its right, not its centre");
  }
  {
    const Result r = run(found, "com.sonorie.test.bus.sidechain", {0.25f, -0.5f});
    std::snprintf(line, sizeof(line), "a sidechain plugin gets both its input ports and both its "
                  "output ports, at their widths (%d mismatched blocks)", r.violations);
    check(r.violations == 0, line);
    std::snprintf(line, sizeof(line), "...its main ports carry the caller's stereo, the sidechain "
                  "is silent, the aux output stays inside (%.3f, %.3f)",
                  r.first.size() > 0 ? r.first[0] : 0.0f, r.first.size() > 1 ? r.first[1] : 0.0f);
    check(r.first.size() == 2 && same(r.first[0], 0.5f) && same(r.first[1], -1.0f), line);
  }
  {
    const Result r = run(found, "com.sonorie.test.bus.stereo", {0.25f});
    std::snprintf(line, sizeof(line), "a stereo plugin hosted for one channel still gets two "
                  "(%d mismatched blocks)", r.violations);
    check(r.violations == 0, line);
    std::snprintf(line, sizeof(line), "...the mono input is heard on both, and the left comes "
                  "back (%.3f)", r.first.empty() ? 0.0f : r.first[0]);
    check(r.first.size() == 1 && same(r.first[0], 0.5f), line);
  }
  {
    const Result r = run(found, "com.sonorie.test.bus.mono", {0.25f, -0.5f});
    std::snprintf(line, sizeof(line), "a mono plugin hosted for two channels gets one "
                  "(%d mismatched blocks)", r.violations);
    check(r.violations == 0, line);
    std::snprintf(line, sizeof(line), "...it takes the first channel, and its output fills both "
                  "(%.3f, %.3f)", r.first.size() > 0 ? r.first[0] : 0.0f,
                  r.first.size() > 1 ? r.first[1] : 0.0f);
    check(r.first.size() == 2 && same(r.first[0], 0.5f) && same(r.first[1], 0.5f), line);
  }
  {
    const Result r = run(found, "com.sonorie.test.bus.stereo", {0.25f, -0.5f});
    std::snprintf(line, sizeof(line), "start_processing() and reset() run on the thread that "
                  "processes, not the one that prepared (%d from elsewhere)", r.wrongThread);
    check(r.wrongThread == 0, line);
    std::snprintf(line, sizeof(line), "...and the reset reaches the plugin, once (%d)", r.resets);
    check(r.resets == 1, line);
  }
  {
    const Result r = run(found, "com.sonorie.test.bus.stereo", {0.75f, -0.5f});
    std::snprintf(line, sizeof(line), "a block the plugin says it failed is silence, not what it left (%.3f, %.3f)",
                  r.first.size() > 0 ? r.first[0] : -9.0f, r.first.size() > 1 ? r.first[1] : -9.0f);
    check(r.first.size() == 2 && r.first[0] == 0.0f && r.first[1] == 0.0f, line);
  }
  {
    const Result r = run(found, "com.sonorie.test.bus.reluctant", {0.25f, -0.5f});
    const auto at = [&r](size_t i) { return i < r.blockFirst.size() ? r.blockFirst[i] : -9.0f; };
    std::snprintf(line, sizeof(line), "a plugin that refuses to start twice: two blocks left as "
                  "they came, then processed (%.3f %.3f %.3f %.3f)", at(0), at(1), at(2), at(3));
    check(r.blockFirst.size() == 4 && same(at(0), 0.25f) && same(at(1), 0.25f) &&
              same(at(2), 0.5f) && same(at(3), 0.5f),
          line);
  }

  testGrows(found);

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE HOST BUS PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
