// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a graph of hosted plugins.
//
// host.h loads one plugin. This wires several together: a chain, a parallel
// split, a diamond, whatever an application's routing needs: a processor
// graph.
//
// The part that makes it more than a for-loop is DELAY COMPENSATION. A plugin
// that oversamples or looks ahead answers late and says so. Put one on a
// parallel branch and the two branches no longer line up, and summing them is
// a comb filter: the exact failure this SDK has been measuring in individual
// plugins for weeks, one level up. So the graph works out how late every node
// is, and delays the branches that are early until they agree.
//
// WHAT IS HERE:
//
//   Arbitrary routing between nodes, cycles refused, and TWO kinds of edge.
//   Audio edges carry a stream. MIDI edges carry notes, which is what lets an
//   arpeggiator drive a synth, the canonical reason to want a graph at all,
//   and something a single edge type cannot express, because the arpeggiator
//   produces no audio and the synth consumes none.
//
//   A node with no MIDI edge into it receives whatever MIDI the CALLER passed
//   to process(), which keeps the simple case simple: a rack of effects fed by
//   a keyboard needs no MIDI wiring at all.
//
// WHAT IS NOT:
//
//   Per-edge channel mapping. An edge carries the whole stream; a graph that
//   needs channel 3 of one node on channel 1 of another wants a matrix, and
//   pretending an edge can do it would be a silent truncation.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "audio.h"
#include "host.h"

namespace sonore {
namespace host {

/**
 * Plugins as nodes, audio as edges.
 *
 * Two endpoints exist without being added: kInput is where the caller's audio
 * enters and kOutput is where it leaves. A graph with no path between them is
 * legal and silent, which is what an empty rack should be.
 */
class PluginGraph {
public:
  /** A node's place in the graph: 0, 1, 2... in the order addNode() made
   *  them, or one of the three values below. */
  using NodeId = int;
  static constexpr NodeId kInput = -1;   ///< The caller's audio, and its MIDI, coming in.
  static constexpr NodeId kOutput = -2;  ///< Where the graph's audio leaves; a source for nothing.
  static constexpr NodeId kInvalid = -3; ///< What addNode() returns for a null plugin.

  /** The most delay the graph compensates, in samples: for one node, and end
   *  to end. 2^22 is 87 s at 48 kHz and 22 s at 192 kHz, past any lookahead
   *  a plugin has. A latency is the plugin's word -- a uint32 it may fill
   *  with -1 for "not known yet" -- and each early branch's delay line was
   *  sized from it: 0xFFFFFFFF asked for 16 GB a channel, and two of 2^31 in
   *  a row summed to 0. Past this a node is taken at this, and the branches
   *  meet as late as this. */
  static constexpr uint32_t kMaxLatency = 1u << 22;

  /** Empty: no nodes, and no path from kInput to kOutput, so silent. */
  PluginGraph() = default;
  PluginGraph(const PluginGraph&) = delete;            ///< Not copyable: it owns its plugins.
  PluginGraph& operator=(const PluginGraph&) = delete; ///< Not copyable: it owns its plugins.

  /** Take ownership of a plugin and give it a place in the graph. The id is
   *  stable: it is this plugin's for as long as the graph lives, and nobody
   *  else's after removeNode(), because a graph that renumbers under an
   *  application's feet is a graph whose stored routing goes stale. */
  NodeId addNode(std::unique_ptr<HostedPlugin> plugin) {
    if (!plugin) return kInvalid;
    // Built in place rather than braced: Node has grown fields since this was
    // written, and an aggregate initialiser is a list that silently means
    // something different every time one is added.
    nodes_.emplace_back();
    nodes_.back().plugin = std::move(plugin);
    nodes_.back().dry.reset(new Dry());
    if (offline_) nodes_.back().plugin->setOffline(true);
    if (automationRoom_ > 0) nodes_.back().plugin->setAutomationRoom(automationRoom_);
    prepared_ = false;
    return (NodeId) (nodes_.size() - 1);
  }

  /** [main-thread, audio stopped] Take a plugin out of the graph, with every
   *  connection to and from it, and hand it back: to be kept for an undo, put
   *  in again or let go. Null for an endpoint or an id that has none.
   *
   *  Null too for one a session had and this machine has not
   *  (Restored::Missing), which is forgotten by this.
   *
   *  Nothing is joined up in its place, since only the caller knows what was
   *  meant to go round it: in a chain, connect() its neighbours. The other ids
   *  stay as they are. Then update() or prepare(), as after any change of the
   *  wiring. What
   *  setOffline() gave the plugin does not go with it. */
  std::unique_ptr<HostedPlugin> removeNode(NodeId id) {
    if (!known(id)) return nullptr;
    // One connection at a time, so that a sidechain it fed is let go of.
    for (size_t to = 0; to <= nodes_.size(); ++to) {
      std::vector<Edge>& sources = to < nodes_.size() ? nodes_[to].sources : outputSources_;
      const NodeId target = to < nodes_.size() ? (NodeId) to : kOutput;
      for (size_t e = sources.size(); e-- > 0;)
        if (sources[e].from == id || target == id)
          disconnect(sources[e].from, sources[e].fromBus, target, sources[e].toBus);
    }
    for (Node& n : nodes_) {
      const auto gone = std::remove(n.midiSources.begin(), n.midiSources.end(), id);
      if (gone == n.midiSources.end()) continue;
      n.midiSources.erase(gone, n.midiSources.end());
      otherNotes(n);
    }
    std::unique_ptr<HostedPlugin> plugin = std::move(nodes_[(size_t) id].plugin);
    nodes_[(size_t) id] = Node();
    prepared_ = false;
    // The graph's export is not the plugin's: taken out during one and put
    // back after it, by an undo, it went on playing live as if offline.
    if (plugin && offline_) plugin->setOffline(false);
    if (plugin) plugin->readyFor_ = 0; // it still holds the notes it was playing
    if (plugin) plugin->graphRoom_ = 0;
    return plugin;
  }

  /** [main-thread] HostedPlugin::setOffline(), to every plugin in the graph and
   *  every one added later: the export is not in real time. Holds from the next
   *  prepare() on. */
  void setOffline(bool offline) {
    offline_ = offline;
    for (Node& n : nodes_)
      if (n.plugin) n.plugin->setOffline(offline);
  }

  /** How many nodes addNode() has made, those taken out again included, so
   *  that ids run from 0 to one less; the endpoints are not counted. */
  size_t size() const { return nodes_.size(); }
  /** The plugin at `id`, still owned by the graph, for its parameters, state
   *  and editor; null for an endpoint, an id out of range or one taken out. */
  HostedPlugin* node(NodeId id) {
    return valid(id) ? nodes_[(size_t) id].plugin.get() : nullptr;
  }

  /** [main-thread] HostedPlugin::setAutomationRoom(), for every plugin in the
   *  graph and every one added later: this many calls of automate() to each,
   *  before each block. Holds from the next prepare() on.
   *
   *  It holds behind any latency for blocks of 16 samples or more, or of the
   *  prepared size where that is less. The memory for what is on its way is
   *  taken in prepare(), for 262,144 moves to one plugin at the most: 256 a
   *  block, in blocks of 64 at 48 kHz, over more than a second of latency. */
  void setAutomationRoom(uint32_t points) {
    automationRoom_ = points < 65536u ? points : 65536u;
    for (Node& n : nodes_)
      if (n.plugin) n.plugin->setAutomationRoom(automationRoom_);
  }
  /** [audio-thread] HostedPlugin::automate(), by the graph's own clock: from
   *  sample `frame` of the NEXT process() call's block. Behind a plugin that
   *  is late the move waits as long, and meets the audio it was drawn over.
   *  None is dropped by a prepare() or a reset() in between: the parameter is
   *  there by the first block after it. Past the room there is, see
   *  setAutomationRoom(), the oldest on its way is not dropped either, but
   *  goes early.
   *
   *  False for an id that has no plugin, one that will not take it (see
   *  HostedPlugin::acceptsAutomation()), a number that is none, or a graph
   *  that is not prepared. */
  bool automate(NodeId id, int index, double normalised, uint32_t frame) {
    if (!prepared_ || !valid(id) || !(normalised == normalised)) return false;
    Node& n = nodes_[(size_t) id];
    if (!n.plugin->acceptsAutomation(index) || n.moves.capacity() == 0) return false;
    if (n.moves.size() >= n.moves.capacity()) { // the oldest goes early
      n.plugin->automate(n.moves.front().index, n.moves.front().value, 0);
      n.moves.erase(n.moves.begin());
    }
    const uint64_t at = clock_ + frame + n.latencyIn;
    auto before = n.moves.end();
    while (before != n.moves.begin() && (before - 1)->at > at) --before;
    n.moves.insert(before, Automated{at, index, normalised});
    return true;
  }

  /** [any thread] Switch a plugin off, or on again, while audio runs. False
   *  for an id that has none.
   *
   *  It is the graph's own switch and any plugin has it, one with no bypass of
   *  its own too. What goes into the plugin's main input comes out instead, as
   *  late as the plugin is, so nothing in the graph moves; one way fades into
   *  the other over ten milliseconds. An instrument is silent, and so are its
   *  other outputs and an effect's. Notes wired out of it are those wired in,
   *  and any it was holding are let go.
   *
   *  The plugin goes on running, unheard: it is in step with the song when it
   *  comes back, and costs what it did. */
  bool setBypassed(NodeId id, bool bypassed) {
    if (!known(id)) return false;
    nodes_[(size_t) id].dry->wanted.store(bypassed, std::memory_order_relaxed);
    return true;
  }
  /** [any thread] What setBypassed() was last given; false to begin with. */
  bool isBypassed(NodeId id) const {
    return known(id) && nodes_[(size_t) id].dry->wanted.load(std::memory_order_relaxed);
  }

