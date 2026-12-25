// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: PluginGraph against plugins whose behaviour the test controls.
//
// graph_test drives real plugin binaries, which is the truth about loading
// and the weakest way to make a plugin do one particular thing. These nodes
// are in-memory delay lines whose latency the test can move, so a review's
// findings about the graph stay found:
//   * a node's latency moving after prepare() left a diamond misaligned, and
//     nothing said so;
//   * a block the graph refused, or any block after a wiring change, went
//     out as the dry input;
//   * SysEx was dropped on an explicit MIDI edge.
#include <sonore/graph.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

using namespace sonore;
using namespace sonore::host;

// The heap bytes handed out and not yet given back, for what the graph holds
// per node. Each block carries its size in front of it.
static std::atomic<long long> g_liveBytes{0};
static std::atomic<long long> g_blocksMade{0}; // and how many there ever were
void* operator new(std::size_t n) {
  g_blocksMade.fetch_add(1, std::memory_order_relaxed);
  void* p = std::malloc(n + 16);
  if (!p) throw std::bad_alloc();
  *static_cast<std::size_t*>(p) = n;
  g_liveBytes.fetch_add((long long) n, std::memory_order_relaxed);
  return static_cast<char*>(p) + 16;
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept {
  if (!p) return;
  char* block = static_cast<char*>(p) - 16;
  g_liveBytes.fetch_sub((long long) *reinterpret_cast<std::size_t*>(block), std::memory_order_relaxed);
  std::free(block);
}
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

/** A pure delay of `latency` samples that says so, and can be told to move. */
struct DelayNode : HostedPlugin {
  PluginDescription desc;
  HostedParam param;
  MidiBuffer produced;
  uint32_t latency = 0;
  bool restart = false;
  std::vector<std::deque<float>> lines;
  int sysexSeen = -1;
  explicit DelayNode(uint32_t lat) : latency(lat) {}
  const PluginDescription& description() const override { return desc; }
  bool isValid() const override { return true; }
  bool prepare(double, uint32_t, uint32_t ch) override {
    lines.assign(ch, std::deque<float>(latency, 0.0f));
    return true;
  }
  void release() override {}
  void reset() override {}
  void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
    sysexSeen = midi ? midi->getNumSysex() : -2;
    for (size_t c = 0; c < io.getNumChannels() && c < lines.size(); ++c) {
      float* p = io.getChannelPointer(c);
      for (size_t i = 0; i < io.getNumSamples(); ++i) {
        if (lines[c].empty()) continue;
        lines[c].push_back(p[i]);
        p[i] = lines[c].front();
        lines[c].pop_front();
      }
    }
  }
  uint32_t latencySamples() const override { return latency; }
  bool takeRestartRequest() override {
    const bool was = restart;
    restart = false;
    return was;
  }
  uint32_t tailSamples() const override { return 0; }
  bool acceptsMidi() const override { return true; }
  bool hasAudioInput() const override { return true; }
  int numParameters() const override { return 0; }
  const HostedParam& parameter(int) const override { return param; }
  double parameterValue(int) const override { return 0; }
  bool setParameterValue(int, double) override { return false; }
  std::string parameterText(int, double) const override { return {}; }
  bool saveState(std::vector<uint8_t>&) const override { return false; }
  bool loadState(const uint8_t*, size_t) override { return false; }
  const MidiBuffer& producedMidi() const override { return produced; }
  bool setBypassed(bool) override { return false; }
  bool isBypassed() const override { return false; }
  bool hasBypass() const override { return false; }
  int numPresets() const override { return 0; }
  std::string presetName(int) const override { return {}; }
  bool loadPreset(int) override { return false; }
  size_t drainParameterEdits(std::vector<ParamEdit>&) override { return 0; }
  bool hasEditor() const override { return false; }
  bool openEditor(void*) override { return false; }
  void closeEditor() override {}
  void idleEditor() override {}
  bool editorSize(uint32_t&, uint32_t&) const override { return false; }
  bool setEditorScale(double) override { return false; }
};

/** Rings at 1 for `tail` samples after its input has gone quiet. */
struct RingNode : DelayNode {
  uint32_t tail, left = 0;
  explicit RingNode(uint32_t t, uint32_t lat = 0) : DelayNode(lat), tail(t) {}
  uint32_t tailSamples() const override { return tail; }
  void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
    DelayNode::process(io, midi);
    for (size_t i = 0; i < io.getNumSamples(); ++i) {
      if (io.getChannelPointer(0)[i] != 0.0f) {
        left = tail;
      } else if (left > 0) {
        --left;
        for (size_t c = 0; c < io.getNumChannels(); ++c) io.getChannelPointer(c)[i] = 1.0f;
      }
    }
  }
};

/** A delay whose state is its delay, and which refuses any over 1000. */
struct KeptNode : DelayNode {
  KeptNode(uint32_t lat, const char* id) : DelayNode(lat) {
    desc.format = "CLAP";
    desc.id = id;
    desc.name = "Kept";
    desc.path = "/plugins/kept.clap";
  }
  std::vector<HostedBus> buses(bool) const override { return std::vector<HostedBus>(2, HostedBus{"Bus", 2}); }
  bool saveState(std::vector<uint8_t>& out) const override {
    out = {(uint8_t) latency, (uint8_t) (latency >> 8)};
    return true;
  }
  bool loadState(const uint8_t* data, size_t size) override {
    const uint32_t v = size == 2 ? data[0] + 256u * data[1] : 9999u;
    if (v > 1000) return false;
    latency = v;
    return true;
  }
};

/** Its input plus ten times its sidechain, neither late. */
struct SideNode : DelayNode {
  std::vector<float> store;
  SideNode() : DelayNode(0) {}
  std::vector<HostedBus> buses(bool input) const override {
    std::vector<HostedBus> all(1, HostedBus{"Main", 2});
    if (input) all.push_back(HostedBus{"Key", 2});
    return all;
  }
  bool prepare(double, uint32_t most, uint32_t) override {
    laySideBuses(true, 2, most);
    store.assign(2 * (size_t) most, 0.0f);
    side_[0][1].channels = {store.data(), store.data() + most};
    return true;
  }
  void process(AudioBlock<float>& io, const MidiBuffer*) override {
    beginSideBuses((uint32_t) io.getNumSamples());
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i)
        io.setSample(c, i, io.getSample(c, i) + 10.0f * side_[0][1].channels[c][i]);
    endSideBuses((uint32_t) io.getNumSamples());
  }
};

