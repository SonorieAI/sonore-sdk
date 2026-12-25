// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a hosted plugin's parameters moved within a block.
//
// setParameterValue() is for the next block as a whole, so an application's
// automation went by its block size: a filter that opens on the beat opened at
// the start of the block the beat was in. HostedPlugin::automate() says which
// sample, and the fixture puts its parameter into the audio, where the sample
// it moved on can be read.
//
//   host_automation_test <plugin or bundle>...
//
// Built with SONORE_BUILD_AU on a Mac, it registers the same fixture as an
// Audio Unit in its own process instead, so that nothing has to be installed.
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <new>
#include <string>
#include <vector>

#if defined(SONORE_BUILD_AU)
#include "automation_fixture.cpp"
#endif

#include <sonore/graph.h>
#include <sonore/host.h>

using namespace sonore;
using namespace sonore::host;

// Every block this program asks for: none may be asked for while audio runs.
static std::atomic<long long> g_made{0};
void* operator new(std::size_t n) {
  g_made.fetch_add(1, std::memory_order_relaxed);
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  g_made.fetch_add(1, std::memory_order_relaxed);
  return std::malloc(n ? n : 1);
}
void* operator new[](std::size_t n, const std::nothrow_t& t) noexcept { return ::operator new(n, t); }
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 11
#pragma GCC diagnostic ignored "-Wmismatched-new-delete" // it is matched: both are here
#endif
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

constexpr uint32_t kBlock = 480;
struct Heard {
  std::vector<float> l, r;
};
template <typename P>
static Heard run(P& p, uint32_t frames = kBlock, const MidiBuffer* midi = nullptr) {
  Heard h{std::vector<float>(frames, 0.0f), std::vector<float>(frames, 0.0f)};
  float* ch[2] = {h.l.data(), h.r.data()};
  AudioBlock<float> io(ch, 2, frames);
  p.process(io, midi);
  return h;
}
/** Is `got` each of these values from its sample on, to the next one's? */
struct From {
  uint32_t frame;
  float value;
};
static bool is(const std::vector<float>& got, std::initializer_list<From> steps) {
  float value = std::nanf("");
  for (uint32_t i = 0; i < (uint32_t) got.size(); ++i) {
    for (const From& s : steps)
      if (s.frame == i) value = s.value;
    if (!(std::fabs(got[i] - value) < 1e-4f)) {
      std::printf("       sample %u is %g and not %g\n", i, (double) got[i], (double) value);
      return false;
    }
  }
  return true;
}

