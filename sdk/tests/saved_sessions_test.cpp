// SPDX-License-Identifier: Apache-2.0
// A project saved with an earlier release opens in this one as it was.
//
// The bytes in tests/sessions are what the example plugins of that release
// really saved. Every other test of the state format writes its old blobs with
// today's code, which cannot notice that today's code has a wrong idea of
// yesterday's. Here a parameter whose id moved, a range that changed under a
// stored value, or a version that is no longer read shows up as what it is to
// a user: the project opens and the knobs are somewhere else.
//
//   saved_sessions_test <plugin folder> <sessions.txt>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <sonore/host.h>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

struct Saved {
  std::string file;
  struct Value {
    uint32_t id;
    double value;
    std::string name;
  };
  std::vector<Value> values;
  std::vector<uint8_t> state;
};

static std::vector<Saved> read(const char* path) {
  std::vector<Saved> all;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream words(line);
    words.imbue(std::locale::classic());
    std::string kind;
    words >> kind;
    if (kind == "session") {
      all.emplace_back();
      words >> all.back().file;
    } else if (kind == "param" && !all.empty()) {
      Saved::Value v{};
      words >> v.id >> v.value >> std::ws;
      std::getline(words, v.name);
      all.back().values.push_back(v);
    } else if (kind == "state" && !all.empty()) {
      std::string hex;
      words >> hex;
      for (size_t i = 0; i + 1 < hex.size(); i += 2)
        all.back().state.push_back((uint8_t) std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16));
    }
  }
  return all;
}

static std::unique_ptr<host::HostedPlugin> opened(const host::PluginDescription& d, const std::vector<uint8_t>& state) {
  std::unique_ptr<host::HostedPlugin> p = host::loadPlugin(d);
  if (!p || !p->isValid() || !p->prepare(48000.0, 256) || !p->loadState(state.data(), state.size())) return nullptr;
  std::vector<float> l(256), r(256);
  float* channels[2] = {l.data(), r.data()};
  for (int b = 0; b < 4; ++b) {
    AudioBlock<float> io(channels, 2, 256);
    p->process(io);
  }
  return p;
}

/** What is not as it was saved; empty when everything is. */
static std::string wrong(const host::HostedPlugin& p, const Saved& s) {
  std::string out;
  for (const Saved::Value& v : s.values) {
    int at = -1;
    for (int i = 0; i < p.numParameters() && at < 0; ++i)
      if (p.parameter(i).id == v.id) at = i;
    char text[200];
    if (at < 0) {
      std::snprintf(text, sizeof(text), " [%s is gone]", v.name.c_str());
      out += text;
      continue;
    }
    const host::HostedParam& q = p.parameter(at);
    const double now = p.parameterValue(at);
    // Closer than a step of the 32-bit float it was stored in, both ways.
    if (std::fabs(now - v.value) > 1e-5 * (std::max)(1e-3, q.maxValue - q.minValue)) {
      std::snprintf(text, sizeof(text), " [%s was %g, is %g]", v.name.c_str(), v.value, now);
      out += text;
    }
  }
  return out;
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 3) {
    std::printf("usage: saved_sessions_test <plugin folder> <sessions.txt>\n");
    return 2;
  }
  std::printf("-- projects saved with an earlier release\n");
  const std::vector<Saved> all = read(argv[2]);
  check(all.size() >= 36, "the saved sessions are here: " + std::to_string(all.size()));
  for (const Saved& s : all) {
    const std::vector<host::PluginDescription> found = host::describeFile(std::string(argv[1]) + "/" + s.file);
    if (found.empty() || s.values.empty() || s.state.empty()) {
      check(false, s.file + " and its session can be read");
      continue;
    }
    const std::unique_ptr<host::HostedPlugin> p = opened(found[0], s.state);
    if (!p) {
      check(false, s.file + " opens it");
      continue;
    }
    std::string bad = wrong(*p, s);
    check(bad.empty(), s.file + " opens it with all " + std::to_string(s.values.size()) + " values as saved" + bad);
    std::vector<uint8_t> saved;
    const std::unique_ptr<host::HostedPlugin> again = p->saveState(saved) ? opened(found[0], saved) : nullptr;
    bad = again ? wrong(*again, s) : std::string(" [not opened]");
    check(bad.empty(), "...and so does the project saved again" + bad);
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