  /** Route one node's emitted NOTES into another's input.
   *
   *  Separate from audio because the two do not travel together: an
   *  arpeggiator produces notes and no audio, a synth consumes notes and
   *  produces audio, and a graph with one edge type can express neither
   *  connection honestly.
   *
   *  Ordering follows the AUDIO topology. A MIDI edge that ran against it
   *  would need the graph sorted twice and reconciled, and every arrangement
   *  worth building has the note source upstream anyway -- so a MIDI edge from
   *  a node that runs later is refused rather than silently delivering last
   *  block's notes. */
  bool connectMidi(NodeId from, NodeId to) {
    if (!valid(from) && from != kInput) return false;
    if (!valid(to)) return false;
    if (from == to) return false;
    // Same rule as an audio edge: a loop would either hang the sort or deliver
    // last block's notes forever.
    if (wouldCycle(from, to)) return false;
    std::vector<NodeId>& sources = nodes_[(size_t) to].midiSources;
    for (NodeId existing : sources)
      if (existing == from) return true;
    sources.push_back(from);
    otherNotes(nodes_[(size_t) to]);
    prepared_ = false;
    return true;
  }

  /** Route one node's output into another's input.
   *
   *  Refused if it would close a cycle. A graph that ate its own tail would
   *  either hang or, worse, produce whatever the previous block left in the
   *  buffers -- feedback nobody asked for and nobody can find. */
  bool connect(NodeId from, NodeId to) { return connect(from, 0, to, 0); }

  /** The same between any two buses, numbered as HostedPlugin::buses() has
   *  them: input bus 1 of a compressor is, as a rule, its sidechain.
   *
   *  The plugins hear at the next prepare() that these are in use. What
   *  reaches a sidechain is lined up with what reaches the main input, as any
   *  two branches are. Refused also when there is no such bus; kInput and
   *  kOutput have the main one only. */
  bool connect(NodeId from, uint32_t fromBus, NodeId to, uint32_t toBus) {
    if (!endpointOrNode(from) || !endpointOrNode(to)) return false;
    if (from == to) return false;
    if (to == kInput || from == kOutput) return false; // the endpoints have a direction
    if (wouldCycle(from, to)) return false;

    // Bus 0 is not asked about: a plugin without so much as an input may be
    // connected to, and hears nothing.
    if (fromBus > 0 && (!valid(from) || !node(from)->setBusActive(false, fromBus, true))) return false;
    if (toBus > 0 && (!valid(to) || !node(to)->setBusActive(true, toBus, true))) return false;

    std::vector<Edge>& sources = (to == kOutput) ? outputSources_ : nodes_[(size_t) to].sources;
    for (const Edge& e : sources) // already there; connecting twice is not an error
      if (e.from == from && e.fromBus == fromBus && e.toBus == toBus) return true;
    Edge edge;
    edge.from = from;
    edge.fromBus = fromBus;
    edge.toBus = toBus;
    sources.push_back(std::move(edge));
    prepared_ = false;
    return true;
  }

  /** [main-thread, audio stopped] Undo connect(): the main output of `from`
   *  no longer goes to the main input of `to`. False when it did not. Then
   *  update() or prepare(). Two plugins change places by undoing what is around them and
   *  connecting it the other way: a loop is only what is connected now. */
  bool disconnect(NodeId from, NodeId to) { return disconnect(from, 0, to, 0); }
  /** The same between any two buses. A plugin whose sidechain or extra output
   *  nothing is connected to any more hears at the next prepare() that it is
   *  not in use. */
  bool disconnect(NodeId from, uint32_t fromBus, NodeId to, uint32_t toBus) {
    if (to != kOutput && !known(to)) return false;
    std::vector<Edge>& sources = (to == kOutput) ? outputSources_ : nodes_[(size_t) to].sources;
    const auto at = std::find_if(sources.begin(), sources.end(), [&](const Edge& e) {
      return e.from == from && e.fromBus == fromBus && e.toBus == toBus;
    });
    if (at == sources.end()) return false;
    sources.erase(at);
    prepared_ = false;
    if (toBus > 0 && valid(to) && std::none_of(sources.begin(), sources.end(), [&](const Edge& e) { return e.toBus == toBus; }))
      node(to)->setBusActive(true, toBus, false);
    if (fromBus > 0 && valid(from)) {
      const auto reads = [&](const std::vector<Edge>& edges) {
        return std::any_of(edges.begin(), edges.end(),
                           [&](const Edge& e) { return e.from == from && e.fromBus == fromBus; });
      };
      if (!reads(outputSources_) && std::none_of(nodes_.begin(), nodes_.end(), [&](const Node& n) { return reads(n.sources); }))
        node(from)->setBusActive(false, fromBus, false);
    }
    return true;
  }
  /** [main-thread, audio stopped] Undo connectMidi(). False when the notes of
   *  one did not go to the other. A node left with none hears the caller's
   *  again. */
  bool disconnectMidi(NodeId from, NodeId to) {
    if (!known(to)) return false;
    std::vector<NodeId>& sources = nodes_[(size_t) to].midiSources;
    const auto at = std::find(sources.begin(), sources.end(), from);
    if (at == sources.end()) return false;
    sources.erase(at);
    otherNotes(nodes_[(size_t) to]);
    prepared_ = false;
    return true;
  }

  // ── Saved with a session ──────────────────────────────────────────────────

  /** Makes the plugin a session describes, or null: given to loadState(). */
  using Loader = std::function<std::unique_ptr<HostedPlugin>(const PluginDescription& saved)>;

  /** What of a session did not come back as it was. */
  struct Restored {
    /** A plugin that is not here. Its place, its connections and its state are
     *  kept, and saved again: opened where it is installed, the session is
     *  whole. Until then it is silent. */
    struct Missing {
      NodeId id = kInvalid;
      PluginDescription description;
    };
    std::vector<Missing> missing;
    /** A plugin that is here and would not take the state saved for it: an
     *  older version than the session was saved with, as a rule. It is in its
     *  place as it was loaded, and the next saveState() writes what it has
     *  then. This is the last of what was saved for it, so keep `state`, or
     *  ask before the session is saved over. Where the plugin will have it,
     *  node(id)->loadState() puts it back.
     *
     *  An LV2 plugin is given the part of its state that is no port in
     *  prepare() only, and is not listed for refusing that. */
    struct Refused {
      NodeId id = kInvalid;
      PluginDescription description; ///< As saved, its version included.
      std::vector<uint8_t> state;
    };
    std::vector<Refused> refused;
    /** A connection left out, and out of the next saveState() too: the plugin
     *  of today has not got the bus. As it was given to connect(). */
    struct Connection {
      NodeId from = kInvalid;
      uint32_t fromBus = 0;
      NodeId to = kInvalid;
      uint32_t toBus = 0;
    };
    std::vector<Connection> disconnected;
    /** All of it came back. */
    bool whole() const { return missing.empty() && refused.empty() && disconnected.empty(); }
  };

  /** [main-thread] The whole graph into `out`, which is cleared first: which
   *  plugins, how they are connected, which are switched off, and each one's
   *  saveState(). False when a
   *  plugin had no state to give; the rest is written all the same. The rate,
   *  the block size and what setOffline() was given are not in it. */
  bool saveState(std::vector<uint8_t>& out) const {
    out.clear();
    bool all = true;
    out.insert(out.end(), kStateMark, kStateMark + 4);
    put(out, kStateVersion);
    put(out, (uint32_t) nodes_.size());
    std::vector<uint8_t> state;
    for (size_t i = 0; i < nodes_.size(); ++i) {
      const Node& n = nodes_[i];
      put(out, known((NodeId) i) ? 1u : 0u); // a place given up is kept empty: ids are places
      if (!known((NodeId) i)) continue;
      const PluginDescription& d = n.plugin ? n.plugin->description() : n.lost->description;
      for (const std::string* s : {&d.format, &d.id, &d.path, &d.name, &d.vendor, &d.version, &d.features})
        put(out, s->data(), s->size());
      put(out, d.isInstrument ? 1u : 0u);
      bool has = false;
      if (n.plugin) has = n.plugin->saveState(state);
      else if ((has = n.lost->hasState)) state = n.lost->state;
      if (!has) state.clear();
      if (!has && n.plugin) all = false;
      put(out, has ? 1u : 0u);
      put(out, state.data(), state.size());
      put(out, isBypassed((NodeId) i) ? 1u : 0u);
    }
    const auto putEdges = [&out](const std::vector<Edge>& edges) {
      put(out, (uint32_t) edges.size());
      for (const Edge& e : edges) {
        put(out, (uint32_t) e.from);
        put(out, e.fromBus);
        put(out, e.toBus);
      }
    };
    for (const Node& n : nodes_) {
      putEdges(n.sources);
      put(out, (uint32_t) n.midiSources.size());
      for (const NodeId from : n.midiSources) put(out, (uint32_t) from);
    }
    putEdges(outputSources_);
    return all;
  }