static void one(const PluginDescription& d) {
  const std::string n = d.format + ": ";
  // CLAP and VST3 have the sample. LV2 has the block, and so have the Audio
  // Units of this SDK: the host schedules theirs, and they take the last.
  const bool exact = d.format == "CLAP" || d.format == "VST3";
  auto p = loadPlugin(d);
  check(p && p->prepare(48000.0, kBlock, 2) && !p->acceptsAutomation(0) && !p->automate(0, 0.5, 0),
        n + "no room is made for it unasked");
  if (!p) return;
  p->setAutomationRoom(8);
  check(p->prepare(48000.0, kBlock, 2) && p->acceptsAutomation(0) && !p->acceptsAutomation(99) &&
            !p->acceptsAutomation(-1) && !p->automate(0, std::nan(""), 0),
        n + "with room it takes the parameters there are, and numbers");
  check(is(run(*p).l, {{0, 0.0f}}), n + "nothing moves by itself");

  // Out of order, two on one sample, one past the end.
  p->automate(0, 1.0, 5000);
  p->automate(0, 0.7, 101);
  p->automate(0, 0.9, 100);
  p->automate(0, 0.5, 100);
  Heard h = run(*p);
  check(exact ? is(h.l, {{0, 0.0f}, {100, 5.0f}, {101, 7.0f}, {479, 10.0f}}) : is(h.l, {{0, 10.0f}}),
        n + (exact ? "each move is on its sample" : "the block has the last of them"));
  check(is(run(*p).l, {{0, 10.0f}}), n + "and the next block goes on from there");

  // With one set by hand for the same block.
  p->setParameterValue(0, 2.0);
  p->automate(0, 0.4, 240);
  h = run(*p);
  check(exact ? is(h.l, {{0, 2.0f}, {240, 4.0f}}) : is(h.l, {{0, 4.0f}}), n + "one set by hand is there until it moves");
  run(*p);
  std::vector<ParamEdit> edits;
  p->drainParameterEdits(edits);
  check(std::fabs(p->parameterValue(0) - 4.0) < 1e-4 && edits.empty(), n + "read back, and not taken for the plugin's own edit");
  check(std::fabs(p->toNormalised(0, 2.5) - 0.25) < 1e-6 && std::fabs(p->fromNormalised(0, 0.25) - 2.5) < 1e-6 &&
            p->toNormalised(0, 99.0) == 1.0 && p->toNormalised(7, 1.0) == 0.0,
        n + "a value in its own units is turned into one from 0 to 1, and back");

  // Two parameters, and more than there is room for.
  int taken = 0;
  for (int i = 0; i < 12; ++i) taken += p->automate(i % 2, i % 2 ? 1.0 / 3.0 : 0.1 * i, (uint32_t) i * 10);
  h = run(*p);
  check(taken == 8 && (exact ? is(h.l, {{0, 0.0f}, {10, 100.0f}, {20, 102.0f}, {40, 104.0f}, {60, 106.0f}})
                             : is(h.l, {{0, 106.0f}})),
        n + "two at once, as many as there is room for");
  p->automate(1, 0.0, 0);
  p->automate(0, 0.0, 0);
  check(is(run(*p).l, {{0, 0.0f}}), n + "and there is room again for the next block");

  // A note struck on the sample the level moves, and one before it.
  if (exact && p->acceptsMidi()) {
    MidiBuffer notes;
    notes.addEvent(MidiMessage::noteOn(0, 60, 100), 50);
    notes.addEvent(MidiMessage::noteOn(0, 62, 100), 200);
    p->automate(0, 0.3, 40);
    p->automate(0, 0.6, 200);
    p->automate(0, 0.8, 300);
    h = run(*p, kBlock, &notes);
    check(is(h.r, {{0, 0.0f}, {50, 3.0f}, {200, 6.0f}}), n + "a note sounds with the value of its own sample");
    p->automate(0, 0.0, 0);
    run(*p);
  }

  // One that is not for this block's plugin: the block is refused, the move with it.
  p->automate(0, 0.5, 10);
  {
    std::vector<float> l(2 * kBlock), r(2 * kBlock);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 2 * kBlock);
    p->process(io, nullptr);
  }
  check(is(run(*p).l, {{0, 0.0f}}), n + "a move goes with its block, played or not");

  // Kept by what outlives the instance.
  p->automate(0, 0.5, 0);
  run(*p);
  std::vector<uint8_t> state;
  const bool saved = p->saveState(state);
  auto q = loadPlugin(d);
  check(saved && q && q->loadState(state.data(), state.size()) && q->prepare(48000.0, kBlock, 2) && is(run(*q).l, {{0, 5.0f}}),
        n + "and it is in the state that is saved");

  std::vector<float> l(kBlock), r(kBlock);
  float* ch[2] = {l.data(), r.data()};
  AudioBlock<float> io(ch, 2, kBlock);
  const long long before = g_made.load();
  for (int b = 0; b < 200; ++b) {
    for (int i = 0; i < 9; ++i) p->automate(i % 3, (b * 7 + i) % 11 / 10.0, (uint32_t) (b * 31 + i * 57) % 600);
    p->process(io, nullptr);
  }
  const long long made = g_made.load() - before; // before the line below makes its text
  check(made == 0, n + "and no memory is asked for");
}

static void inGraph(const PluginDescription& d) {
  if (d.format != "CLAP" && d.format != "VST3") return;
  const std::string n = "graph of " + d.format + ": ";
  PluginGraph g;
  g.setAutomationRoom(16);
  const auto id = g.addNode(loadPlugin(d));
  g.connect(PluginGraph::kInput, id);
  g.connect(id, PluginGraph::kOutput);
  check(!g.automate(id, 0, 0.5, 0) && g.prepare(48000.0, kBlock, 2) && !g.automate(9, 0, 0.5, 0) && !g.automate(id, 8, 0.5, 0),
        n + "takes it once prepared, for a plugin it has");
  // A block of three slices.
  g.automate(id, 0, 0.2, 100);
  g.automate(id, 0, 0.4, 600);
  g.automate(id, 0, 0.6, 1439);
  check(is(run(g, 3 * kBlock).l, {{0, 0.0f}, {100, 2.0f}, {600, 4.0f}, {1439, 6.0f}}), n + "in a block longer than its own");
  g.automate(id, 0, 0.1, 5);
  check(g.prepare(48000.0, 64, 2) && is(run(g, 64).l, {{0, 1.0f}}), n + "and what was on its way as it is prepared again arrives");
}

int main(int argc, char** argv) {
#if defined(SONORE_BUILD_AU)
  AudioComponentDescription unit{};
  unit.componentType = kAudioUnitType_MusicEffect;
  unit.componentSubType = 'Autm';
  unit.componentManufacturer = 'SnrT';
  AudioComponentRegister(&unit, CFSTR("Sonorie: Automation Fixture"), 0x10000,
                         (AudioComponentFactoryFunction) SonoreAUFactory);
  PluginDescription d;
  d.format = "AU";
  d.id = sonore::host::detail::auIdFor(unit.componentType, unit.componentSubType, unit.componentManufacturer);
  one(d);
#endif
  for (int i = 1; i < argc; ++i) {
    const auto found = describeFile(argv[i]);
    check(!found.empty(), std::string("finds ") + argv[i]);
    if (found.empty()) continue;
    one(found[0]);
    inGraph(found[0]);
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_checks > 0 && g_failures == 0 ? 0 : 1;
}
