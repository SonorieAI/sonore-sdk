// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a hosted plugin's sidechain and its extra outputs.
//
// host.h gave every bus a plugin declares a buffer, and nobody could reach
// any but the main one: a ducker hosted here had nothing to duck to, and the
// outputs of a drum machine were rendered and dropped.
//
//   host_side_bus_test <plugin or bundle>...
//
// Built with SONORE_BUILD_AU on a Mac, it registers the same fixture as an
// Audio Unit in its own process, so that nothing has to be installed.
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#if defined(SONORE_BUILD_AU)
#include "bus_echo_fixture.cpp"
#endif

#include <sonore/graph.h>
#include <sonore/host.h>

using namespace sonore;
using namespace sonore::host;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}
static bool closeTo(double a, double b) { return std::fabs(a - b) < 1e-5; }

constexpr uint32_t kBlock = 256;

/** Two channels of one value each. */
struct Pair {
  std::vector<float> l, r;
  float* channels[2];
  Pair(float a, float b, uint32_t n = kBlock) : l(n, a), r(n, b), channels{l.data(), r.data()} {}
  Pair(const Pair&) = delete;
  Pair& operator=(const Pair&) = delete;
  AudioBlock<float> block(size_t width = 2) { return AudioBlock<float>(channels, width, l.size()); }
};

static void hosted(const PluginDescription& d) {
  const std::string n = d.format + ": ";
  auto p = loadPlugin(d);
  check(p != nullptr, n + "loads");
  if (!p) return;

  const auto ins = p->buses(true), outs = p->buses(false);
  check(ins.size() == 2 && ins[0].channels == 2 && ins[1].channels == 2,
        n + "lists a main input and a sidechain, both stereo");
  check(outs.size() == 3 && outs[0].channels == 2 && outs[1].channels == 2 && outs[2].channels == 1,
        n + "lists a main output and two others, stereo and mono");
  check(ins.size() == 2 && !ins[1].name.empty() && outs.size() == 3 &&
            outs[1].name == "Key Listen" && outs[2].name == "Tap",
        n + "by their names");
  if (outs.size() != 3 || ins.size() != 2) return;

  // Nothing asked for: as it was, and the plugin knows.
  Pair key(0.25f, -0.5f);
  check(p->prepare(48000.0, kBlock, 2), n + "prepares");
  check(!p->feedBus(1, key.block()), n + "a bus not asked for is not fed");
  {
    Pair io(0.1f, 0.2f);
    AudioBlock<float> b = io.block();
    p->process(b);
    check(closeTo(io.l[0], 0.1) && closeTo(io.r[0], 0.2) && p->busOutput(1).getNumChannels() == 0,
          n + "and the main audio is as it was");
    // An AU has no way to say it, and an LV2 port gets a buffer all the same.
    if (d.format == "CLAP" || d.format == "VST3")
      check(io.l[kBlock - 1] == 0.0f, n + "the plugin knows that none of its other buses is in use");
  }

  check(!p->setBusActive(true, 0, true) && !p->setBusActive(true, 2, true) &&
            !p->setBusActive(false, 3, true),
        n + "there is no such bus to ask for");
  check(p->setBusActive(true, 1, true) && p->setBusActive(false, 1, true) &&
            p->setBusActive(false, 2, true) && p->prepare(48000.0, kBlock, 2),
        n + "asked for, all three");
  const auto block = [&](Pair& io) {
    AudioBlock<float> b = io.block();
    p->process(b);
    return (int) io.l[kBlock - 1];
  };
  {
    Pair io(0.1f, 0.2f);
    check(p->feedBus(1, key.block()), n + "the sidechain is fed");
    const int told = block(io);
    check(closeTo(io.l[0], 0.6) && closeTo(io.r[0], -0.8), n + "and heard, each side its own");
    check(told == 7, n + "the plugin knows that all are in use");
    const AudioBlock<float> listen = p->busOutput(1), tap = p->busOutput(2);
    check(listen.getNumChannels() == 2 && listen.getNumSamples() == kBlock &&
              closeTo(listen.getSample(0, 9), 0.25) && closeTo(listen.getSample(1, kBlock - 1), -0.5),
          n + "the first extra output");
    check(tap.getNumChannels() == 1 && closeTo(tap.getSample(0, 9), 0.3), n + "and the second");
  }
  {
    Pair io(0.1f, 0.2f);
    block(io);
    check(closeTo(io.l[0], 0.1) && closeTo(io.r[0], 0.2), n + "not fed again, it is silent again");
  }
  {
    Pair io(0.1f, 0.2f), half(1.0f, 1.0f, kBlock / 2);
    p->feedBus(1, half.block(1)); // mono, and only half as long
    block(io);
    check(closeTo(io.l[kBlock / 2 - 1], 2.1) && closeTo(io.r[0], 2.2) &&
              closeTo(io.l[kBlock / 2], 0.1),
          n + "a mono key is on both sides, and silence follows a short one");
  }
  {
    Pair io(0.1f, 0.2f, 2 * kBlock); // longer than prepared for: refused
    p->feedBus(1, key.block());
    AudioBlock<float> b = io.block();
    p->process(b);
    check(closeTo(io.l[0], 0.1) && p->busOutput(1).getNumChannels() == 0,
          n + "a refused block has no outputs");
    Pair next(0.1f, 0.2f);
    block(next);
    check(closeTo(next.l[0], 0.1), n + "and its key is not kept for the next");
  }
  check(p->setBusActive(true, 1, false) && p->prepare(48000.0, kBlock, 2) &&
            !p->feedBus(1, key.block()),
        n + "taken back");
}