/** An impulse through the graph in blocks of `block`: where the output is
 *  non-zero, as (sample, value) pairs. */
static std::vector<std::pair<int, float>> impulse(PluginGraph& g, uint32_t block, int blocks) {
  std::vector<std::pair<int, float>> hits;
  std::vector<float> l(block), r(block);
  float* ch[2] = {l.data(), r.data()};
  for (int b = 0; b < blocks; ++b) {
    std::fill(l.begin(), l.end(), 0.0f);
    std::fill(r.begin(), r.end(), 0.0f);
    if (b == 0) l[0] = r[0] = 1.0f;
    AudioBlock<float> io(ch, 2, block);
    g.process(io);
    for (uint32_t i = 0; i < block; ++i)
      if (l[i] != 0.0f) hits.push_back({(int) (b * block + i), l[i]});
  }
  return hits;
}

static void printHits(const char* label, const std::vector<std::pair<int, float>>& hits) {
  std::printf("  ---- %s:", label);
  for (const auto& h : hits) std::printf(" [%d]=%g", h.first, h.second);
  std::printf(" ----\n");
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("graph_unit_test\n");

  // A key taken before a late plugin, and the audio after it.
  {
    PluginGraph g;
    const auto late = g.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(100)));
    const auto comp = g.addNode(std::unique_ptr<HostedPlugin>(new SideNode()));
    const bool wired = g.connect(PluginGraph::kInput, late) && g.connect(late, comp) &&
                       g.connect(PluginGraph::kInput, 0, comp, 1) &&
                       g.connect(comp, PluginGraph::kOutput) && g.prepare(48000.0, 64, 2);
    const auto hits = impulse(g, 64, 4);
    printHits("key", hits);
    check(wired && hits.size() == 1 && hits[0].first == 100 && hits[0].second == 11.0f,
          "a sidechain is lined up with the main input");
  }

  // ── A diamond: In -> A(10) -> Out, In -> B(0) -> Out ────────────────────
  PluginGraph g;
  auto* a = new DelayNode(10);
  auto* b = new DelayNode(0);
  const auto ida = g.addNode(std::unique_ptr<HostedPlugin>(a));
  const auto idb = g.addNode(std::unique_ptr<HostedPlugin>(b));
  g.connect(PluginGraph::kInput, ida);
  g.connect(PluginGraph::kInput, idb);
  g.connect(ida, PluginGraph::kOutput);
  g.connect(idb, PluginGraph::kOutput);

  {
    std::vector<float> l(64, 1.0f), r(64, 1.0f);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 64);
    g.process(io);
    check(l[0] == 0.0f && l[63] == 0.0f,
          "a graph never prepared outputs silence, not its dry input");
  }

  check(g.needsPrepare(), "an unprepared graph says it needs prepare()");
  check(g.prepare(48000.0, 64, 2), "the diamond prepares");
  check(!g.needsPrepare(), "and then says it does not");
  auto hits = impulse(g, 64, 4);
  printHits("aligned", hits);
  check(g.latencySamples() == 10 && hits.size() == 1 && hits[0].first == 10 && hits[0].second == 2.0f,
        "both branches arrive together, ten samples late, summed once");

  // ── A's latency moves after prepare(), as an oversampling switch does ───
  a->latency = 30;
  a->prepare(48000.0, 64, 2); // the node itself now delays by 30
  check(g.needsPrepare(), "a node whose latency moved makes the graph ask for prepare()");
  check(g.prepare(48000.0, 64, 2), "which realigns it");
  hits = impulse(g, 64, 4);
  printHits("after 10 -> 30", hits);
  check(g.latencySamples() == 30 && hits.size() == 1 && hits[0].first == 30 && hits[0].second == 2.0f,
        "and the branches meet again, at thirty, with the new total reported");

  // ── How long it rings ───────────────────────────────────────────────────
  {
    PluginGraph r;
    const auto echo = r.addNode(std::unique_ptr<HostedPlugin>(new RingNode(50, 10)));
    const auto room = r.addNode(std::unique_ptr<HostedPlugin>(new RingNode(70)));
    const auto beside = r.addNode(std::unique_ptr<HostedPlugin>(new RingNode(90)));
    const auto unheard = r.addNode(std::unique_ptr<HostedPlugin>(new RingNode(5000)));
    r.connect(PluginGraph::kInput, echo);
    r.connect(echo, room);
    r.connect(room, PluginGraph::kOutput);
    r.connect(PluginGraph::kInput, beside);
    r.connect(beside, PluginGraph::kOutput);
    r.connect(echo, unheard); // which goes nowhere
    check(r.tailSamples() == 0, "a graph not prepared has no tail to tell of");
    check(r.prepare(48000.0, 64, 2), "one that rings prepares");
    hits = impulse(r, 64, 8);
    const int last = hits.empty() ? -1 : (int) hits.back().first;
    char line[160];
    std::snprintf(line, sizeof(line), "it is heard for its latency and its tail, %u + %u, and no longer (%d)",
                  r.latencySamples(), r.tailSamples(), last);
    check(r.latencySamples() == 10 && r.tailSamples() == 120 && last == 130, line);
    static_cast<RingNode*>(r.node(beside))->tail = 200;
    check(r.tailSamples() == 200, "a decay turned up is in it, and the longest way out is the one that counts");
    static_cast<RingNode*>(r.node(echo))->tail = 0xFFFFFFFFu; // VST3's word for endless
    check(r.tailSamples() == PluginGraph::kEndlessTail, "one that never stops, into one that does, never stops");
    r.connectMidi(unheard, beside);
    static_cast<RingNode*>(r.node(echo))->tail = 0;
    check(r.prepare(48000.0, 64, 2) && r.tailSamples() == 5200, "what plays another is on the way out as well");
  }

  // ── Taken out and put back ──────────────────────────────────────────────
  {
    int alive = 0;
    struct Counted : RingNode {
      int& alive;
      Counted(int& a, uint32_t lat, uint32_t tail) : RingNode(tail, lat), alive(a) { ++alive; }
      ~Counted() override { --alive; }
    };
    const auto make = [&](uint32_t lat, uint32_t tail = 0) {
      return std::unique_ptr<HostedPlugin>(new Counted(alive, lat, tail));
    };
    PluginGraph r;
    const auto first = r.addNode(make(10)), middle = r.addNode(make(20, 30)), end = r.addNode(make(5));
    r.connect(PluginGraph::kInput, first);
    r.connect(first, middle);
    r.connect(middle, end);
    r.connect(end, PluginGraph::kOutput);
    r.connectMidi(first, middle);
    r.connectMidi(middle, end);
    check(r.prepare(48000.0, 64, 2) && r.latencySamples() == 35 && r.tailSamples() == 30, "a chain of three");

    std::unique_ptr<HostedPlugin> out = r.removeNode(middle);
    check(out && alive == 3 && !r.node(middle) && r.node(end) && r.size() == 3 && r.needsPrepare(),
          "the middle one is handed back, alive, and the others keep their ids");
    check(!r.removeNode(middle) && !r.removeNode(PluginGraph::kOutput) && !r.removeNode(99) && !r.connect(first, middle) &&
              !r.disconnect(first, middle) && !r.connectMidi(first, middle),
          "...and nothing can be done with its id");
    check(r.prepare(48000.0, 64, 2) && impulse(r, 64, 2).empty(), "nothing goes round it by itself");
    r.connect(first, end);
    r.setOffline(true);
    r.reset();
    check(r.prepare(48000.0, 64, 2) && !r.needsPrepare(), "its neighbours are joined");
    hits = impulse(r, 64, 2);
    check(r.latencySamples() == 15 && r.tailSamples() == 0 && hits.size() == 1 && hits[0].first == 15,
          "and are the chain, as late as the two of them");
    const auto again = r.addNode(std::move(out));
    check(again == 3 && r.node(again)->isOffline(), "put back, it is a new node");

    // The two that are left change places.
    r.disconnect(PluginGraph::kInput, first);
    check(r.disconnect(first, end) && !r.disconnect(first, end) && r.disconnect(end, PluginGraph::kOutput),
          "a connection is undone, once");
    check(r.connect(PluginGraph::kInput, end) && r.connect(end, first) && r.connect(first, PluginGraph::kOutput),
          "and what would have been a loop is not one");
    check(r.prepare(48000.0, 64, 2), "the other way about it prepares");
    hits = impulse(r, 64, 2);
    check(hits.size() == 1 && hits[0].first == 15, "...and is heard");
    r.connectMidi(first, again);
    check(!r.connectMidi(again, first) && r.disconnectMidi(first, again) && !r.disconnectMidi(first, again) &&
              r.connectMidi(again, first),
          "notes likewise");
    for (int id = 0; id < (int) r.size(); ++id) r.removeNode(id);
    check(alive == 0 && r.prepare(48000.0, 64, 2) && impulse(r, 64, 2).empty(), "with all of them gone it is silent");
    r.connect(PluginGraph::kInput, PluginGraph::kOutput);
    r.release();
    check(r.prepare(48000.0, 64, 2) && impulse(r, 64, 2).size() == 1, "or a wire");
  }

  // ── Saved with a session ────────────────────────────────────────────────
  {
    const auto kept = [](uint32_t lat, const char* id) { return std::unique_ptr<HostedPlugin>(new KeptNode(lat, id)); };
    PluginGraph r;
    const auto gone = r.addNode(kept(1, "gone"));
    const auto first = r.addNode(kept(10, "a")), middle = r.addNode(kept(300, "b")), end = r.addNode(kept(5, "c"));
    r.removeNode(gone);
    r.connect(PluginGraph::kInput, first);
    r.connect(first, middle);
    r.connect(first, 1, middle, 1);
    r.connect(middle, end);
    r.connectMidi(first, end);
    r.connect(end, PluginGraph::kOutput);
    r.setBypassed(end, true);
    std::vector<uint8_t> saved, again;
    check(r.saveState(saved) && r.saveState(again) && saved == again, "a graph is saved, and twice the same");

    // Plugins as an application finds them: by format and id, never by the
    // file the session names.
    const char* absent = "";
    int asked = 0;
    const PluginGraph::Loader load = [&](const PluginDescription& d) {
      ++asked;
      return d.format == "CLAP" && d.id != absent ? kept(0, d.id.c_str()) : nullptr;
    };
    PluginGraph::Restored restored;
    PluginGraph s;
    s.addNode(kept(77, "before"));
    check(s.loadState(saved.data(), saved.size(), load, &restored) && restored.whole() && asked == 3 && s.size() == 4 &&
              !s.node(gone) && s.node(middle)->description().id == "b" && s.needsPrepare() && s.isBypassed(end) &&
              !s.isBypassed(middle),
          "it comes back, every node with its id, in place of what was there");
    check(s.prepare(48000.0, 64, 2) && s.latencySamples() == 315, "connected as it was, with each one's state");
    hits = impulse(s, 64, 6);
    check(hits.size() == 1 && hits[0].first == 315, "...and sounds as it did");
    s.saveState(again);
    check(again == saved, "saved again it is the same bytes");

    // On a machine without the middle one.
    absent = "b";
    PluginGraph other;
    check(other.loadState(saved.data(), saved.size(), load, &restored) && !restored.whole() &&
              restored.missing.size() == 1 && restored.missing[0].id == middle &&
              restored.missing[0].description.name == "Kept" && restored.refused.empty(),
          "one that is not installed is named, and the rest is there");
    check(!other.node(middle) && other.prepare(48000.0, 64, 2) && impulse(other, 64, 6).empty(), "it is silent in its place");
    other.saveState(again);
    check(again == saved, "and a session saved there has lost nothing of it");
    check(!other.removeNode(middle) && !other.disconnect(first, middle) && other.connect(first, end) &&
              other.prepare(48000.0, 64, 2) && impulse(other, 64, 2).size() == 1,
          "until it is taken out");
    absent = "";

    // One that will not have what was saved.
    static_cast<KeptNode*>(s.node(end))->latency = 2000;
    s.saveState(again);
    check(other.loadState(again.data(), again.size(), load, &restored) && restored.refused.size() == 1 &&
              restored.refused[0] == end && restored.missing.empty() && other.node(end),
          "one that refuses its state is said to, and is there");

    // One with fewer buses than it had.
    const PluginGraph::Loader narrow = [&](const PluginDescription& d) {
      return d.id == "b" ? std::unique_ptr<HostedPlugin>(new DelayNode(0)) : load(d);
    };
    check(other.loadState(saved.data(), saved.size(), narrow, &restored) && restored.disconnected == 1 &&
              other.prepare(48000.0, 64, 2) && impulse(other, 64, 2).size() == 1,
          "a connection to a bus that is no more is left out");

    // Which plugin a session means.
    std::vector<PluginDescription> scan(3);
    scan[0].format = "VST3", scan[0].id = "b", scan[0].path = "/v/b.vst3";
    scan[1].format = scan[2].format = "CLAP", scan[1].id = scan[2].id = "b";
    scan[1].path = "/one/b.clap", scan[2].path = "/two/b.clap";
    PluginDescription wanted = scan[2];
    const bool same = findPlugin(scan, wanted) == &scan[2];
    wanted.path = "//elsewhere/evil.clap";
    const bool here = findPlugin(scan, wanted) == &scan[1];
    wanted.id = "x";
    check(same && here && !findPlugin(scan, wanted), "a plugin is found by format and id, and only among those scanned");

    // Bytes that are anything: refused with the graph as it was, or a graph.
    int refusedAll = 0, loaded = 0, wrong = 0;
    uint32_t dice = 12345;
    const auto roll = [&](uint32_t n) { return (dice = dice * 1664525u + 1013904223u) / 7u % n; };
    for (size_t cut = 0; cut < saved.size(); ++cut) {
      asked = 0;
      if (other.loadState(saved.data(), cut, load) || asked > 0) ++wrong;
    }
    PluginGraph q;
    q.connect(PluginGraph::kInput, PluginGraph::kOutput);
    for (int i = 0; i < 20000; ++i) {
      std::vector<uint8_t> bad = saved;
      for (uint32_t k = 1 + roll(3); k-- > 0;) {
        const uint8_t with[4] = {0, 1, 0xFF, (uint8_t) roll(256)};
        bad[roll((uint32_t) bad.size())] = with[roll(4)];
      }
      asked = 0;
      if (q.loadState(bad.data(), bad.size(), load)) {
        ++loaded;
        if (!q.prepare(48000.0, 64, 2)) ++wrong; // a loop would be the only reason
        impulse(q, 64, 1);
        if (!q.saveState(again) || !q.loadState(again.data(), again.size(), load)) ++wrong;
      } else {
        ++refusedAll;
        if (asked > 0) ++wrong;
      }
    }
    char line[160];
    std::snprintf(line, sizeof(line), "damaged ones are refused before a plugin is loaded, or are a graph (%d and %d, %d wrong)",
                  refusedAll, loaded, wrong);
    check(refusedAll > 1000 && loaded > 100 && wrong == 0, line);
    check(!other.loadState(nullptr, 0, load) && !other.loadState(saved.data(), saved.size(), nullptr) && other.node(end),
          "nothing at all leaves it as it was, and so does no loader");

    // A megabyte of connections, one a loop back to the start.
    std::vector<uint8_t> big = {'S', 'N', 'G', 'R'};
    const auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) big.push_back((uint8_t) (v >> (8 * i))); };
    const uint32_t many = 15000;
    const auto ring = [&](bool closed) {
      big.resize(4);
      u32(1), u32(many);
      for (uint32_t i = 0; i < many; ++i) for (int k = 0; k < 12; ++k) u32(k == 0 ? 1 : 0);
      for (uint32_t i = 0; i < many; ++i)
        u32(1), u32(i > 0 ? i - 1 : closed ? many - 1 : (uint32_t) PluginGraph::kInput), u32(0), u32(0), u32(0);
      u32(0);
    };
    ring(false);
    const bool open = other.loadState(big.data(), big.size(), load, &restored) && restored.missing.size() == many;
    ring(true);
    const auto began = std::chrono::steady_clock::now();
    const bool looped = other.loadState(big.data(), big.size(), load);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    std::snprintf(line, sizeof(line), "a loop through %u of them is found, and soon (%.3f s)", many, took);
    check(open && !looped && took < 2.0, line);
  }

  // ── Switched off, while it plays ────────────────────────────────────────
  {
    // Turns its input over, 100 samples late, so that wet, dry and out of step
    // can each be told by ear.
    struct Inverter : DelayNode {
      Inverter() : DelayNode(100) {}
      void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
        DelayNode::process(io, midi);
        for (size_t c = 0; c < io.getNumChannels(); ++c)
          for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] *= gain;
      }
      float gain = -1.0f;
    };
    PluginGraph r;
    Inverter* plugin = new Inverter;
    const auto id = r.addNode(std::unique_ptr<HostedPlugin>(plugin));
    r.connect(PluginGraph::kInput, id);
    r.connect(id, PluginGraph::kOutput);
    r.prepare(48000.0, 64, 2);
    long t = 0;
    const auto in = [](long at) { return at < 0 ? 0.0f : (float) std::sin(at * 0.013) * 0.5f; };
    // As far from the wet and from the dry as any sample is, and the steepest step.
    float fromWet = 0.0f, fromDry = 0.0f, step = 0.0f, last = 0.0f;
    const auto play = [&](int blocks) {
      fromWet = fromDry = step = 0.0f;
      for (int b = 0; b < blocks; ++b) {
        float l[64], q[64];
        for (int i = 0; i < 64; ++i) l[i] = q[i] = in(t + i);
        float* ch[2] = {l, q};
        AudioBlock<float> io(ch, 2, 64);
        r.process(io);
        for (int i = 0; i < 64; ++i, ++t) {
          fromWet = (std::max)(fromWet, std::fabs(l[i] + in(t - 100)));
          fromDry = (std::max)(fromDry, std::fabs(l[i] - in(t - 100)));
          step = (std::max)(step, std::fabs(l[i] - last));
          last = l[i];
        }
      }
    };
    play(20);
    const bool wet = fromWet == 0.0f && !r.isBypassed(id);
    check(r.setBypassed(id, true) && r.isBypassed(id) && !r.needsPrepare() && r.latencySamples() == 100,
          "a plugin with no bypass of its own is switched off as audio runs");
    play(8); // 480 samples of fade are done in these 512
    const float down = step;
    play(20);
    const bool dry = fromDry == 0.0f;
    r.setBypassed(id, false);
    play(8);
    const float up = step;
    play(20);
    char line[200];
    std::snprintf(line, sizeof(line), "what goes in comes out, to the sample, as late as the plugin is; and the plugin "
                  "again after (steepest step %.4f and %.4f, the sine's own 0.0065)", (double) down, (double) up);
    check(wet && dry && fromWet == 0.0f && down < 0.01f && up < 0.01f, line);
    r.setBypassed(id, true);
    play(3); // and back, halfway through the fade
    r.setBypassed(id, false);
    play(8); // the way back is as long as the way there was
    const float back = step;
    play(20);
    std::snprintf(line, sizeof(line), "a change of mind halfway makes no step either (%.4f)", (double) back);
    check(back < 0.01f && fromWet == 0.0f, line);
    plugin->gain = std::numeric_limits<float>::quiet_NaN();
    r.setBypassed(id, true);
    r.reset(); // which does not fade
    play(20);
    check(std::isfinite(last) && r.prepare(48000.0, 64, 2), "one that puts out no numbers is kept out altogether");
    r.setBypassed(id, false);
    plugin->gain = 1.0f;
    check(!r.setBypassed(99, true) && !r.isBypassed(99) && !r.setBypassed(PluginGraph::kInput, true), "nobody else has the switch");
  }
  {
    // Notes: an octave up, held until told otherwise, and a tail nobody hears.
    struct Octave : RingNode {
      Octave() : RingNode(500) {}
      bool hasAudioInput() const override { return false; } // an instrument besides
      void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
        for (size_t c = 0; c < io.getNumChannels(); ++c)
          for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] = 0.25f;
        produced.clear();
        if (!midi) return;
        for (const auto& e : *midi) {
          const MidiMessage m = e.getMessage();
          const int channel = m.getChannel() - 1;
          produced.addEvent(m.isNoteOn() ? MidiMessage::noteOn(channel, m.getNoteNumber() + 12, 90)
                                         : MidiMessage::noteOff(channel, m.getNoteNumber() + 12), e.samplePosition);
        }
      }
    };
    struct Ear : DelayNode {
      std::string heard;
      Ear() : DelayNode(0) {}
      void process(AudioBlock<float>&, const MidiBuffer* midi) override {
        heard.clear();
        char text[32];
        for (const auto& e : *midi) {
          const MidiMessage m = e.getMessage();
          std::snprintf(text, sizeof(text), "%s%d ", m.getChannel() != 3 ? "?" : m.isNoteOn() ? "+" : "-", m.getNoteNumber());
          heard += text;
        }
      }
    };
    PluginGraph r;
    Ear* ear = new Ear;
    const auto up = r.addNode(std::unique_ptr<HostedPlugin>(new Octave));
    const auto listener = r.addNode(std::unique_ptr<HostedPlugin>(ear));
    r.connectMidi(PluginGraph::kInput, up);
    r.connectMidi(up, listener);
    r.connect(up, PluginGraph::kOutput);
    r.prepare(48000.0, 64, 2);
    float level = 0.0f;
    const auto send = [&](std::initializer_list<int> keys) { // below zero, let go
      MidiBuffer midi;
      for (const int k : keys) midi.addEvent(k > 0 ? MidiMessage::noteOn(2, k, 100) : MidiMessage::noteOff(2, -k), 5);
      std::vector<float> l(64, 0.5f), q(64, 0.5f);
      float* ch[2] = {l.data(), q.data()};
      AudioBlock<float> io(ch, 2, 64);
      r.process(io, &midi);
      level = l[63];
      return ear->heard;
    };
    const bool on = send({60, 64}) == "+72 +76 " && send({-64}) == "-76 " && level == 0.25f && r.tailSamples() == 500;
    r.setBypassed(up, true);
    const bool off = send({67}) == "-72 +67 " && r.tailSamples() == 0;
    for (int b = 0; b < 8; ++b) send({});
    const bool silent = level == 0.0f;
    r.setBypassed(up, false);
    const bool again = send({-60}) == "-67 -72 " && send({62}) == "+74 ";
    check(on && off && again, "notes go past one that is off, and none is left hanging either way");
    check(silent, "and an instrument that is off is silent, and has no tail");
  }

  {
    // Nothing is made while audio runs, whichever way the switch goes.
    struct Still : DelayNode {
      Still() : DelayNode(100) {}
      void process(AudioBlock<float>&, const MidiBuffer*) override {}
    };
    PluginGraph r;
    const long long before = g_blocksMade.load();
    const auto a = r.addNode(std::unique_ptr<HostedPlugin>(new Still)), b = r.addNode(std::unique_ptr<HostedPlugin>(new Still));
    r.connect(PluginGraph::kInput, a);
    r.connect(a, b);
    r.connectMidi(PluginGraph::kInput, a);
    r.connectMidi(a, b);
    r.connect(b, PluginGraph::kOutput);
    r.prepare(48000.0, 64, 2);
    const long long prepared = g_blocksMade.load();
    static MidiBuffer keys;
    float l[64] = {}, q[64] = {};
    float* ch[2] = {l, q};
    AudioBlock<float> io(ch, 2, 64);
    for (int i = 0; i < 400; ++i) {
      if (i % 11 == 0) r.setBypassed(i % 2 ? a : b, i % 3 == 0);
      keys.clear();
      keys.addEvent(MidiMessage::noteOn(i % 16, i % 128, 100), i % 64);
      r.process(io, &keys);
    }
    check(prepared > before && g_blocksMade.load() == prepared, "and switching takes no memory while audio runs");
  }

  // ── Notes as late as the audio they go with ─────────────────────────────
  {
    // What a plugin hears, by the sample: its input's clicks, and its notes.
    struct Log : DelayNode {
      std::vector<std::pair<long, int>> notes, sysex;
      std::vector<long> clicks;
      long t = 0;
      Log() : DelayNode(0) {}
      void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
        const int n = (int) io.getNumSamples();
        for (int i = 0; i < n; ++i)
          if (io.getChannelPointer(0)[i] > 0.5f) clicks.push_back(t + i);
        if (midi) {
          for (const auto& e : *midi) {
            const MidiMessage m = e.getMessage();
            notes.push_back({t + e.samplePosition, m.isNoteOn() ? m.getNoteNumber() : -m.getNoteNumber()});
          }
          for (const auto* s = midi->sysexBegin(); s != midi->sysexEnd(); ++s)
            sysex.push_back({t + s->samplePosition, midi->sysexData(*s)[1]});
        }
        t += n;
      }
    };
    // Its notes as late as its audio, as a lookahead's are.
    struct LateNotes : DelayNode {
      std::deque<std::pair<long, MidiMessage>> held;
      long t = 0;
      LateNotes() : DelayNode(100) {}
      void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
        const long n = (long) io.getNumSamples();
        DelayNode::process(io, midi);
        if (midi)
          for (const auto& e : *midi) held.push_back({t + e.samplePosition + 100, e.getMessage()});
        produced.clear();
        for (; !held.empty() && held.front().first < t + n; held.pop_front())
          produced.addEvent(held.front().second, (int) (held.front().first - t));
        t += n;
      }
    };
    using Notes = std::vector<std::pair<long, int>>;
    // Blocks of 64 with a click, a note-on and a SysEx on the 10th sample of
    // the first, and the note-off on the 20th of the second.
    const auto play = [](PluginGraph& g, int blocks) {
      std::vector<long> heard;
      for (int b = 0; b < blocks; ++b) {
        std::vector<float> l(64, 0.0f), q(64, 0.0f);
        MidiBuffer midi;
        const uint8_t dump[] = {0xF0, 0x42, 0xF7};
        if (b == 0) l[10] = q[10] = 1.0f, midi.addEvent(MidiMessage::noteOn(0, 60, 100), 10), midi.addSysex(dump, 3, 10);
        if (b == 1) midi.addEvent(MidiMessage::noteOff(0, 60), 20);
        float* ch[2] = {l.data(), q.data()};
        AudioBlock<float> io(ch, 2, 64);
        g.process(io, &midi);
        for (int i = 0; i < 64; ++i)
          if (l[(size_t) i] > 0.5f) heard.push_back(b * 64 + i);
      }
      return heard;
    };
    for (const bool wired : {false, true}) {
      PluginGraph r;
      Log* log = new Log;
      const auto ahead = r.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(100)));
      const auto gate = r.addNode(std::unique_ptr<HostedPlugin>(log));
      r.connect(PluginGraph::kInput, ahead);
      r.connect(ahead, gate);
      r.connect(gate, PluginGraph::kOutput);
      if (wired) r.connectMidi(PluginGraph::kInput, gate);
      r.prepare(48000.0, 64, 2);
      play(r, 5);
      check(log->clicks == std::vector<long>{110} && log->notes == Notes{{110, 60}, {184, -60}} && log->sysex == Notes{{110, 0x42}},
            wired ? "...and so do those wired from it"
                  : "after a plugin 100 samples late, the caller's notes come with the audio they were played to");
    }
    for (const bool off : {false, true}) {
      PluginGraph r;
      Log* log = new Log;
      const auto maker = r.addNode(std::unique_ptr<HostedPlugin>(new LateNotes));
      const auto synth = r.addNode(std::unique_ptr<HostedPlugin>(log));
      r.connectMidi(PluginGraph::kInput, maker);
      r.connectMidi(maker, synth);
      r.connect(PluginGraph::kInput, synth);
      r.connect(synth, PluginGraph::kOutput);
      if (off) r.setBypassed(maker, true);
      r.prepare(48000.0, 64, 2);
      const std::vector<long> heard = play(r, 5);
      check(r.latencySamples() == 100 && heard == std::vector<long>{110} && log->notes == Notes{{110, 60}, {184, -60}},
            off ? "...and they are where they were with that plugin switched off"
                : "a plugin that gives its notes late makes what they play late, and the audio beside it waits");
    }
    {
      // Switched while a key is down, each way: let go, and not before it was struck.
      PluginGraph r;
      Log* log = new Log;
      const auto maker = r.addNode(std::unique_ptr<HostedPlugin>(new LateNotes));
      const auto synth = r.addNode(std::unique_ptr<HostedPlugin>(log));
      r.connectMidi(PluginGraph::kInput, maker);
      r.connectMidi(maker, synth);
      r.connect(synth, PluginGraph::kOutput);
      r.prepare(48000.0, 64, 2);
      r.setBypassed(maker, true);
      std::vector<float> l(64), q(64);
      float* ch[2] = {l.data(), q.data()};
      for (int b = 0; b < 8; ++b) {
        MidiBuffer midi;
        if (b == 1) midi.addEvent(MidiMessage::noteOn(0, 60, 100), 60);
        if (b == 2) r.setBypassed(maker, false);
        AudioBlock<float> io(ch, 2, 64);
        r.process(io, &midi);
      }
      // The plugin heard it too, and gives it as it comes back: the same key,
      // on the same sample as the other way's.
      int down = 0, lowest = 0;
      for (const auto& e : log->notes) lowest = (std::min)(lowest, down += e.second > 0 ? 1 : -1);
      check(log->notes.size() == 3 && log->notes[0].second == 60 && lowest == 0, "a key down as it is switched is let go after it was struck");
    }
    {
      // Far more than there is room for, on their way at once.
      PluginGraph r;
      Log* log = new Log;
      const auto ahead = r.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(48000)));
      const auto synth = r.addNode(std::unique_ptr<HostedPlugin>(log));
      r.connect(PluginGraph::kInput, ahead);
      r.connect(ahead, synth);
      r.connect(synth, PluginGraph::kOutput);
      r.prepare(48000.0, 64, 2);
      std::vector<float> l(64), q(64);
      float* ch[2] = {l.data(), q.data()};
      static MidiBuffer midi;
      std::vector<int> down(128, 0);
      for (int b = 0; b < 900; ++b) {
        midi.clear();
        if (b < 100)
          for (int i = 0; i < 64; ++i)
            midi.addEvent(i % 2 ? MidiMessage::noteOff(0, b + 1) : MidiMessage::noteOn(0, b + 1, 100), i);
        AudioBlock<float> io(ch, 2, 64);
        r.process(io, &midi);
      }
      long last = 0;
      bool inOrder = true;
      for (const auto& e : log->notes) {
        inOrder = inOrder && e.first >= last;
        last = e.first;
        down[(size_t) std::abs(e.second)] += e.second > 0 ? 1 : -1;
      }
      check(log->notes.size() == 6400 && inOrder && std::all_of(down.begin(), down.end(), [](int d) { return d == 0; }),
            "6400 notes on their way at once, and none is lost or left on");
    }
  }

  // ── Automation as late as the audio it was drawn over ───────────────────
  {
    struct Knob : DelayNode {
      HostedParam level;
      std::vector<std::pair<long, double>> heard;
      long t = 0;
      Knob() : DelayNode(0) { level.maxValue = 10.0; }
      int numParameters() const override { return 1; }
      const HostedParam& parameter(int) const override { return level; }
      bool prepare(double rate, uint32_t block, uint32_t channels) override {
        const bool ready = DelayNode::prepare(rate, block, channels);
        layAutomation();
        return ready;
      }
      void process(AudioBlock<float>& io, const MidiBuffer*) override {
        const MovesOver over{moves_};
        for (const Move& m : moves_) heard.push_back({t + (long) m.frame, spans_[0].plain(m.value)});
        t += (long) io.getNumSamples();
      }
    };
    struct Quiet : DelayNode { // late, and takes no memory for it as it runs
      Quiet() : DelayNode(100) {}
      void process(AudioBlock<float>&, const MidiBuffer*) override {}
    };
    using Heard = std::vector<std::pair<long, double>>;
    PluginGraph r;
    r.setAutomationRoom(4);
    Knob* knob = new Knob;
    const auto ahead = r.addNode(std::unique_ptr<HostedPlugin>(new Quiet));
    const auto id = r.addNode(std::unique_ptr<HostedPlugin>(knob));
    r.connect(PluginGraph::kInput, ahead);
    r.connect(ahead, id);
    r.connect(id, PluginGraph::kOutput);
    r.prepare(48000.0, 64, 2);
    std::vector<float> l(64), q(64);
    float* ch[2] = {l.data(), q.data()};
    AudioBlock<float> io(ch, 2, 64);
    const auto run = [&](int blocks) { while (blocks-- > 0) r.process(io); };
    r.automate(id, 0, 0.5, 10);
    r.automate(id, 0, 0.2, 5);
    run(4);
    check(knob->heard == Heard{{105, 2.0}, {110, 5.0}}, "a move meets the audio it was drawn over, 100 samples later");
    knob->heard.clear();
    r.automate(id, 0, 0.3, 0);
    r.reset();
    run(1);
    check(knob->heard == Heard{{256, 3.0}}, "one on its way at a jump is there after it");
    // A full load for every block, and what is on its way when they stop.
    knob->heard.clear();
    const long long made = g_blocksMade.load();
    knob->heard.reserve(4000);
    const long long reserved = g_blocksMade.load();
    for (int b = 0; b < 500; ++b) {
      for (int i = 0; i < 4; ++i) r.automate(id, 0, (b * 4 + i) / 2000.0, (uint32_t) i * 16);
      r.process(io);
    }
    run(3);
    bool each = knob->heard.size() == 2000 && reserved == made + 1 && g_blocksMade.load() == reserved;
    for (size_t i = 0; each && i < 2000; ++i)
      each = knob->heard[i].first == 320 + (long) i * 16 + 100 && std::fabs(knob->heard[i].second - (double) i / 200.0) < 1e-9;
    check(each, "2000 of them, each on its sample, and no memory asked for");
    // Smaller blocks than were prepared for, so more at once than there is
    // room to hold: some are early, and the last still counts.
    knob->heard.clear();
    AudioBlock<float> tiny(ch, 2, 4);
    for (int b = 0; b < 100; ++b) {
      for (int i = 0; i < 4; ++i) r.automate(id, 0, (b * 4 + i + 1) / 400.0, (uint32_t) i);
      r.process(tiny);
    }
    run(40);
    check(!knob->heard.empty() && std::fabs(knob->heard.back().second - 10.0) < 1e-9, "more than it can hold, and it ends where it was sent");
  }

  // ── Taken out during an export ──────────────────────────────────────────
  {
    PluginGraph r;
    const auto id = r.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(0)));
    r.setOffline(true);
    std::unique_ptr<HostedPlugin> out = r.removeNode(id);
    const bool left = out && !out->isOffline();
    r.setOffline(false);
    const auto back = r.addNode(std::move(out));
    std::unique_ptr<HostedPlugin> own(new DelayNode(0));
    own->setOffline(true); // by the application, which the graph has no say in
    const auto kept = r.addNode(std::move(own));
    check(left && !r.node(back)->isOffline() && r.node(kept)->isOffline(),
          "one taken out during an export and put back after it plays live again");
  }

  // ── A sidechain nothing feeds any more ──────────────────────────────────
  {
    struct Keyed : SideNode {
      bool used() const { return busWanted(true, 1); }
    };
    PluginGraph r;
    Keyed* keyed = new Keyed;
    const auto one = r.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(0)));
    const auto two = r.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(0)));
    const auto comp = r.addNode(std::unique_ptr<HostedPlugin>(keyed));
    r.connect(PluginGraph::kInput, one);
    r.connect(PluginGraph::kInput, two);
    r.connect(PluginGraph::kInput, comp);
    r.connect(one, 0, comp, 1);
    r.connect(two, 0, comp, 1);
    r.connect(comp, PluginGraph::kOutput);
    const bool both = r.prepare(48000.0, 64, 2) && impulse(r, 64, 1)[0].second == 21.0f && keyed->used();
    r.removeNode(one);
    const bool half = r.prepare(48000.0, 64, 2) && impulse(r, 64, 1)[0].second == 11.0f && keyed->used();
    r.disconnect(two, 0, comp, 1);
    const bool none = r.prepare(48000.0, 64, 2) && impulse(r, 64, 1)[0].second == 1.0f && !keyed->used();
    check(both && half && none, "a sidechain is in use for as long as something is connected to it");
  }

  // ── A node asking to be restarted ───────────────────────────────────────
  b->restart = true;
  check(g.needsPrepare(), "a node that asks to be restarted makes the graph ask too");
  check(g.needsPrepare(), "and the request stays until prepare() runs");
  g.prepare(48000.0, 64, 2);
  check(!g.needsPrepare(), "prepare() answers it");

  // ── A block longer than prepare() allowed ───────────────────────────────
  g.reset();
  hits = impulse(g, 200, 2); // 200 > 64: run as 64 + 64 + 64 + 8
  printHits("200-frame blocks", hits);
  check(hits.size() == 1 && hits[0].first == 30 && hits[0].second == 2.0f,
        "a 200-frame block into a 64-frame graph is processed in slices, not sent out dry");

  // ── A wiring change unprepares: silence until prepared again ────────────
  auto* c = new DelayNode(0);
  const auto idc = g.addNode(std::unique_ptr<HostedPlugin>(c));
  g.connect(PluginGraph::kInput, idc);
  {
    std::vector<float> l(64, 1.0f), r(64, 1.0f);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 64);
    g.process(io);
    check(l[0] == 0.0f && l[63] == 0.0f, "after a wiring change, silence rather than the dry input");
  }

  // ── SysEx on an explicit MIDI edge ──────────────────────────────────────
  check(g.connectMidi(PluginGraph::kInput, idc), "a MIDI edge from the input to a node");
  g.prepare(48000.0, 64, 2);
  {
    MidiBuffer midi;
    const uint8_t sysex[] = {0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7};
    midi.addSysex(sysex, sizeof(sysex), 5);
    midi.addEvent(MidiMessage::noteOn(0, 60, 100), 3);
    std::vector<float> l(64), r(64);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 64);
    g.process(io, &midi);
    check(c->sysexSeen == 1 && a->sysexSeen == 1,
          "the wired node gets the SysEx as the unwired ones do");
  }

  // ── A node that reports a latency no plugin has ─────────────────────────
  //
  // A latency is the plugin's word, a uint32 it may fill with anything: -1
  // for "not known yet", an uninitialised field. The graph sized every early
  // branch's delay line from it, so 0xFFFFFFFF in a diamond asked for a
  // 4-billion-sample line per channel -- 32 GB committed before prepare()
  // threw std::bad_alloc into the host -- and two nodes of 2^31 in a row
  // summed to a latency of 0. Each is held to PluginGraph::kMaxLatency, the
  // total too, and stays held: the same lie at the next needsPrepare() is
  // not news.
  {
    struct Liar : DelayNode {
      uint32_t reported;
      explicit Liar(uint32_t r) : DelayNode(0), reported(r) {}
      uint32_t latencySamples() const override { return reported; }
    };
    for (const uint32_t lie : {0xFFFFFFFFu, 0x80000000u}) {
      PluginGraph h;
      const auto il = h.addNode(std::unique_ptr<HostedPlugin>(new Liar(lie)));
      const auto ip = h.addNode(std::unique_ptr<HostedPlugin>(new DelayNode(0)));
      const auto iq = h.addNode(std::unique_ptr<HostedPlugin>(new Liar(lie)));
      h.connect(PluginGraph::kInput, il);
      h.connect(il, iq); // two in a row: their sum must not wrap either
      h.connect(PluginGraph::kInput, ip);
      h.connect(iq, PluginGraph::kOutput);
      h.connect(ip, PluginGraph::kOutput);
      bool threw = false, prepared = false;
      try {
        prepared = h.prepare(48000.0, 64, 2);
      } catch (const std::exception&) {
        threw = true;
      }
      char line[200];
      std::snprintf(line, sizeof(line), "two nodes reporting %u samples each prepare%s, and the "
                    "graph reports %u", lie, threw ? " -- NO, it threw" : "", h.latencySamples());
      check(!threw && prepared && h.latencySamples() == PluginGraph::kMaxLatency, line);
      check(!threw && !h.needsPrepare(), "...and is not asked to prepare again for the same lie");
    }
  }

  // ── The caller's notes at the edges of an over-long block ───────────────
  //
  // A MidiBuffer can hold an event at or past the end of its block, or
  // before its start, and every format here clamps such an event into the
  // block rather than lose it -- so a block that fits is heard whole. Run
  // in slices, the graph handed each slice the events inside it and no
  // others: a note-off at frame 256 of a 256-frame block, past every slice,
  // was dropped, and the note it ended held on for good.
  {
    struct NoteCounter : DelayNode {
      int notesOn = 0, notesOff = 0, outside = 0;
      NoteCounter() : DelayNode(0) {}
      void process(AudioBlock<float>& io, const MidiBuffer* midi) override {
        if (midi)
          for (const auto& e : *midi) {
            if (e.getMessage().isNoteOn()) ++notesOn;
            if (e.getMessage().isNoteOff()) ++notesOff;
            if (e.samplePosition < 0 || e.samplePosition >= (int) io.getNumSamples()) ++outside;
          }
        DelayNode::process(io, midi);
      }
    };
    PluginGraph h;
    auto* counter = new NoteCounter();
    const auto id = h.addNode(std::unique_ptr<HostedPlugin>(counter));
    h.connect(PluginGraph::kInput, id);
    h.connect(id, PluginGraph::kOutput);
    h.prepare(48000.0, 64, 2);
    MidiBuffer midi;
    midi.addEvent(MidiMessage::noteOn(0, 60, 100), -3); // before the block
    midi.addEvent(MidiMessage::noteOn(0, 64, 100), 100);
    midi.addEvent(MidiMessage::noteOff(0, 64), 256); // at its end
    midi.addEvent(MidiMessage::noteOff(0, 60), 300); // past it
    std::vector<float> l(256), r(256);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 256); // four slices of 64
    h.process(io, &midi);
    char line[200];
    std::snprintf(line, sizeof(line), "a 256-frame block in slices hands on every note, those at "
                  "its edges included (%d on, %d off, of 2 and 2; %d outside their slice)",
                  counter->notesOn, counter->notesOff, counter->outside);
    check(counter->notesOn == 2 && counter->notesOff == 2 && counter->outside == 0, line);
  }

  // ── What the graph itself holds per node ────────────────────────────────
  //
  // A rack of 50 effects, input to each and each to the output, prepared for
  // 512 frames of stereo: the graph's own bytes, the nodes made beforehand
  // (their prepare's few hundred bytes are counted). Each node's 4 KB buffer
  // is what it needs. It held 28 KB a node: an 18 KB MidiBuffer in every
  // one, for MIDI edges none of them had, and the vector's spare room
  // multiplied it. Now a node with a MIDI edge has one, and the SysEx check
  // above runs through it.
  {
    constexpr int kNodes = 50;
    std::vector<std::unique_ptr<HostedPlugin>> made;
    for (int i = 0; i < kNodes; ++i) made.push_back(std::unique_ptr<HostedPlugin>(new DelayNode(0)));
    const long long before = g_liveBytes.load();
    long long held = 0;
    {
      PluginGraph rack;
      for (auto& p : made) {
        const auto id = rack.addNode(std::move(p));
        rack.connect(PluginGraph::kInput, id);
        rack.connect(id, PluginGraph::kOutput);
      }
      rack.prepare(48000.0, 512, 2);
      held = g_liveBytes.load() - before;
    }
    char line[200];
    std::snprintf(line, sizeof(line), "the graph holds %lld bytes a node for a rack of %d at 512 frames "
                  "(at most 8192)", held / kNodes, kNodes);
    check(held > 0 && held / kNodes <= 8192, line);
  }

  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
