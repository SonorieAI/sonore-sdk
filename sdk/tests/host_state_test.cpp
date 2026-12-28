// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: what an application set is what a session has.
//
// A parameter goes to a hosted plugin with its next block, and a state is what
// the plugin says it is. Saved between the two, a session had the knob where it
// was before the user's last move. Here it is set at every point of a plugin's
// life and saved at once, and another instance is given what was saved. The
// fixture puts its parameter into the audio.
//
// And a plugin with presets is left with what was done last: a preset over a
// knob turned before it, a knob over the preset, and a bypass, which no preset
// speaks of, as it was. In VST3 the knob came after the preset, and in CLAP the
// bypass was forgotten.
//
//   host_state_test <plugin or bundle>...
//
// Built with SONORE_BUILD_AU on a Mac, it registers the same fixture as an
// Audio Unit in its own process instead, so that nothing has to be installed.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(SONORE_BUILD_AU)
#include "automation_fixture.cpp"
#endif

#include <sonore/host.h>

using namespace sonore;
using namespace sonore::host;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

constexpr uint32_t kBlock = 480;
static float block(HostedPlugin& p) {
  std::vector<float> l(kBlock), r(kBlock);
  float* ch[2] = {l.data(), r.data()};
  AudioBlock<float> io(ch, 2, kBlock);
  p.process(io, nullptr);
  return l[kBlock - 1];
}
static bool same(double a, double b) { return std::fabs(a - b) < 1e-4; }
/** What another instance has after this one is saved. */
static float reopened(const PluginDescription& d, const HostedPlugin& p) {
  std::vector<uint8_t> state;
  if (!p.saveState(state)) return -1.0f;
  auto q = loadPlugin(d);
  if (!q || !q->loadState(state.data(), state.size()) || !q->prepare(48000.0, kBlock, 2)) return -2.0f;
  return block(*q);
}

