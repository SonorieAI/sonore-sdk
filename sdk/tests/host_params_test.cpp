// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: sonore/host.h finds a reported parameter without scanning.
//
// Each parameter event a plugin emits names the parameter by the plugin's own
// id, and the host turns that into a position in its list -- on the audio
// thread, inside process(). Done by scanning the list, the cost of one event
// grows with the parameter count, and a preset load that reports every
// parameter costs the square of it in one block.
//
// The fixture file holds two plugins alike but for their size, 250 and 4000
// parameters, each reporting all of them every block with scattered ids. The
// test checks every report names the right parameter, then compares what one
// event costs in each: a scan makes the large one about sixteen times dearer
// per event, a hashed lookup the same.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <string>
#include <vector>

#include <sonore/host.h>

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

/** Nanoseconds per reported parameter for one plugin of the fixture, after
 *  checking every report in a block arrives naming the parameter it should. */
static double perEventNs(const std::vector<sonore::host::PluginDescription>& found, const char* id,
                         int expectedCount) {
  const sonore::host::PluginDescription* description = nullptr;
  for (const auto& d : found)
    if (d.id == id) description = &d;
  char line[200];
  std::snprintf(line, sizeof(line), "%s is described", id);
  check(description != nullptr, line);
  if (!description) return 0.0;

  auto plugin = sonore::host::loadPlugin(*description);
  std::snprintf(line, sizeof(line), "...loads, with its %d parameters", expectedCount);
  check(plugin != nullptr && plugin->numParameters() == expectedCount, line);
  if (!plugin) return 0.0;
  check(plugin->prepare(48000.0, 128, 2), "...and prepares");

  std::vector<float> l(128, 0.0f), r(128, 0.0f);
  float* ch[2] = {l.data(), r.data()};
  std::vector<sonore::host::ParamEdit> edits;
  edits.reserve((size_t) expectedCount);

  sonore::AudioBlock<float> warm(ch, 2, 128);
  plugin->process(warm, nullptr);
  plugin->drainParameterEdits(edits);
  int wrong = 0;
  for (const auto& e : edits)
    if (e.kind != sonore::host::ParamEdit::Kind::kValue || e.index != (int) e.value) ++wrong;
  std::snprintf(line, sizeof(line), "...every one of a block's %zu reports names its own parameter "
                "(%d did not)", edits.size(), wrong);
  check(edits.size() == (size_t) expectedCount && wrong == 0, line);

  double best = 1e9;
  for (int round = 0; round < 7; ++round) {
    edits.clear();
    sonore::AudioBlock<float> io(ch, 2, 128);
    const auto t0 = std::chrono::steady_clock::now();
    plugin->process(io, nullptr);
    best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    plugin->drainParameterEdits(edits);
  }
  plugin->release();
  return best * 1e9 / (double) expectedCount;
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::printf("usage: host_params_test <SonoreParamsFixture.clap>\n");
    return 2;
  }
  std::printf("── CLAP parameter reports, by id: %s ──\n", argv[1]);

  const auto found = sonore::host::describeFile(argv[1]);
  check(found.size() == 7, "the seven fixture plugins are described");

  const double smallNs = perEventNs(found, "com.sonorie.test.params.small", 250);
  const double largeNs = perEventNs(found, "com.sonorie.test.params.large", 4000);

  char line[200];
  std::snprintf(line, sizeof(line), "one report costs about the same with 4000 parameters as with "
                "250 (%.1f ns vs %.1f ns, %.1fx)", largeNs, smallNs,
                smallNs > 0.0 ? largeNs / smallNs : 0.0);
  check(smallNs > 0.0 && largeNs < 4.0 * smallNs, line);

  // What a plugin reported before a state was loaded is not news after it: an
  // application that reads the values it loaded and then the reports had the
  // old ones.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.small") d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    if (plugin) plugin->prepare(48000.0, 128, 2);
    std::vector<float> l(128, 0.0f), r(128, 0.0f);
    float* ch[2] = {l.data(), r.data()};
    sonore::AudioBlock<float> io(ch, 2, 128);
    if (plugin) plugin->process(io, nullptr);
    std::vector<uint8_t> state;
    std::vector<sonore::host::ParamEdit> edits;
    const bool loaded = plugin && plugin->saveState(state) && plugin->loadState(state.data(), state.size());
    if (plugin) plugin->drainParameterEdits(edits);
    check(loaded && edits.empty(), "what was reported before a state is loaded is not reported after it");
  }

  // A name, a module and a value's text are arrays the plugin fills, and a
  // plugin that copies a string as long as the array -- strncpy does --
  // leaves no terminator. The host read each to the first zero byte: a
  // name ran on into the module after it, and a module, the struct's last
  // string, ran off the end of the struct into the host's stack.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.unterminated") d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    check(plugin != nullptr && plugin->numParameters() == 3,
          "the plugin with unterminated strings loads, with its three parameters");
    if (plugin && plugin->numParameters() == 3) {
      const std::string name = plugin->parameter(0).name;
      std::snprintf(line, sizeof(line), "a 256-byte name with no terminator is those 256 bytes "
                    "(%zu read)", name.size());
      check(name == std::string(256, 'N'), line);
      const std::string module = plugin->parameter(1).module;
      std::snprintf(line, sizeof(line), "...a 1024-byte module is those 1024 bytes (%zu read)",
                    module.size());
      check(module == std::string(1024, 'M'), line);
      const std::string text = plugin->parameterText(0, 0.5);
      std::snprintf(line, sizeof(line), "...and a value's text filling its buffer stops at the "
                    "buffer's end (%zu read)", text.size());
      check(!text.empty() && text.size() <= 128 && text == std::string(text.size(), 'T'), line);
    }
  }

  // A count is the plugin's word too. One that says 4,294,967,295 -- a
  // field it never set -- had the host reserve a HostedParam for each, and
  // loadPlugin() threw std::bad_alloc into the caller.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.garbage-count") d = &candidate;
    bool threw = false;
    int count = -1;
    const auto t0 = std::chrono::steady_clock::now();
    try {
      auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
      count = plugin ? plugin->numParameters() : -1;
    } catch (const std::exception&) {
      threw = true;
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::snprintf(line, sizeof(line), "a plugin claiming 4294967295 parameters loads with the %d "
                  "it has, in %.2f s%s", count, secs, threw ? " -- NO, loadPlugin() threw" : "");
    check(!threw && count == 3 && secs < 5.0, line);
  }

  // A parameter list that changes. An edit names a parameter by its place
  // in the list, and a block's edits wait in a queue for the caller's next
  // drain. A state loaded in between that takes the plugin from 250
  // parameters to 10 -- CLAP_PARAM_RESCAN_ALL, while it is inactive -- left
  // the queue naming places 10 to 249, handed out after the list was 10
  // long: a caller doing parameter(e.index) read past the end of it.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.shrinks") d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    const bool ready = plugin && plugin->numParameters() == 250 && plugin->prepare(48000.0, 128, 2);
    check(ready, "the plugin whose list shrinks loads with 250 parameters and prepares");
    if (ready) {
      std::vector<float> l(128, 0.0f), r(128, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 128);
      plugin->process(io, nullptr); // 250 edits waiting
      plugin->release();
      std::vector<uint8_t> blob;
      const bool loaded = plugin->saveState(blob) && plugin->loadState(blob.data(), blob.size());
      std::vector<sonore::host::ParamEdit> edits;
      plugin->drainParameterEdits(edits);
      size_t outside = 0;
      for (const auto& e : edits)
        if (e.index < 0 || e.index >= plugin->numParameters()) ++outside;
      std::snprintf(line, sizeof(line), "after a state takes it to %d parameters, no edit drained "
                    "names a place past them (%zu of %zu did)", plugin->numParameters(), outside,
                    edits.size());
      check(loaded && plugin->numParameters() == 10 && outside == 0, line);
      check(plugin->takeParameterInfoChanged() && !plugin->takeParameterInfoChanged(),
            "...and the caller is told, once, that the list was read again");
    }
  }

  // The list changed inside deactivate(), where CLAP has a plugin do it. What
  // the caller had set and no block had taken goes by place too: to the same
  // parameter in its new one, and not at all for one that is gone.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.sheds") d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    const bool ready = plugin && plugin->numParameters() == 250 && plugin->prepare(48000.0, 64, 2);
    if (ready) {
      plugin->setParameterValue(3, 0.5);
      plugin->setParameterValue(200, 0.5);
      plugin->release();
    }
    std::snprintf(line, sizeof(line), "a list changed inside deactivate() is read again (%d parameters)",
                  ready ? plugin->numParameters() : -1);
    check(ready && plugin->numParameters() == 10 && plugin->parameter(6).name == "Param 3", line);
    check(ready && !plugin->takeRestartRequest(), "...and what it says of its latency there asks for no restart");
    if (ready && plugin->prepare(48000.0, 64, 2)) {
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
      int others = 0;
      for (int i = 0; i < plugin->numParameters(); ++i) others += i != 6 && plugin->parameterValue(i) != 0.0;
      std::snprintf(line, sizeof(line), "...and what was set before it reaches the same parameter in its "
                    "new place (%.2f, %d others moved)", plugin->parameterValue(6), others);
      check(plugin->parameterValue(6) == 0.5 && others == 0, line);
    }
  }

  // The plugin moves a value of its own and has them all read again, in the same
  // moment as the caller sets another. The plugin has not heard that one yet, and
  // the value from before it was handed out as an edit: the caller's knob went
  // back, and nothing ever put it right.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.sheds") d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    const bool ready = plugin && plugin->prepare(48000.0, 64, 2);
    std::vector<sonore::host::ParamEdit> edits;
    if (ready) {
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->setParameterValue(0, 0.25);
      plugin->setParameterValue(2, 1.0); // its button
      plugin->process(io, nullptr);
      plugin->setParameterValue(0, 0.6);
      plugin->drainParameterEdits(edits);
      plugin->process(io, nullptr);
      plugin->drainParameterEdits(edits);
    }
    double own = -1.0;
    int stale = 0;
    for (const auto& e : edits) {
      if (e.index == 1) own = e.value;
      if (e.index == 0 && e.value != 0.6) ++stale;
    }
    std::snprintf(line, sizeof(line), "values read again at the plugin's word have its own (%.2f), and not the "
                  "old one of a parameter just set (%d did)", own, stale);
    check(ready && own == 0.9 && stale == 0 && plugin->parameterValue(0) == 0.6, line);
  }

  // New names for the same parameters, while the plugin runs: rescan(INFO).
  // Only VALUES and ALL were heard, and the list kept the names it loaded with.
  {
    const sonore::host::PluginDescription* d = nullptr;
    for (const auto& candidate : found)
      if (candidate.id == "com.sonorie.test.params.renames") d = &candidate;
    auto plugin = d ? sonore::host::loadPlugin(*d) : nullptr;
    const bool ready = plugin && plugin->prepare(48000.0, 64, 2) && !plugin->takeParameterInfoChanged();
    check(ready && plugin->numParameters() == 3 && plugin->parameter(0).name == "Param 0",
          "the plugin that renames its parameters loads, with nothing new to say");
    const auto flagged = [&plugin] {
      const auto &a = plugin->parameter(0), &b = plugin->parameter(1), &c = plugin->parameter(2);
      return a.automatable && !a.hidden && !b.automatable && !b.hidden && !b.readOnly && c.automatable && c.hidden;
    };
    check(ready && flagged(), "...one of them not to be automated, one not to be shown");
    if (ready) {
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
      const bool told = plugin->takeParameterInfoChanged();
      const bool again = plugin->takeParameterInfoChanged();
      std::snprintf(line, sizeof(line), "renamed while it runs, they have their new names and group "
                    "(\"%s\" in \"%s\"), and the caller is told once",
                    plugin->parameter(2).name.c_str(), plugin->parameter(2).module.c_str());
      check(told && !again && plugin->numParameters() == 3 && plugin->parameter(2).name == "Cutoff 2" &&
                plugin->parameter(2).module == "Filter", line);
      check(!plugin->parameter(2).hidden && !plugin->parameter(1).automatable, "...the hidden one is to be shown now");
      check(!plugin->takeRestartRequest(), "...with no restart asked for: it applies at once");
    }
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE HOST PARAMS PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