  /** [main-thread, audio stopped] What saveState() wrote, in place of what the
   *  graph has; then prepare(). Every node has the id it had.
   *
   *  `load` makes each plugin, and is not optional. A session may be somebody
   *  else's, and the file it names for a plugin is not one to run for being
   *  named: look it up among those the user's own scan found, and load that.
   *
   *      graph.loadState(data, size, [&](const PluginDescription& saved) {
   *        const PluginDescription* here = findPlugin(cache.plugins(), saved);
   *        return here ? loadPlugin(*here) : nullptr;
   *      }, &restored);
   *
   *  False, with the graph as it was and nothing loaded, for bytes that are not
   *  a graph. A plugin that is not here, or will not have its state, is no
   *  reason to refuse the rest: `restored` says which, and has the state that
   *  was refused. The graph keeps that no longer. */
  bool loadState(const uint8_t* data, size_t size, const Loader& load, Restored* restored = nullptr) {
    if (restored) *restored = Restored();
    // Read whole and wired up with nothing in it, before a plugin is loaded.
    PluginGraph fresh;
    if (!load || !fresh.readState(data, size)) return false;
    Restored report;
    for (size_t i = 0; i < fresh.nodes_.size(); ++i) {
      Node& n = fresh.nodes_[i];
      if (!n.lost) continue;
      n.plugin = load(n.lost->description);
      if (!n.plugin) {
        report.missing.push_back({(NodeId) i, n.lost->description});
        continue;
      }
      if (offline_) n.plugin->setOffline(true);
      if (automationRoom_ > 0) n.plugin->setAutomationRoom(automationRoom_);
      if (n.lost->hasState && !n.plugin->loadState(n.lost->state.data(), n.lost->state.size()))
        report.refused.push_back({(NodeId) i, std::move(n.lost->description), std::move(n.lost->state)});
      n.lost.reset();
    }
    // The buses besides the main ones, once there is a plugin to have them.
    const auto open = [&](std::vector<Edge>& edges, NodeId id) {
      const Node* to = id == kOutput ? nullptr : &fresh.nodes_[(size_t) id];
      for (size_t e = edges.size(); e-- > 0;) {
        Node* from = fresh.valid(edges[e].from) ? &fresh.nodes_[(size_t) edges[e].from] : nullptr;
        if ((edges[e].fromBus == 0 || !from || from->plugin->setBusActive(false, edges[e].fromBus, true)) &&
            (edges[e].toBus == 0 || !to->plugin || to->plugin->setBusActive(true, edges[e].toBus, true)))
          continue;
        report.disconnected.push_back({edges[e].from, edges[e].fromBus, id, edges[e].toBus});
        edges.erase(edges.begin() + (ptrdiff_t) e);
      }
    };
    for (size_t i = 0; i < fresh.nodes_.size(); ++i) open(fresh.nodes_[i].sources, (NodeId) i);
    open(fresh.outputSources_, kOutput);

    nodes_.swap(fresh.nodes_);
    outputSources_.swap(fresh.outputSources_);
    order_.clear();
    outputLatency_ = 0;
    prepared_ = restartPending_ = false;
    if (restored) *restored = std::move(report);
    return true;
  }

  /** Total delay from the graph's input to its output, which the APPLICATION
   *  must report onwards if it is itself a plugin. As of the last prepare(). */
  uint32_t latencySamples() const { return outputLatency_; }

  /** What tailSamples() answers when a plugin on the way out never stops. */
  static constexpr uint32_t kEndlessTail = 0x7FFFFFFFu;
  /** [main-thread] How long the graph keeps sounding after its input stops,
   *  in samples, on top of latencySamples(): what an export renders past the
   *  end. An echo into a reverb rings for the two together, since the reverb
   *  hears the echo out, and of several ways to the output it is the longest.
   *  kEndlessTail when one never stops, so cap it; 0 before prepare(). One
   *  that is switched off adds nothing.
   *
   *  The plugins are asked each time, so a decay turned up is in it. */
  uint32_t tailSamples() const {
    if (!prepared_) return 0;
    std::vector<uint32_t> tails(nodes_.size(), 0);
    const auto longest = [&](const std::vector<Edge>& sources) {
      uint32_t most = 0;
      for (const Edge& e : sources)
        if (valid(e.from)) most = (std::max)(most, tails[(size_t) e.from]);
      return most;
    };
    for (NodeId id : order_) {
      const Node& n = nodes_[(size_t) id];
      uint32_t before = longest(n.sources);
      // The last note of an arpeggiator is as late as its last echo.
      for (NodeId s : n.midiSources)
        if (valid(s)) before = (std::max)(before, tails[(size_t) s]);
      const uint32_t own = isBypassed(id) ? 0 : n.plugin->tailSamples();
      tails[(size_t) id] = (uint32_t) (std::min)((uint64_t) before + own, (uint64_t) kEndlessTail);
    }
    return longest(outputSources_);
  }

  /**
   * [main-thread] Does the graph need prepare() again before it is right?
   *
   * True after a wiring change, when a node asked to be restarted, and when a
   * node's latency is no longer the one its branches were aligned for. The
   * latency was read in prepare() and nowhere else, so a plugin whose
   * oversampling switch moved it left a diamond misaligned -- a comb filter --
   * with latencySamples() still reporting the old total. Nothing here can
   * realign while audio runs (the delay lines are sized for the old answer),
   * so the owner is told, and calls update() or prepare() with the audio
   * stopped, as a host restarts a plugin. Sticky until then.
   */
  bool needsPrepare() {
    for (Node& n : nodes_) {
      if (!n.plugin) continue;
      if (n.plugin->takeRestartRequest()) {
        n.plugin->readyFor_ = 0;
        restartPending_ = true;
      }
      if (prepared_ && heldLatency(*n.plugin) != n.ownLatency) restartPending_ = true;
    }
    return !prepared_ || restartPending_;
  }

  /** [main-thread, audio stopped] Sort the nodes, prepare every plugin at
   *  this rate, block size and channel count (held to 1 to 8), work out the delay
   *  compensation and size every buffer. False, and the graph left
   *  unprepared so process() outputs silence, when the wiring has a cycle or
   *  a plugin refuses to prepare. */
  bool prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels = 2) {
    // Unprepared until every step below has succeeded. The block size and
    // channel count change first, but the buffers are only re-sized at the
    // end -- so a RE-prepare refused halfway (one plugin will not run at the
    // new size) used to leave the previous prepare's flag standing, and
    // process() then walked the old buffers at the new stride: 1024-frame
    // channels in a buffer allocated for two of 512, past the end even at the
    // old block size.
    prepared_ = false;
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    maxBlock_ = maxBlockSize > 0 ? maxBlockSize : 1;
    channels_ = numChannels > 0 ? (numChannels > 8 ? 8 : numChannels) : 1;

    // A cycle -- through audio edges, MIDI edges, or a mixture -- leaves nodes
    // the sort can never reach, and it says so by producing fewer than there
    // are.
    if (!topologicalOrder()) return false;

    // One number for each prepare() of any graph, so that a plugin from
    // another graph is not taken for one of this one's.
    static std::atomic<uint64_t> made{0};
    generation_ = made.fetch_add(1, std::memory_order_relaxed) + 1;
    emptyLines();
    for (Node& n : nodes_) {
      n.fresh = true;
      if (n.plugin && !prepareOne(*n.plugin, sampleRate)) return false;
    }
    settle();
    return true;
  }

  /** [main-thread, audio stopped] Take up a change of the wiring, a restart a
   *  plugin asked for or a latency that moved, as prepare() does and at what
   *  that was last given, with every plugin that need not be prepared again
   *  left as it is: an effect added to a chain, and the notes held through it
   *  sound on and the reverb behind it rings out. prepare() silences them all.
   *
   *  Prepared are those that are new, asked for it or had a bus switched on or
   *  off; and those whose notes come from elsewhere now, or from one that is
   *  prepared, since the end of a note they hold would not reach them.
   *
   *  Where the change makes something later the audio waits, silent, for as
   *  long; where earlier, it skips. A plugin goes in without a click when it is
   *  switched off with setBypassed() before this and on after it, and comes
   *  out without one when it was switched off ten milliseconds before.
   *
   *  False before the first prepare(), or when a plugin refuses, with silence
   *  until one of the two succeeds. */
  bool update() {
    if (generation_ == 0) return false;
    prepared_ = false;
    if (!topologicalOrder()) return false;
    for (const NodeId id : order_) {
      Node& n = nodes_[(size_t) id];
      if (n.plugin->takeRestartRequest()) n.plugin->readyFor_ = 0;
      for (const NodeId from : n.midiSources)
        if (valid(from) && nodes_[(size_t) from].fresh) otherNotes(n);
      if (n.plugin->readyFor_ == generation_) continue;
      n.fresh = true;
      if (!prepareOne(*n.plugin, sampleRate_)) return false;
    }
    settle();
    return true;
  }

  /** [main-thread, while audio runs too] Prepare a plugin that is not in the
   *  graph yet as update() would, which then finds it done: the audio stands
   *  still for the wiring and not for the plugin's loading of its samples.
   *  Switch on the buses it will use first, with HostedPlugin::setBusActive().
   *  False before the first prepare(), or when the plugin refuses. */
  bool prepareFor(HostedPlugin& plugin) const {
    if (generation_ == 0) return false;
    plugin.setOffline(offline_);
    if (automationRoom_ > 0) plugin.setAutomationRoom(automationRoom_);
    return prepareOne(plugin, sampleRate_);
  }