static void one(const PluginDescription& d) {
  const std::string n = d.format + ": ";
  {
    auto p = loadPlugin(d);
    check(p != nullptr, n + "loads");
    if (!p) return;
    p->setParameterValue(0, 1.0);
    check(same(reopened(d, *p), 1.0), n + "set before it is prepared, and saved");
    p->prepare(48000.0, kBlock, 2);
    check(same(block(*p), 1.0), n + "...and heard");
    p->setParameterValue(0, 2.0);
    check(same(reopened(d, *p), 2.0), n + "set straight after a block, and saved");
    check(same(block(*p), 2.0), n + "...and heard");
    p->release();
    p->setParameterValue(0, 3.0);
    check(same(reopened(d, *p), 3.0), n + "set once released, and saved");
    p->prepare(48000.0, kBlock, 2);
    check(same(block(*p), 3.0), n + "...and heard");
    const auto from = std::chrono::steady_clock::now();
    std::vector<uint8_t> state;
    for (int i = 0; i < 5; ++i) p->saveState(state);
    check(std::chrono::steady_clock::now() - from < std::chrono::milliseconds(80), n + "with nothing set there is no wait");
  }
  {
    auto p = loadPlugin(d);
    p->prepare(48000.0, kBlock, 2);
    p->setParameterValue(0, 7.0);
    std::vector<uint8_t> state;
    p->saveState(state);
    p->setParameterValue(0, 2.0);
    const bool loaded = p->loadState(state.data(), state.size());
    check(loaded && same(p->parameterValue(0), 7.0) && same(block(*p), 7.0) && same(p->parameterValue(0), 7.0),
          n + "loaded over one just set, and it is what was loaded");
    p->setParameterValue(0, 3.0);
    const uint8_t rubbish[] = "not a state at all";
    check(!p->loadState(rubbish, sizeof(rubbish)) && same(block(*p), 3.0) && same(p->parameterValue(0), 3.0),
          n + "...and a state that is refused leaves the one just set");
  }
  {
    // Blocks go on beside a load that takes its time. The one that ran took
    // what was set before the load, and the plugin had it on top of the state.
    auto p = loadPlugin(d);
    p->prepare(48000.0, kBlock, 2);
    p->setParameterValue(0, 9.5);
    block(*p);
    std::vector<uint8_t> state;
    p->saveState(state);
    std::atomic<bool> done{false};
    std::atomic<float> heard{0.0f};
    std::atomic<int> blocks{0};
    std::thread audio([&] {
      while (!done.load()) {
        heard.store(block(*p));
        blocks.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
      }
    });
    const auto played = [&](int more) {
      const int until = blocks.load() + more;
      for (int i = 0; i < 2000 && blocks.load() < until; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    int right = 0;
    for (int i = 0; i < 4; ++i) {
      played(1);
      p->setParameterValue(0, 2.0);
      const bool loaded = p->loadState(state.data(), state.size());
      played(3);
      if (loaded && same(heard.load(), 9.5) && same(p->parameterValue(0), 9.5)) ++right;
    }
    done.store(true);
    audio.join();
    check(right == 4, n + "...nor does a slow load beside the audio end up under it, " + std::to_string(right) + " of 4");
  }
  {
    // What automation played is told to a VST3 plugin's window by the drain,
    // which may come after something newer.
    auto p = loadPlugin(d);
    p->setAutomationRoom(8);
    p->prepare(48000.0, kBlock, 2);
    p->setParameterValue(0, 2.0);
    block(*p);
    std::vector<uint8_t> state;
    p->saveState(state);
    std::vector<ParamEdit> edits;
    const auto reads = [&](double want) {
      p->drainParameterEdits(edits);
      const double now = p->parameterValue(0);
      const bool heard = same(block(*p), want);
      p->drainParameterEdits(edits);
      return heard && same(now, want) && same(p->parameterValue(0), want);
    };
    p->automate(0, 0.9, 0);
    block(*p);
    check(p->loadState(state.data(), state.size()) && reads(2.0) && same(reopened(d, *p), 2.0),
          n + "loaded after automation played, it is what was loaded");
    p->automate(0, 0.9, 0);
    block(*p);
    p->setParameterValue(0, 4.0);
    check(reads(4.0), n + "and set after automation played, what was set");
    p->automate(0, 0.5, 0);
    block(*p);
    check(reads(5.0), n + "and what plays after that is followed");
  }
  {
    // An application asks as soon as it is loaded, to know where it goes.
    auto p = loadPlugin(d);
    const auto facts = [&] {
      return std::vector<size_t>{p->hasAudioInput(), p->acceptsMidi(), p->hasBypass(), (size_t) p->numParameters(), p->buses(true).size(), p->buses(false).size()};
    };
    const auto loaded = facts();
    p->prepare(48000.0, kBlock, 2);
    check(loaded == facts() && loaded[0] == 1, n + "what it is it says once loaded, as when prepared");
  }
  {
    // Read back: what it was set to, before a block and after, and no number
    // that is not one of its own.
    auto p = loadPlugin(d);
    p->prepare(48000.0, kBlock, 2);
    block(*p);
    bool right = true;
    const auto becomes = [&](int index, double set, double want) {
      p->setParameterValue(index, set);
      const double now = p->parameterValue(index);
      block(*p);
      std::vector<ParamEdit> edits;
      p->drainParameterEdits(edits);
      const double then = p->parameterValue(index);
      if (same(now, want) && same(then, want)) return;
      std::printf("       %d set to %g: %g at once and %g later, not %g\n", index, set, now, then, want);
      right = false;
    };
    becomes(0, 4.5, 4.5);
    becomes(0, 1.0e9, 10.0);
    becomes(0, -1.0e9, 0.0);
    becomes(0, 6.0, 6.0);
    check(right, n + "it reads as it was set, at once and later, and within its range");
    const bool refused = !p->setParameterValue(0, std::nan("")) && !p->setParameterValue(-1, 1.0) && !p->setParameterValue(99, 1.0);
    check(refused && same(p->parameterValue(0), 6.0) && same(block(*p), 6.0) && same(p->parameterValue(0), 6.0),
          n + "a NaN is refused, and an index it does not have");
  }
  if (loadPlugin(d)->hasBypass()) {
    auto p = loadPlugin(d);
    p->prepare(48000.0, kBlock, 2);
    block(*p);
    std::vector<uint8_t> off, on;
    p->saveState(off);
    p->setBypassed(true);
    p->saveState(on);
    auto q = loadPlugin(d);
    const bool loaded = q->loadState(on.data(), on.size()) && q->prepare(48000.0, kBlock, 2);
    block(*q);
    const bool kept = q->isBypassed();
    q->loadState(off.data(), off.size());
    block(*q);
    check(loaded && kept && !q->isBypassed(), n + "its bypass is saved, on and off");
  }
  {
    // While audio runs, on its own thread.
    auto p = loadPlugin(d);
    p->prepare(48000.0, kBlock, 2);
    std::atomic<bool> done{false};
    std::thread audio([&] {
      while (!done.load()) {
        block(*p);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
    int kept = 0;
    for (int i = 0; i < 20; ++i) {
      const double value = 0.25 + (i * 7 % 20) * 0.45;
      p->setParameterValue(0, value);
      if (same(reopened(d, *p), value)) ++kept;
    }
    done.store(true);
    audio.join();
    check(kept == 20, n + "set and saved while audio runs, " + std::to_string(kept) + " of 20 kept");
  }
}

/** The values another instance has after this one is saved, but for meters, and
 *  then whether it is bypassed. */
static std::vector<double> kept(const PluginDescription& d, const HostedPlugin& p) {
  std::vector<double> values;
  std::vector<uint8_t> state;
  auto q = loadPlugin(d);
  if (!p.saveState(state) || !q || !q->loadState(state.data(), state.size())) return values;
  q->prepare(48000.0, kBlock, 2);
  block(*q);
  std::vector<ParamEdit> edits;
  q->drainParameterEdits(edits);
  for (int i = 0; i < q->numParameters(); ++i)
    if (!q->parameter(i).readOnly) values.push_back(q->parameterValue(i));
  values.push_back(q->isBypassed() ? 1.0 : 0.0); // no parameter of an LV2 plugin
  return values;
}
static bool alike(const std::vector<double>& a, const std::vector<double>& b) {
  if (a.empty() || a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::fabs(a[i] - b[i]) > 1e-3 * (1.0 + std::fabs(a[i]))) {
      std::printf("       parameter %d is %g and not %g\n", (int) i, b[i], a[i]);
      return false;
    }
  return true;
}

/** `kKnob` is one its presets set. */
static void presets(const PluginDescription& d) {
  const std::string n = d.format + ", presets: ";
  constexpr int kKnob = 0;
  const auto fresh = [&] {
    auto p = loadPlugin(d);
    if (p && p->prepare(48000.0, kBlock, 2)) block(*p);
    return p;
  };
  auto p = fresh();
  check(p && p->numPresets() > 1 && p->hasBypass(), n + "it has some, and a bypass");
  if (!p || p->numPresets() < 2) return;
  const int last = p->numPresets() - 1;
  const double odd = p->fromNormalised(kKnob, 0.37);
  // One thing at a time, each heard before the next.
  p->loadPreset(last);
  block(*p);
  const auto preset = kept(d, *p);
  p->setBypassed(true);
  block(*p);
  const auto bypassed = kept(d, *p);
  p->setBypassed(false);
  p->setParameterValue(kKnob, odd);
  block(*p);
  const auto turned = kept(d, *p);
  check(!preset.empty() && preset != bypassed && preset != turned, n + "a preset, a bypass and a knob are told apart");

  p = fresh();
  p->loadPreset(last);
  check(alike(preset, kept(d, *p)), n + "saved at once");
  // The session says which preset it was made from. LV2 has no word for it.
  if (d.format != "LV2") {
    auto from = [&](HostedPlugin& saved) {
      std::vector<uint8_t> state;
      auto q = loadPlugin(d);
      return saved.saveState(state) && q && q->loadState(state.data(), state.size()) ? q->currentPreset() : -2;
    };
    const int same = from(*p);
    p->setParameterValue(kKnob, odd);
    block(*p);
    check(same == last && from(*p) == last, n + "a session loaded is on the preset it was made from");
  }
  p = fresh();
  p->setParameterValue(kKnob, odd);
  p->loadPreset(last);
  check(alike(preset, kept(d, *p)), n + "over a knob turned before it");
  p = fresh();
  p->loadPreset(last);
  p->setParameterValue(kKnob, odd);
  check(alike(turned, kept(d, *p)), n + "under a knob turned after it");
  p = fresh();
  p->loadPreset(0);
  p->loadPreset(last);
  check(alike(preset, kept(d, *p)) && p->currentPreset() == last, n + "two, and it is the second");
  p = fresh();
  p->setBypassed(true);
  p->loadPreset(last);
  check(alike(bypassed, kept(d, *p)) && p->isBypassed(), n + "a bypass stays");
  if (d.format == "LV2") {
    // As it was written before the bypass was, which is without the last of it.
    std::vector<uint8_t> state;
    p->saveState(state);
    state.resize(state.size() - 8);
    check(p->loadState(state.data(), state.size()) && p->isBypassed(), n + "a session from before it was saved opens, and leaves it");
  }

  // Prepared again, as when the user picks another device, with the last of
  // it still waiting for a block.
  p = fresh();
  p->loadPreset(last);
  p->setParameterValue(kKnob, odd);
  bool stays = true;
  const uint32_t late = p->latencySamples();
  struct Device {
    double rate;
    uint32_t frames;
  };
  for (const Device& to : {Device{44100.0, 64}, Device{192000.0, 1}, Device{96000.0, 4096}, Device{48000.0, kBlock}}) {
    if (to.frames == 1) p->release();
    stays = p->prepare(to.rate, to.frames, 2) && alike(turned, kept(d, *p)) && p->currentPreset() == last && stays;
  }
  check(stays && p->latencySamples() == late, n + "at another rate and block size, and back");

  // Undone, and done again.
  p = fresh();
  p->loadPreset(last);
  std::vector<uint8_t> before, after, again;
  p->saveState(before);
  p->setParameterValue(kKnob, odd);
  p->saveState(after);
  p->loadState(before.data(), before.size());
  const bool undone = alike(preset, kept(d, *p)) && p->saveState(again) && again == before;
  p->loadState(after.data(), after.size());
  check(undone && alike(turned, kept(d, *p)), n + "a knob undone, to the byte, and done again");

  // The program as a parameter, which a VST3 plugin lists: what is moved after
  // it stays moved, whenever the plugin's window is told of either, and what
  // it moves is told, across a restart as well.
  for (int program = 0; program < p->numParameters(); ++program) {
    if (d.format != "VST3" || p->parameter(program).name != "Preset") continue;
    for (int how = 0; how < 5; ++how) {
      auto q = loadPlugin(d);
      q->setAutomationRoom(8);
      q->prepare(48000.0, kBlock, 2);
      q->setParameterValue(kKnob, odd);
      std::vector<ParamEdit> edits;
      if (how != 4) { // there both wait for the same block
        block(*q);
        q->drainParameterEdits(edits);
      }
      if (how == 4) q->setParameterValue(program, q->parameter(program).maxValue);
      else q->automate(program, 1.0, 3);
      if (how == 2) q->automate(kKnob, 0.37, 7);
      block(*q);
      if (how == 0) q->automate(kKnob, 0.37, 3);
      if (how == 1) q->setParameterValue(kKnob, odd);
      if (how < 2) block(*q);
      if (how == 3) {
        q->release();
        q->prepare(48000.0, kBlock, 2);
      }
      edits.clear();
      q->drainParameterEdits(edits);
      block(*q);
      double told = -1.0;
      for (const auto& e : edits)
        if (e.index == kKnob && e.kind == ParamEdit::Kind::kValue) told = e.value;
      const double now = q->parameterValue(kKnob);
      static const char* const what[] = {"a knob automated after an automated preset stays",
                                         "and one set after it",
                                         "and one automated in the same block",
                                         "a preset automated before a restart is told after it",
                                         "a preset chosen over a knob just set is that preset"};
      check(alike(how < 3 ? turned : preset, kept(d, *q)) && std::fabs(now - (how < 3 ? odd : preset[kKnob])) < 1e-3 &&
                std::fabs(told - now) < 1e-3,
            n + what[how]);
    }
  }

  // The same with audio running beside it.
  std::atomic<bool> done{false};
  std::thread audio([&] {
    while (!done.load()) {
      block(*p);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
  });
  int right = 0;
  for (int i = 0; i < 10; ++i) {
    p->setBypassed(true);
    p->setParameterValue(kKnob, odd);
    p->loadPreset(last);
    right += alike(bypassed, kept(d, *p));
    p->setBypassed(false);
    p->setParameterValue(kKnob, odd);
    right += alike(turned, kept(d, *p));
  }
  done.store(true);
  audio.join();
  check(right == 20, n + "and while audio runs, " + std::to_string(right) + " of 20");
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
    // Named from its own folder, as somebody there types it: a name with no
    // folder in it was looked for among the system's libraries.
    if (found[0].format == "CLAP") {
      const std::filesystem::path file = std::filesystem::absolute(argv[i]), was = std::filesystem::current_path();
      std::filesystem::current_path(file.parent_path());
      const auto here = describeFile(file.filename().string());
      check(here.size() == found.size() && loadPlugin(here[0]) != nullptr, "...and by its name alone, in its own folder");
      std::filesystem::current_path(was);
    }
    if (found[0].id.find("com.sonorie.test.") == std::string::npos && loadPlugin(found[0])->numPresets() > 0)
      presets(found[0]);
    else
      one(found[0]);
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_checks > 0 && g_failures == 0 ? 0 : 1;
}