static void inGraph(const PluginDescription& d) {
  const std::string n = "graph of " + d.format + ": ";
  PluginGraph g;
  const auto a = g.addNode(loadPlugin(d)), b = g.addNode(loadPlugin(d));
  bool wired = g.connect(PluginGraph::kInput, a) && g.connect(PluginGraph::kInput, b);
  wired = wired && g.connect(a, 2, b, 1); // a's tap into b's sidechain
  check(wired, n + "one's extra output into another's sidechain");
  check(!g.connect(a, 7, b, 1) && !g.connect(a, 0, b, 4) &&
            !g.connect(PluginGraph::kInput, 1, b, 0) && !g.connect(b, 0, a, 1),
        n + "not between buses there are not, nor in a circle");
  g.connect(b, PluginGraph::kOutput);
  check(g.prepare(48000.0, kBlock, 2), n + "prepares");
  Pair io(0.1f, 0.2f, 3 * kBlock); // in slices
  AudioBlock<float> all = io.block();
  g.process(all);
  check(closeTo(io.l[0], 0.7) && closeTo(io.r[0], 0.8) && closeTo(io.l[2 * kBlock], 0.7),
        n + "it is heard there, on both sides");
}

int main(int argc, char** argv) {
#if defined(SONORE_BUILD_AU)
  AudioComponentDescription unit{};
  unit.componentType = kAudioUnitType_Effect;
  unit.componentSubType = 'BusE';
  unit.componentManufacturer = 'SnrT';
  AudioComponentRegister(&unit, CFSTR("Sonorie: Bus Echo Fixture"), 0x10000,
                         (AudioComponentFactoryFunction) SonoreAUFactory);
  PluginDescription d;
  d.format = "AU";
  d.id = sonore::host::detail::auIdFor(unit.componentType, unit.componentSubType,
                                       unit.componentManufacturer);
  hosted(d);
  inGraph(d);
#endif
  for (int i = 1; i < argc; ++i) {
    const auto found = describeFile(argv[i]);
    check(!found.empty(), std::string("finds ") + argv[i]);
    if (found.empty()) continue;
    hosted(found[0]);
    inGraph(found[0]);
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_checks > 0 && g_failures == 0 ? 0 : 1;
}