  /** [main-thread, audio stopped] Release every plugin. The graph is
   *  unprepared afterwards, and outputs silence until prepare(). */
  void release() {
    for (Node& n : nodes_) {
      if (!n.plugin) continue;
      n.plugin->release();
      n.plugin->readyFor_ = 0;
    }
    emptyLines();
    prepared_ = false;
  }

  /** Reset every plugin and clear the delay lines, for a jump in the
   *  timeline. With audio stopped, or from the thread that calls process(),
   *  as HostedPlugin::reset() asks. */
  void reset() {
    for (Node& n : nodes_)
      if (n.plugin) n.plugin->reset();
    const auto clear = [](std::vector<Edge>& edges) {
      for (Edge& e : edges) {
        for (auto& channel : e.held) std::fill(channel.begin(), channel.end(), 0.0f);
        e.write = 0;
      }
    };
    for (Node& n : nodes_) clear(n.sources);
    clear(outputSources_);
    pastCount_ = 0; // nor is anything of the song before the jump on its way
    for (Node& n : nodes_) {
      if (n.plugin) n.dry->clear();
      if (n.lateNotes) n.lateNotes->clear();
      for (Automated& m : n.moves) m.at = clock_;
    }
  }

  /**
   * Run one block through the whole graph.
   *
   * Allocates nothing: every buffer was sized in prepare(). `io` is read and
   * written, so a caller can put the graph anywhere it would put one plugin.
   *
   * A graph that is not prepared -- never, or not since its wiring changed --
   * outputs SILENCE. It returned with `io` untouched, which sent the dry,
   * uncompensated input out as if it were the graph's answer. A block longer
   * than prepare() allowed is run in slices of at most that size, each with
   * the MIDI inside it, rather than refused the same way.
   */
  void process(AudioBlock<float>& io, const MidiBuffer* midi = nullptr) {
    const uint32_t frames = (uint32_t) io.getNumSamples();
    if (!prepared_) {
      for (size_t c = 0; c < io.getNumChannels(); ++c)
        std::memset(io.getChannelPointer(c), 0, frames * sizeof(float));
      return;
    }
    if (frames <= maxBlock_) {
      processSlice(io, midi);
      return;
    }
    constexpr size_t kMaxIo = 32;
    const size_t nch = io.getNumChannels();
    for (size_t c = kMaxIo; c < nch; ++c) // past what a slice can carry: silent
      std::memset(io.getChannelPointer(c), 0, frames * sizeof(float));
    float* pointers[kMaxIo];
    for (uint32_t start = 0; start < frames; start += maxBlock_) {
      const uint32_t n = (frames - start) < maxBlock_ ? (frames - start) : maxBlock_;
      for (size_t c = 0; c < nch && c < kMaxIo; ++c) pointers[c] = io.getChannelPointer(c) + start;
      AudioBlock<float> slice(pointers, nch < kMaxIo ? nch : kMaxIo, n);
      const MidiBuffer* notes = nullptr;
      if (midi) {
        // An event before the block or at or past its end is taken as on its
        // first or last frame, as every format here takes one in a block that
        // fits. Sliced by its own position, it fell in no slice and was lost:
        // a note-off at the block's end, and the note held on for good.
        const int last = (int) frames - 1;
        auto at = [last](int position) { return position < 0 ? 0 : (position > last ? last : position); };
        sliceMidi_.clear();
        for (const auto& e : *midi) {
          const int p = at(e.samplePosition);
          if (p >= (int) start && p < (int) (start + n))
            sliceMidi_.addEvent(e.getMessage(), p - (int) start);
        }
        for (const auto* s = midi->sysexBegin(); s != midi->sysexEnd(); ++s) {
          const int p = at(s->samplePosition);
          if (p >= (int) start && p < (int) (start + n))
            sliceMidi_.addSysex(midi->sysexData(*s), s->length, p - (int) start);
        }
        notes = &sliceMidi_;
      }
      processSlice(slice, notes);
    }
  }

  /** [audio-thread, or with audio stopped] Where the song is at the start of
   *  the NEXT process() call, for every plugin in the graph, on the terms of
   *  HostedPlugin::setTransport(). One behind a plugin with latency is told
   *  the time of the music that reaches it, which is that much earlier than
   *  the music going in: the turn of a loop, another tempo, a stop and a
   *  start reach it when their audio does. That is for blocks of 16 samples or
   *  more, or of the prepared size where that is less, and 8,192 of them back;
   *  behind more latency the song is taken to have run on evenly before that.
   *  Never called, the plugins are left as they are. */
  void setTransport(const TransportInfo& transport) {
    transport_ = transport;
    transportdetail::complete(transport_);
    hasTransport_ = true;
  }

private:
  void processSlice(AudioBlock<float>& io, const MidiBuffer* midi) {
    const uint32_t frames = (uint32_t) io.getNumSamples();
    if (frames == 0) return;
    TransportInfo song;
    if (hasTransport_) {
      song = transport_;
      if (!past_.empty()) {
        past_[pastNext_] = Past{clock_, song};
        pastNext_ = (pastNext_ + 1) % past_.size();
        pastCount_ = (std::min)(pastCount_ + 1, past_.size());
      }
      transportdetail::advance(transport_, (double) frames / sampleRate_);
    }

    // The graph's input, copied once so a node that rewrites its buffer in
    // place cannot corrupt what a sibling branch has yet to read.
    const uint32_t ioChannels = (uint32_t) io.getNumChannels();
    for (uint32_t c = 0; c < channels_; ++c) {
      float* dst = channelOf(inputBuffer_, c);
      if (c < ioChannels) std::memcpy(dst, io.getChannelPointer(c), frames * sizeof(float));
      else std::memset(dst, 0, frames * sizeof(float));
    }

    for (NodeId id : order_) {
      Node& n = nodes_[(size_t) id];
      float* pointers[8];
      for (uint32_t c = 0; c < channels_; ++c) pointers[c] = channelOf(n.buffer, c);
      // Straight into the node's own buffer, which no source of its own can
      // be: it was gathered into the mix buffer and copied across.
      gather(n.sources, 0, pointers, frames);
      for (const uint32_t bus : n.sideInputs) {
        float* side[8];
        for (uint32_t c = 0; c < channels_; ++c) side[c] = channelOf(mixBuffer_, c);
        gather(n.sources, bus, side, frames);
        n.plugin->feedBus(bus, AudioBlock<float>(side, channels_, frames));
      }

      // Notes: from upstream nodes where they were wired, and from the caller
      // where they were not. A node wired to a note source must NOT also hear
      // the caller's keyboard, or every arpeggiated pattern plays alongside
      // the raw notes that produced it.
      const MidiBuffer* notes = midi;
      if (n.lateNotes) {
        gatherLate(n, midi, frames);
        notes = n.midiIn.get();
      } else if (!n.midiSources.empty()) {
        MidiBuffer& in = *n.midiIn; // made by allocate() for every node with a source
        in.clear();
        for (NodeId src : n.midiSources) {
          // Made by allocate() for every node a wire leaves.
          const MidiBuffer* from =
              (src == kInput) ? midi : (valid(src) ? nodes_[(size_t) src].dry->notesOut.get() : nullptr);
          if (from) addAll(in, *from);
        }
        notes = &in;
      }

      if (hasTransport_) n.plugin->setTransport(n.latencyIn > 0 ? songBefore(n.latencyIn) : song);
      Dry& dry = *n.dry;
      const bool off = dry.wanted.load(std::memory_order_relaxed);
      // The sidechains have taken what was in the mix buffer.
      const bool heard = off || dry.mix > 0.0f;
      if (heard || dry.samples > 0) holdBack(dry, pointers, frames);
      // One it has no room for waits, and those behind it.
      size_t moved = 0;
      for (; moved < n.moves.size() && n.moves[moved].at < clock_ + frames; ++moved) {
        const Automated& m = n.moves[moved];
        if (!n.plugin->automate(m.index, m.value, m.at > clock_ ? (uint32_t) (m.at - clock_) : 0) &&
            n.plugin->acceptsAutomation(m.index))
          break;
      }
      if (moved > 0) n.moves.erase(n.moves.begin(), n.moves.begin() + (ptrdiff_t) moved);
      AudioBlock<float> block(pointers, channels_, frames);
      n.plugin->process(block, notes);
      for (SideOutput& side : n.sideOutputs) keep(n.plugin->busOutput(side.bus), side, frames);
      if (heard) {
        const float from = dry.mix;
        for (uint32_t c = 0; c < channels_; ++c)
          dry.mix = blend(pointers[c], dry.hasInput ? channelOf(mixBuffer_, c) : nullptr, from, off, frames);
        for (SideOutput& side : n.sideOutputs)
          for (uint32_t c = 0; c < channels_; ++c) blend(channelOf(side.buffer, c), nullptr, from, off, frames);
      }
      if (dry.notesOut) passNotes(dry, off, notes, n.plugin->producedMidi());
    }

    clock_ += frames;

    float* summed[8];
    for (uint32_t c = 0; c < channels_; ++c) summed[c] = channelOf(mixBuffer_, c);
    gather(outputSources_, 0, summed, frames);
    for (uint32_t c = 0; c < ioChannels; ++c) {
      float* dst = io.getChannelPointer(c);
      if (c < channels_) std::memcpy(dst, summed[c], frames * sizeof(float));
      else std::memset(dst, 0, frames * sizeof(float));
    }
  }

  /** Where the song was at the start of a block, by clock_. */
  struct Past {
    uint64_t at = 0;
    TransportInfo song;
  };
  /** The one `blocks` ago, 1 the block that runs. */
  const Past& past(size_t blocks) const { return past_[(pastNext_ + past_.size() - blocks) % past_.size()]; }
  /** Where the song was `late` samples ago, as the caller had it then. Worked
   *  out from where it is now, it was before the loop at every turn of it.
   *  Longer ago than is kept, the song is taken to have run on until then. */
  TransportInfo songBefore(uint32_t late) const {
    size_t first = 1, last = pastCount_; // the newest that is as old, or the oldest
    while (first < last) {
      const size_t middle = first + (last - first) / 2;
      if (past(middle).at + late <= clock_) last = middle;
      else first = middle + 1;
    }
    const Past& p = past(first);
    TransportInfo song = p.song;
    transportdetail::advance(song, ((double) (clock_ - p.at) - (double) late) / sampleRate_);
    return song;
  }

  /** What a node gives while it is switched off, and how far it is. */
  struct Dry {
    std::atomic<bool> wanted{false};
    bool hasInput = false;  ///< Its dry signal is its input; an instrument's is silence.
    float mix = 0.0f;       ///< 0 the plugin, 1 the dry signal, and what is between in a fade.
    uint32_t samples = 0;   ///< The plugin's latency, which the dry signal has as well.
    uint32_t write = 0;     ///< Where the next sample goes in each ring.
    std::vector<std::vector<float>> held; ///< One ring per channel, kept up while it is on too.
    /** For a node whose notes go somewhere: this block's, the keys that are
     *  down after it, the channels whose pedal is, and whose notes they are. */
    std::unique_ptr<MidiBuffer> notesOut;
    std::bitset<16 * 128> keys;
    std::bitset<16> pedals;
    bool notesDry = false;
    int letGo = 0; ///< How many of notesOut's first are the other way's, let go.

    /** From nothing: after prepare(), or a jump. No fade from what was. */
    void clear() {
      for (auto& channel : held) std::fill(channel.begin(), channel.end(), 0.0f);
      write = 0;
      mix = wanted.load(std::memory_order_relaxed) ? 1.0f : 0.0f;
    }
  };

  /** What goes into a node, into the mix buffer as late as the plugin is. */
  void holdBack(Dry& dry, float* const* in, uint32_t frames) {
    uint32_t w = dry.write;
    for (uint32_t c = 0; c < channels_; ++c) {
      float* out = channelOf(mixBuffer_, c);
      if (dry.samples == 0) {
        std::memcpy(out, in[c], frames * sizeof(float));
        continue;
      }
      float* ring = dry.held[c].data();
      w = dry.write;
      for (uint32_t i = 0; i < frames;) {
        const uint32_t run = (std::min)(frames - i, dry.samples - w);
        std::memcpy(out + i, ring + w, run * sizeof(float));
        std::memcpy(ring + w, in[c] + i, run * sizeof(float));
        i += run;
        w = w + run == dry.samples ? 0 : w + run;
      }
    }
    dry.write = w;
  }

  /** `wet` on its way to `dry`, null for silence, or back, from `mix`. Returns
   *  where that is after the block. */
  float blend(float* wet, const float* dry, float mix, bool toDry, uint32_t frames) const {
    const float end = toDry ? 1.0f : 0.0f;
    uint32_t i = 0;
    for (; i < frames && mix != end; ++i) {
      mix = toDry ? (std::min)(mix + fadeStep_, 1.0f) : (std::max)(mix - fadeStep_, 0.0f);
      wet[i] += mix * ((dry ? dry[i] : 0.0f) - wet[i]);
    }
    if (!toDry || i == frames) return mix;
    // Copied rather than mixed: what the plugin puts out is not there at all,
    // and need not be a number.
    if (dry) std::memcpy(wet + i, dry + i, (frames - i) * sizeof(float));
    else std::memset(wet + i, 0, (frames - i) * sizeof(float));
    return mix;
  }

  static void addAll(MidiBuffer& to, const MidiBuffer& from) {
    for (const auto& e : from) to.addEvent(e.getMessage(), e.samplePosition);
    // SysEx too: an explicitly wired node lost every SysEx message the
    // same source gave an unwired one.
    for (const auto* s = from.sysexBegin(); s != from.sysexEnd(); ++s)
      to.addSysex(from.sysexData(*s), s->length, s->samplePosition);
  }

  /** The notes a node gives this block: the plugin's, or those it was given.
   *  Whoever hears them hears of only one of the two, so on a change what the
   *  other was holding is let go. It would never have been. */
  static void passNotes(Dry& dry, bool off, const MidiBuffer* in, const MidiBuffer& made) {
    MidiBuffer& out = *dry.notesOut;
    out.clear();
    dry.letGo = 0;
    if (off != dry.notesDry) {
      dry.notesDry = off;
      for (int channel = 0; channel < 16; ++channel)
        if (dry.pedals[(size_t) channel]) out.addEvent(MidiMessage::controlChange(channel, 64, 0), 0);
      for (size_t k = 0; dry.keys.any() && k < dry.keys.size(); ++k)
        if (dry.keys[k]) out.addEvent(MidiMessage::noteOff((int) (k / 128), (int) (k % 128)), 0);
      dry.keys.reset();
      dry.pedals.reset();
      dry.letGo = out.getNumEvents();
    }
    const MidiBuffer* const heard = off ? in : &made;
    if (!heard) return;
    addAll(out, *heard);
    for (const auto& e : *heard) {
      const MidiMessage m = e.getMessage();
      const size_t channel = (size_t) m.getRawStatus() & 15; // from 0, as the makers of messages count
      if (m.isNoteOn()) dry.keys.set(channel * 128 + (size_t) m.getNoteNumber());
      else if (m.isNoteOff()) dry.keys.reset(channel * 128 + (size_t) m.getNoteNumber());
      else if (m.isController() && m.getControllerNumber() == 64) dry.pedals[channel] = m.getControllerValue() >= 64;
      else if (m.isController() && (m.getControllerNumber() == 120 || m.getControllerNumber() >= 123))
        for (size_t k = 0; k < 128; ++k) dry.keys.reset(channel * 128 + k);
    }
  }

  /** Notes on their way to a node whose input is later than they are. Room is
   *  made at prepare(). When there is none left the oldest goes at once, early:
   *  a note-off left out is a note that never ends. */
  struct NoteLine {
    struct Event {
      uint64_t at = 0;
      MidiMessage message;
    };
    struct Sysex {
      uint64_t at = 0;
      size_t length = 0;
    };
    static constexpr size_t kEvents = 4096, kSysex = 64, kBytes = 16384;
    std::vector<Event> events; ///< By time, and those of one sample as they came.
    std::vector<Sysex> sysex;  ///< As they came, their bytes one after the other.
    std::vector<uint8_t> bytes;
    uint64_t now = 0;

    NoteLine() {
      events.reserve(kEvents);
      sysex.reserve(kSysex);
      bytes.reserve(kBytes);
    }
    void clear() {
      events.clear();
      sysex.clear();
      bytes.clear();
    }
    bool empty() const { return events.empty() && sysex.empty(); }
    /** What is on its way is this much later, or earlier but not past. All of
     *  it alike, or a note's end could overtake its beginning. */
    void shift(int64_t by) {
      for (Event& e : events) e.at = shifted(e.at, by, now);
      for (Sysex& s : sysex) s.at = shifted(s.at, by, now);
    }
    void add(const MidiMessage& m, uint64_t at, MidiBuffer& out) {
      if (events.size() == kEvents) {
        out.addEvent(events.front().message, 0);
        events.erase(events.begin());
      }
      auto before = events.end();
      while (before != events.begin() && (before - 1)->at > at) --before;
      events.insert(before, Event{at, m});
    }
    void addSysex(const uint8_t* data, size_t length, uint64_t at, MidiBuffer& out) {
      if (length > kBytes) return;
      while (sysex.size() == kSysex || bytes.size() + length > kBytes) firstSysexInto(out, 0);
      sysex.push_back({at, length});
      bytes.insert(bytes.end(), data, data + length);
    }
    bool firstSysexInto(MidiBuffer& out, int position) {
      const bool taken = out.addSysex(bytes.data(), sysex.front().length, position);
      bytes.erase(bytes.begin(), bytes.begin() + (ptrdiff_t) sysex.front().length);
      sysex.erase(sysex.begin());
      return taken;
    }
    /** What falls in the next `frames`. What `out` has no room for waits for
     *  the next block. */
    void take(MidiBuffer& out, uint32_t frames) {
      const uint64_t end = now + frames;
      const auto position = [this](uint64_t at) { return at > now ? (int) (at - now) : 0; };
      size_t n = 0;
      for (; n < events.size() && events[n].at < end && !out.isFull(); ++n)
        out.addEvent(events[n].message, position(events[n].at));
      events.erase(events.begin(), events.begin() + (ptrdiff_t) n);
      while (!sysex.empty() && sysex.front().at < end && out.getNumSysex() < MidiBuffer::kMaxSysex &&
             sysex.front().length <= (size_t) (MidiBuffer::kSysexCapacity - out.sysexBytesUsed()))
        firstSysexInto(out, position(sysex.front().at));
      now = end;
    }
  };

  static uint64_t shifted(uint64_t at, int64_t by, uint64_t now) {
    const int64_t left = (int64_t) (at - now) + by;
    return at > now && left > 0 ? now + (uint64_t) left : now;
  }

  struct Node;
  /** A node's notes, each as late as the audio it belongs to. */
  void gatherLate(Node& n, const MidiBuffer* midi, uint32_t frames) {
    MidiBuffer& in = *n.midiIn;
    NoteLine& line = *n.lateNotes;
    in.clear();
    const int last = (int) frames - 1;
    const auto when = [&](int position, uint32_t late) {
      return line.now + (uint64_t) (std::min)((std::max)(position, 0), last) + late;
    };
    // `letGo` of the first, which end what came the other way, `lateLetGo`.
    const auto send = [&](const MidiBuffer& from, uint32_t late, int letGo, uint32_t lateLetGo) {
      for (const auto& e : from) line.add(e.getMessage(), when(e.samplePosition, letGo-- > 0 ? lateLetGo : late), in);
      for (const auto* s = from.sysexBegin(); s != from.sysexEnd(); ++s)
        line.addSysex(from.sysexData(*s), s->length, when(s->samplePosition, late), in);
    };
    if (n.midiSources.empty() && midi) send(*midi, n.latencyIn, 0, 0);
    for (const NodeId src : n.midiSources) {
      if (src == kInput && midi) send(*midi, n.latencyIn, 0, 0);
      if (!valid(src)) continue;
      const Node& s = nodes_[(size_t) src];
      // Those that go past a plugin that is off are not late by it yet.
      const uint32_t wet = n.latencyIn - s.latencyOut, dry = n.latencyIn - s.latencyIn;
      if (s.dry->notesOut) send(*s.dry->notesOut, s.dry->notesDry ? dry : wet, s.dry->letGo, s.dry->notesDry ? wet : dry);
    }
    line.take(in, frames);
  }

  /** Where some audio comes from and which bus it goes to, with the delay that
   *  lines it up. The delay is the edge's own: two readers of one line would
   *  each move its cursor. Sized at prepare(), never reallocated. */
  struct Edge {
    NodeId from = kInvalid;             ///< A node, or kInput.
    uint32_t fromBus = 0, toBus = 0;    ///< The output it leaves and the input it reaches.
    uint32_t samples = 0;               ///< How long it is held back.
    uint32_t write = 0;                 ///< Where the next sample goes in each ring.
    std::vector<std::vector<float>> held; ///< One ring per channel.
    const std::vector<float>* source = nullptr; ///< The buffer it reads, as allocate() found it.
  };

  /** What one of a node's other outputs put out, at the graph's width. */
  struct SideOutput {
    uint32_t bus = 0;
    std::vector<float> buffer;
  };

  /** A move of automate()'s, on its way to its plugin. */
  struct Automated {
    uint64_t at = 0; ///< By clock_, the plugin's lateness in it.
    int index = 0;
    double value = 0.0;
  };
  /** A plugin a session has and this machine has not, as it was saved. */
  struct Lost {
    PluginDescription description;
    bool hasState = false;
    std::vector<uint8_t> state;
  };
  /** One plugin in the graph and its edges: the plugin it owns, the nodes
   *  that feed it audio and notes, its delay-compensation figures in samples,
   *  and its own output buffer, sized at prepare() so process() allocates
   *  nothing. Private: callers reach a node through its NodeId. */
  struct Node {
    std::unique_ptr<HostedPlugin> plugin; ///< The plugin, owned here; null once it is taken out.
    std::unique_ptr<Lost> lost;           ///< What a session says of one that is not here.
    std::unique_ptr<Dry> dry;             ///< Its switch; null only in a place given up.
    std::vector<Edge> sources;            ///< The audio that is summed into its inputs.
    std::vector<uint32_t> sideInputs;     ///< The inputs besides the main one that have any.
    std::vector<SideOutput> sideOutputs;  ///< The outputs besides the main one that are read.
    /** Nodes whose emitted notes feed this one. Empty means "whatever the
     *  caller passed to process()", which is what a plain effect rack wants. */
    std::vector<NodeId> midiSources;
    /** This block's notes, gathered from midiSources: made by allocate() for
     *  a node that has any, so process() allocates nothing. Held by pointer
     *  because most nodes have none and a MidiBuffer is 18 KB: in the node
     *  itself, a rack of 50 effects held 1.2 MB of them, the vector's spare
     *  room included, and copied every one each time the vector grew. */
    std::unique_ptr<MidiBuffer> midiIn;
    std::unique_ptr<NoteLine> lateNotes; ///< Null where notes and audio arrive together.
    std::vector<Automated> moves;        ///< By time. Its capacity is its room.
    uint32_t latencyIn = 0;  ///< How late this node's INPUT is, once aligned.
    uint32_t latencyOut = 0; ///< ...and its output, after the plugin's own delay.
    uint32_t ownLatency = 0; ///< The plugin's own, as aligned for at prepare().
    uint32_t wasIn = 0, wasOut = 0; ///< latencyIn and latencyOut before this update().
    bool fresh = true;              ///< Prepared since the graph last ran, or to be: it holds nothing.
    std::vector<float> buffer; ///< Its channels, maxBlock samples each, end to end.
  };

  bool valid(NodeId id) const { return id >= 0 && (size_t) id < nodes_.size() && nodes_[(size_t) id].plugin; }
  /** One that is there, or that a session had there. */
  bool known(NodeId id) const {
    return id >= 0 && (size_t) id < nodes_.size() && (nodes_[(size_t) id].plugin || nodes_[(size_t) id].lost);
  }

  static constexpr uint8_t kStateMark[4] = {'S', 'N', 'G', 'R'};
  static constexpr uint32_t kStateVersion = 1;
  static void put(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back((uint8_t) (v >> (8 * i)));
  }
  static void put(std::vector<uint8_t>& out, const void* data, size_t size) {
    put(out, (uint32_t) size);
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (size > 0) out.insert(out.end(), bytes, bytes + size);
  }
  /** What put() wrote, from bytes that may be anything. */
  struct StateReader {
    const uint8_t* at;
    size_t left;
    bool u32(uint32_t& v) {
      if (left < 4) return false;
      v = (uint32_t) at[0] | ((uint32_t) at[1] << 8) | ((uint32_t) at[2] << 16) | ((uint32_t) at[3] << 24);
      at += 4;
      left -= 4;
      return true;
    }
    bool flag(bool& v) {
      uint32_t n = 0;
      if (!u32(n) || n > 1) return false;
      v = n == 1;
      return true;
    }
    template <typename Bytes>
    bool bytes(Bytes& to) {
      uint32_t n = 0;
      if (!u32(n) || n > left) return false;
      to.assign(at, at + n);
      at += n;
      left -= n;
      return true;
    }
  };

  /** Into an empty graph: every node as one that is not here, connected as it
   *  was. False for anything saveState() would not have written, a loop or a
   *  connection to nothing included. */
  bool readState(const uint8_t* data, size_t size) {
    if (!data || size < 4 || std::memcmp(data, kStateMark, 4) != 0) return false;
    StateReader in{data + 4, size - 4};
    uint32_t version = 0, count = 0;
    if (!in.u32(version) || version != kStateVersion || !in.u32(count) || count > in.left / 4) return false;
    for (uint32_t i = 0; i < count; ++i) {
      bool here = false;
      if (!in.flag(here)) return false;
      nodes_.emplace_back();
      if (!here) continue;
      std::unique_ptr<Lost> lost(new Lost());
      PluginDescription& d = lost->description;
      for (std::string* s : {&d.format, &d.id, &d.path, &d.name, &d.vendor, &d.version, &d.features})
        if (!in.bytes(*s)) return false;
      bool bypassed = false;
      if (!in.flag(d.isInstrument) || !in.flag(lost->hasState) || !in.bytes(lost->state) || !in.flag(bypassed))
        return false;
      nodes_.back().lost = std::move(lost);
      nodes_.back().dry.reset(new Dry());
      nodes_.back().dry->wanted.store(bypassed, std::memory_order_relaxed);
    }
    const auto readEdges = [&](std::vector<Edge>& edges, NodeId to) {
      uint32_t n = 0;
      if (!in.u32(n) || n > in.left / 12 || (n > 0 && to != kOutput && !known(to))) return false;
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t from = 0;
        Edge e;
        if (!in.u32(from) || !in.u32(e.fromBus) || !in.u32(e.toBus)) return false;
        e.from = (NodeId) from;
        if (e.from == kInput ? e.fromBus != 0 : !known(e.from)) return false;
        if (to == kOutput && e.toBus != 0) return false;
        edges.push_back(std::move(e));
      }
      return true;
    };
    for (size_t i = 0; i < nodes_.size(); ++i) {
      const NodeId to = (NodeId) i;
      uint32_t n = 0;
      if (!readEdges(nodes_[i].sources, to) || !in.u32(n) || n > in.left / 4 || (n > 0 && !known(to))) return false;
      for (uint32_t k = 0; k < n; ++k) {
        uint32_t from = 0;
        if (!in.u32(from)) return false;
        const NodeId id = (NodeId) from;
        if (id != kInput && !known(id)) return false;
        nodes_[i].midiSources.push_back(id);
      }
    }
    if (!readEdges(outputSources_, kOutput) || in.left != 0) return false;

    // Nothing twice, and no loop: looked for once, over the whole. For each
    // connection as it was read, a file of a megabyte took minutes.
    const auto twice = [](const std::vector<Edge>& edges) {
      std::vector<std::array<uint32_t, 3>> seen;
      for (const Edge& e : edges) seen.push_back({{(uint32_t) e.from, e.fromBus, e.toBus}});
      std::sort(seen.begin(), seen.end());
      return std::adjacent_find(seen.begin(), seen.end()) != seen.end();
    };
    if (twice(outputSources_)) return false;
    std::vector<std::vector<size_t>> feeds(nodes_.size());
    std::vector<size_t> waitsFor(nodes_.size(), 0), ready;
    for (size_t i = 0; i < nodes_.size(); ++i) {
      std::vector<NodeId> from = nodes_[i].midiSources;
      std::sort(from.begin(), from.end());
      if (twice(nodes_[i].sources) || std::adjacent_find(from.begin(), from.end()) != from.end()) return false;
      for (const Edge& e : nodes_[i].sources) from.push_back(e.from);
      for (const NodeId id : from) {
        if (id == kInput) continue;
        feeds[(size_t) id].push_back(i);
        ++waitsFor[i];
      }
      if (waitsFor[i] == 0) ready.push_back(i);
    }
    size_t reached = 0;
    for (; !ready.empty(); ++reached) {
      const size_t id = ready.back();
      ready.pop_back();
      for (const size_t to : feeds[id])
        if (--waitsFor[to] == 0) ready.push_back(to);
    }
    return reached == nodes_.size();
  }

  /** Room for the moves of every block that can reach into `samples` of the
   *  song: `each` a block, however short down to kShortestBlock, and one more
   *  at either end. */
  size_t movesOver(uint32_t samples, uint32_t each) const {
    const uint64_t blocks = (uint64_t) samples / (std::min)(maxBlock_, kShortestBlock) + 2;
    return (size_t) (std::min)(each * blocks, (uint64_t) 1 << 18);
  }

  bool prepareOne(HostedPlugin& plugin, double sampleRate) const {
    plugin.takeRestartRequest(); // this is it
    plugin.readyFor_ = 0;
    // As late as the audio, the moves of several of the caller's blocks can
    // fall into one. With room for one block's the plugin refused the rest,
    // which were heard at the start of the next.
    plugin.graphRoom_ = (uint32_t) movesOver(maxBlock_, plugin.movesWanted_);
    if (!plugin.prepare(sampleRate, maxBlock_, channels_)) return false;
    plugin.readyFor_ = generation_;
    return true;
  }

  /** Its notes come from elsewhere: what it holds has to go. */
  void otherNotes(Node& n) {
    if (n.plugin && !n.fresh) n.plugin->readyFor_ = 0;
  }

  /** With every plugin prepared: line them up, and make what they run in. */
  void settle() {
    computeLatencies();
    allocate();
    for (Node& n : nodes_) n.fresh = false;
    restartPending_ = false;
    prepared_ = true;
  }

  void emptyLines() {
    const auto empty = [](std::vector<Edge>& edges) {
      for (Edge& e : edges) {
        e.write = e.samples = 0;
        e.held.clear();
      }
    };
    for (Node& n : nodes_) empty(n.sources);
    empty(outputSources_);
    pastCount_ = 0;
  }

  /** A delay of `from` samples made one of `to`, with what is in it. */
  void stretch(std::vector<std::vector<float>>& held, uint32_t& write, uint32_t from, uint32_t to) const {
    if (from == to) return;
    held.resize(to > 0 ? channels_ : 0);
    for (std::vector<float>& ring : held) {
      std::vector<float> made(to, 0.0f);
      for (uint32_t i = 1; i <= (std::min)(from, to); ++i) made[to - i] = ring[(write + from - i) % from];
      ring.swap(made);
    }
    write = 0;
  }

  bool endpointOrNode(NodeId id) const { return id == kInput || id == kOutput || valid(id); }

  float* channelOf(std::vector<float>& storage, uint32_t c) {
    return storage.data() + (size_t) c * maxBlock_;
  }

  /** Would connecting `from` to `to` close a loop? Walk backwards from `from`
   *  and see whether `to` is already upstream of it. */
  bool wouldCycle(NodeId from, NodeId to) const {
    if (from == kInput || to == kOutput) return false;
    std::vector<NodeId> stack{from};
    std::vector<char> seen(nodes_.size(), 0);
    while (!stack.empty()) {
      const NodeId id = stack.back();
      stack.pop_back();
      if (id == to) return true;
      if (!known(id) || seen[(size_t) id]) continue;
      seen[(size_t) id] = 1;
      for (const Edge& e : nodes_[(size_t) id].sources) stack.push_back(e.from);
      for (NodeId s : nodes_[(size_t) id].midiSources) stack.push_back(s);
    }
    return false;
  }

  /** Kahn's algorithm. Producing fewer nodes than exist means a cycle, which
   *  connect() should have refused -- checked anyway, because a graph built
   *  by a caller that reached in some other way must still not hang. */
  bool topologicalOrder() {
    order_.clear();
    // MIDI edges count as dependencies, exactly like audio ones.
    //
    // The first version sorted on audio alone and then CHECKED the MIDI edges
    // against the result, which rejected the most obvious graph there is: an
    // arpeggiator feeding a synth has no audio edge between them, so nothing
    // ordered the two and the check fired on a perfectly good arrangement. An
    // edge is an edge; where the notes go is as much a dependency as where the
    // samples go.
    std::vector<int> remaining(nodes_.size(), 0);
    for (size_t i = 0; i < nodes_.size(); ++i) {
      for (const Edge& e : nodes_[i].sources)
        if (valid(e.from)) ++remaining[i];
      for (NodeId s : nodes_[i].midiSources)
        if (valid(s)) ++remaining[i];
    }

    std::vector<NodeId> ready;
    size_t present = 0;
    for (size_t i = 0; i < nodes_.size(); ++i) {
      if (!nodes_[i].plugin) continue;
      ++present;
      if (remaining[i] == 0) ready.push_back((NodeId) i);
    }

    while (!ready.empty()) {
      const NodeId id = ready.back();
      ready.pop_back();
      order_.push_back(id);
      for (size_t i = 0; i < nodes_.size(); ++i) {
        if (!nodes_[i].plugin) continue;
        for (const Edge& e : nodes_[i].sources)
          if (e.from == id && --remaining[i] == 0) ready.push_back((NodeId) i);
        for (NodeId s : nodes_[i].midiSources)
          if (s == id && --remaining[i] == 0) ready.push_back((NodeId) i);
      }
    }
    return order_.size() == present;
  }

  /** How late everything is.
   *
   *  A node's input is as late as its LATEST source, because that is when the
   *  last of its inputs can arrive, notes included: an effect that gives its
   *  notes late makes the synth they play late. Its output is that plus its
   *  own delay.
   *  Branches that arrive early are held back to match, which is the whole
   *  point -- summing an early branch with a late one is a comb filter. */
  void computeLatencies() {
    for (NodeId id : order_) {
      Node& n = nodes_[(size_t) id];
      n.wasIn = n.latencyIn;
      n.wasOut = n.latencyOut;
      uint32_t latest = 0;
      for (const Edge& e : n.sources) latest = (std::max)(latest, latencyOf(e.from));
      for (const NodeId from : n.midiSources) latest = (std::max)(latest, latencyOf(from));
      n.latencyIn = latest;
      n.ownLatency = heldLatency(*n.plugin);
      // Summed wide: a chain of nodes each at the limit must not wrap.
      n.latencyOut = (uint32_t) (std::min)((uint64_t) latest + n.ownLatency, (uint64_t) kMaxLatency);
    }
    outputLatency_ = 0;
    for (const Edge& e : outputSources_)
      outputLatency_ = (std::max)(outputLatency_, latencyOf(e.from));
  }

  uint32_t latencyOf(NodeId id) const {
    if (id == kInput) return 0;
    return valid(id) ? nodes_[(size_t) id].latencyOut : 0;
  }

  /** A plugin's latency as the graph aligns for it: its own word, held to
   *  kMaxLatency. needsPrepare() compares the same, so a plugin repeating
   *  an impossible answer is not taken for one whose latency moved. */
  static uint32_t heldLatency(const HostedPlugin& plugin) {
    const uint32_t reported = plugin.latencySamples();
    return reported < kMaxLatency ? reported : kMaxLatency;
  }

  /** What a plugin that was not prepared again has on its way to it is kept,
   *  and what waits between two of them. */
  void allocate() {
    inputBuffer_.assign((size_t) channels_ * maxBlock_, 0.0f);
    mixBuffer_.assign((size_t) channels_ * maxBlock_, 0.0f);
    for (Node& n : nodes_) {
      if (!n.plugin) continue;
      n.buffer.assign((size_t) channels_ * maxBlock_, 0.0f);
      bool late = n.midiSources.empty() && n.latencyIn > 0;
      for (const NodeId from : n.midiSources)
        if (from == kInput || valid(from)) // from its input on, which is where they come from while it is off
          late = late || (from == kInput ? 0 : nodes_[(size_t) from].latencyIn) < n.latencyIn;
      const int64_t later = (int64_t) n.latencyIn - (int64_t) n.wasIn;
      if (n.fresh || !n.lateNotes) {
        n.lateNotes.reset(late ? new NoteLine() : nullptr);
      } else {
        // Each source has a lateness of its own, so where one has moved those
        // notes go at once, in their order.
        bool moved = later != 0;
        for (const NodeId from : n.midiSources)
          if (valid(from)) {
            const Node& s = nodes_[(size_t) from];
            moved = moved || s.latencyIn != s.wasIn || s.latencyOut != s.wasOut;
          }
        if (moved) n.lateNotes->shift(n.midiSources.empty() ? later : -(int64_t) (kMaxLatency) * 2);
        if (!late && n.lateNotes->empty()) n.lateNotes.reset();
      }
      for (Automated& m : n.moves) m.at = n.fresh ? clock_ : shifted(m.at, later, clock_);
      // The plugin's own room counts too: given some before it was added, it
      // takes automation in a graph that was given none.
      n.moves.reserve(movesOver(n.latencyIn, (std::max)(automationRoom_, n.plugin->movesWanted_)));
      // Made once and kept: a node whose last source is taken away has it
      // over, which is less than making it again.
      if ((late || !n.midiSources.empty()) && !n.midiIn) n.midiIn.reset(new MidiBuffer());
      Dry& dry = *n.dry;
      dry.hasInput = n.plugin->hasAudioInput();
      if (n.fresh) {
        dry.samples = n.ownLatency;
        dry.held.assign(dry.samples > 0 ? channels_ : 0, std::vector<float>(dry.samples, 0.0f));
        dry.clear();
      } else {
        stretch(dry.held, dry.write, dry.samples, n.ownLatency);
        dry.samples = n.ownLatency;
      }
      bool read = false; // anybody to hear its notes
      for (const Node& to : nodes_)
        read = read || (to.plugin && std::any_of(to.midiSources.begin(), to.midiSources.end(),
                                                 [&](NodeId from) { return valid(from) && &nodes_[(size_t) from] == &n; }));
      if (read && dry.notesOut && !n.fresh) continue;
      dry.notesOut.reset(read ? new MidiBuffer() : nullptr);
      dry.keys.reset();
      dry.pedals.reset();
      dry.notesDry = dry.wanted.load(std::memory_order_relaxed);
    }
    fadeStep_ = (float) (1.0 / (std::max)(1.0, 0.01 * sampleRate_));

    // Where the song was, as far back as the latest plugin hears it: a block
    // each, down to kShortestBlock, and what there is of it kept.
    uint32_t latest = 0;
    for (const Node& n : nodes_)
      if (n.plugin) latest = (std::max)(latest, n.latencyIn);
    std::vector<Past> song(
        latest > 0 ? (std::min)((size_t) latest / (std::min)(maxBlock_, kShortestBlock) + 2, kMostPast) : 0);
    pastCount_ = (std::min)(pastCount_, song.size());
    for (size_t i = 0; i < pastCount_; ++i) song[i] = past(pastCount_ - i);
    pastNext_ = song.empty() ? 0 : pastCount_ % song.size();
    past_.swap(song);

    // Which buses besides the main ones are used, on both sides of an edge.
    const auto need = [this](const std::vector<Edge>& edges, Node* to) {
      for (const Edge& e : edges) {
        if (to && e.toBus > 0 &&
            std::find(to->sideInputs.begin(), to->sideInputs.end(), e.toBus) == to->sideInputs.end())
          to->sideInputs.push_back(e.toBus);
        if (e.fromBus == 0 || !valid(e.from)) continue;
        std::vector<SideOutput>& outs = nodes_[(size_t) e.from].sideOutputs;
        if (std::none_of(outs.begin(), outs.end(),
                         [&e](const SideOutput& o) { return o.bus == e.fromBus; })) {
          outs.emplace_back();
          outs.back().bus = e.fromBus;
          outs.back().buffer.assign((size_t) channels_ * maxBlock_, 0.0f);
        }
      }
    };
    for (Node& n : nodes_) {
      n.sideInputs.clear();
      n.sideOutputs.clear();
    }
    for (Node& n : nodes_) need(n.sources, &n);
    need(outputSources_, nullptr);

    // Now that every buffer is where it stays: each edge's own, and its delay.
    const auto lineUp = [this](std::vector<Edge>& edges, uint32_t target) {
      for (Edge& e : edges) {
        e.source = nullptr;
        if (e.from == kInput) e.source = &inputBuffer_;
        else if (valid(e.from) && e.fromBus == 0) e.source = &nodes_[(size_t) e.from].buffer;
        else if (valid(e.from))
          for (const SideOutput& o : nodes_[(size_t) e.from].sideOutputs)
            if (o.bus == e.fromBus) e.source = &o.buffer;
        const uint32_t have = latencyOf(e.from);
        const uint32_t samples = have < target ? target - have : 0; // none for the latest
        stretch(e.held, e.write, e.samples, samples);
        e.samples = samples;
      }
    };
    for (Node& n : nodes_) lineUp(n.sources, n.latencyIn);
    lineUp(outputSources_, outputLatency_);
  }

  /** A plugin's other output at the graph's width: one channel is on every
   *  side, and two in a mono graph are averaged. Silence if there is none. */
  void keep(const AudioBlock<float>& from, SideOutput& to, uint32_t frames) {
    const size_t have = from.getNumSamples() >= frames ? from.getNumChannels() : 0;
    for (uint32_t c = 0; c < channels_; ++c) {
      float* dst = channelOf(to.buffer, c);
      if (have == 1 || c < have)
        std::memcpy(dst, from.getChannelPointer(have == 1 ? 0 : c), frames * sizeof(float));
      else
        std::memset(dst, 0, frames * sizeof(float));
    }
    if (channels_ == 1 && have == 2) {
      float* dst = channelOf(to.buffer, 0);
      const float* right = from.getChannelPointer(1);
      for (uint32_t i = 0; i < frames; ++i) dst[i] = 0.5f * (dst[i] + right[i]);
    }
  }

  /** Sum everything that goes to one input bus into `out`, delaying what is
   *  early.
   *
   *  The first source is WRITTEN, as 0 + x, and the rest added: the same sums
   *  in the same order as zeroing the buffer and adding every source, which
   *  is what this did -- 0 + x is x but for turning -0 into +0, and that is
   *  kept. Zeroing first was a pass over every channel of every node per
   *  block for nothing, and the copy from the mix buffer into the node's own
   *  another: three passes where one does, 200 ns of each node of a chain at
   *  512 frames. A delay line runs in straight stretches up to its wrap
   *  instead of testing for it every sample. */
  void gather(std::vector<Edge>& sources, uint32_t toBus, float** out, uint32_t frames) {
    bool written = false;
    for (Edge& e : sources) {
      if (e.toBus != toBus || !e.source) continue;
      for (uint32_t c = 0; c < channels_; ++c) {
        const float* src = e.source->data() + (size_t) c * maxBlock_;
        float* dst = out[c];
        if (e.samples == 0) {
          if (!written) {
            for (uint32_t i = 0; i < frames; ++i) dst[i] = 0.0f + src[i];
          } else {
            for (uint32_t i = 0; i < frames; ++i) dst[i] += src[i];
          }
        } else {
          float* ring = e.held[c].data();
          const uint32_t size = e.samples;
          uint32_t w = e.write;
          for (uint32_t i = 0; i < frames;) {
            const uint32_t run = (std::min)(frames - i, size - w);
            float* const at = ring + w;
            if (!written) {
              for (uint32_t j = 0; j < run; ++j) {
                const float delayed = at[j];
                at[j] = src[i + j];
                dst[i + j] = 0.0f + delayed;
              }
            } else {
              for (uint32_t j = 0; j < run; ++j) {
                const float delayed = at[j];
                at[j] = src[i + j];
                dst[i + j] += delayed;
              }
            }
            i += run;
            w += run;
            if (w >= size) w = 0;
          }
          if (c + 1 == channels_) e.write = w; // advance once per block
        }
      }
      written = true;
    }
    if (!written)
      for (uint32_t c = 0; c < channels_; ++c) std::memset(out[c], 0, frames * sizeof(float));
  }

  std::vector<Node> nodes_;
  std::vector<Edge> outputSources_;
  std::vector<NodeId> order_;

  std::vector<float> inputBuffer_, mixBuffer_;
  float fadeStep_ = 1.0f; // a sample's part of setBypassed()'s fade
  uint32_t automationRoom_ = 0;
  /** The shortest block setAutomationRoom() is good for. Counted in blocks of
   *  the prepared size, a host sending an eighth of it had room for an eighth
   *  of its moves, and the rest went early. */
  static constexpr uint32_t kShortestBlock = 16;
  uint64_t clock_ = 0; // samples run since the graph was made
  static constexpr size_t kMostPast = 8192; // a MB, over 2.7 s in blocks of 16 at 48 kHz
  std::vector<Past> past_; // a ring, empty where no plugin is late
  size_t pastNext_ = 0, pastCount_ = 0;
  uint64_t generation_ = 0; // which prepare() this is, 0 before the first
  /** The caller's MIDI for one slice of an over-long block. */
  MidiBuffer sliceMidi_;
  uint32_t maxBlock_ = 0, channels_ = 2, outputLatency_ = 0;
  double sampleRate_ = 48000.0;
  TransportInfo transport_;
  bool hasTransport_ = false;
  bool prepared_ = false;
  bool offline_ = false;
  bool restartPending_ = false;
};

} // namespace host
} // namespace sonore
