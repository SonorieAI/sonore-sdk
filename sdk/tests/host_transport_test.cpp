// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: where the song is, told to a hosted plugin.
//
// HostedPlugin had no way to say it. A hosted CLAP or LV2 plugin was told
// nothing, and a VST3 one always that it was playing at 120 in 4/4, so a
// synced delay in an application built on host.h ran at a tempo of its own.
//
// The fixture writes the transport it was given into its output, and the
// same song has to come out of every format. The LV2 one beside it is not
// ours: it reads the atom as the specification has it, and counts them,
// because LV2 has a host send a position when it changes and not per block.
//
//   host_transport_test <plugin or bundle>...
//
// Built with SONORE_BUILD_AU on a Mac, it registers the same fixture as an
// Audio Unit in its own process instead, so that nothing has to be installed.
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(SONORE_BUILD_AU)
#include "transport_fixture.cpp"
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

constexpr double kRate = 48000.0;
constexpr uint32_t kBlock = 480; // a hundredth of a second

template <typename P>
static std::vector<float> run(P& p, uint32_t frames = kBlock, const MidiBuffer* midi = nullptr) {
  std::vector<float> l(frames, 0.0f), r(frames, 0.0f);
  float* ch[2] = {l.data(), r.data()};
  AudioBlock<float> io(ch, 2, frames);
  p.process(io, midi);
  return l;
}
static bool closeTo(double a, double b, double by = 2e-3) { return std::fabs(a - b) < by; }

enum { Playing, Recording, Looping, HasTempo, HasBeats, HasSeconds, HasLoop, Tempo, Beats, Seconds,
       BarStart, Bar, Num, Den, LoopStart, LoopEnd, Offline,
       NameBytes, NameEnd, HasColour, Red, Green, Blue, Alpha, TrackChannels, Return, Bus, Master };

static TransportInfo sixEight() {
  TransportInfo t;
  t.isPlaying = true;
  t.hasTempo = t.hasBeats = t.hasSeconds = true;
  t.tempo = 90.0;
  t.positionBeats = 7.5; // two bars of three quarters, and one and a half in
  t.positionSeconds = 5.0;
  t.timeSigNumerator = 6;
  t.timeSigDenominator = 8;
  return t;
}

static void ours(const PluginDescription& d) {
  const std::string n = d.format + ": ";
  auto p = loadPlugin(d);
  check(p && p->prepare(kRate, kBlock, 2), n + "loads");
  if (!p) return;

  auto o = run(*p);
  if (d.format == "VST3")
    check(o[Playing] == 1.0f && o[Tempo] == 120.0f && o[HasTempo] == 1.0f,
          n + "never told, it hears 120 as before");
  else
    check(o[Playing] == 0.0f && o[HasTempo] == 0.0f && o[HasBeats] == 0.0f,
          n + "never told, it knows nothing");

  p->setTransport(sixEight());
  o = run(*p);
  check(o[Playing] == 1.0f && o[HasTempo] == 1.0f && closeTo(o[Tempo], 90.0), n + "tempo and play");
  check(o[HasBeats] == 1.0f && closeTo(o[Beats], 7.5), n + "position in quarters");
  check(o[Num] == 6.0f && o[Den] == 8.0f, n + "signature");
  check(closeTo(o[BarStart], 6.0) && o[Bar] == 2.0f, n + "the bar, worked out from the position");
  check(o[HasSeconds] == 1.0f && closeTo(o[Seconds], 5.0), n + "position in seconds");

  // 100 blocks are a second: one and a half quarters at 90.
  for (int i = 0; i < 100; ++i) o = run(*p);
  check(closeTo(o[Beats], 9.0) && closeTo(o[BarStart], 9.0) && o[Bar] == 3.0f && closeTo(o[Seconds], 6.0),
        n + "goes on by itself, into the next bar");

  TransportInfo t = sixEight();
  t.isPlaying = false;
  t.positionBeats = 1.0;
  t.positionSeconds = 0.5;
  p->setTransport(t);
  o = run(*p);
  o = run(*p);
  check(o[Playing] == 0.0f && closeTo(o[Beats], 1.0) && closeTo(o[Seconds], 0.5),
        n + "stopped, it stays where it is");

  // Two bars of count-in, from standing still in the middle of the song.
  t.positionBeats = 200.0;
  t.positionSeconds = 400.0 / 3.0;
  p->setTransport(t);
  run(*p);
  t.isPlaying = true;
  t.positionBeats = -6.0;
  t.positionSeconds = -4.0;
  p->setTransport(t);
  o = run(*p);
  check(o[HasBeats] == 1.0f && closeTo(o[Beats], -6.0) && closeTo(o[BarStart], -6.0) && o[Bar] == -2.0f &&
            closeTo(o[Seconds], -4.0),
        n + "played from before the song, it is there");
  for (int i = 0; i < 500; ++i) o = run(*p);
  check(closeTo(o[Beats], 1.5) && closeTo(o[BarStart], 0.0) && o[Bar] == 0.0f && closeTo(o[Seconds], 1.0),
        n + "and goes on into it");

  // A tempo and no position, from an application with no song. AU has no way
  // to leave the beat out, and said the song's start in every block.
  t = TransportInfo{};
  t.isPlaying = t.hasTempo = true;
  t.tempo = 120.0;
  auto live = loadPlugin(d); // never told of a song
  if (!live || !live->prepare(kRate, kBlock, 2)) return check(false, n + "loads again");
  live->setTransport(t);
  for (int i = 0; i <= 100; ++i) o = run(*live);
  if (d.format == "AU")
    check(o[HasBeats] == 1.0f && closeTo(o[Beats], 2.0) && o[Tempo] == 120.0f,
          n + "a tempo and no position: the beats are counted on");
  else
    check(o[HasBeats] == 0.0f && o[HasTempo] == 1.0f && o[Tempo] == 120.0f && o[Playing] == 1.0f,
          n + "a tempo and no position is told as that");
  if (d.format == "AU") { // and from a position that came with no tempo
    t.hasTempo = false;
    t.hasBeats = true;
    t.positionBeats = 40.0;
    live->setTransport(t);
    run(*live);
    t.hasTempo = true;
    t.hasBeats = false;
    live->setTransport(t);
    o = run(*live);
    check(closeTo(o[Beats], 40.02), n + "...from the last position there was");
  }

  if (d.format != "LV2") { // which has no way to say these
    t = sixEight();
    t.isRecording = t.isLooping = t.hasLoop = true;
    t.loopStartBeats = 6.0;
    t.loopEndBeats = 12.0;
    p->setTransport(t);
    o = run(*p);
    check(o[Recording] == 1.0f && o[Looping] == 1.0f && o[HasLoop] == 1.0f &&
              closeTo(o[LoopStart], 6.0) && closeTo(o[LoopEnd], 12.0),
          n + "recording and the loop");
  }

  t = sixEight();
  t.tempo = std::nan("");
  t.positionBeats = INFINITY;
  t.timeSigDenominator = 0;
  p->setTransport(t);
  o = run(*p);
  bool finite = true;
  for (int i = 0; i < 16; ++i) finite = finite && std::isfinite(o[(size_t) i]);
  check(finite && o[Playing] == 1.0f && o[Tempo] > 1.0f && o[Den] > 0.0f,
        n + "numbers that are none are not passed on");

  // An export, and playing again after it.
  check(o[Offline] == 0.0f && !p->isOffline(), n + "it runs in real time until it is told");
  p->setOffline(true);
  check(run(*p)[Offline] == 0.0f, n + "told of an export, it carries on until it is prepared");
  bool exported = p->prepare(kRate, kBlock, 2);
  exported = run(*p)[Offline] == 1.0f && exported;
  exported = p->prepare(kRate * 2, kBlock, 2) && run(*p)[Offline] == 1.0f && exported;
  check(exported, n + "and then renders for one, at any rate");
  p->setOffline(false);
  check(p->prepare(kRate, kBlock, 2) && run(*p)[Offline] == 0.0f, n + "until it plays again");

  // The track it is on, as far as each format has words for one: all of it in
  // CLAP, the name and colour in VST3, the name in an Audio Unit, none in LV2.
  o = run(*p);
  check(o[NameBytes] == -1.0f && o[HasColour] == 0.0f && o[TrackChannels] == -1.0f,
        n + "never told of its track, it knows none");
  TrackInfo track;
  track.hasName = track.hasColour = true;
  track.name = "Gitarr \xC3\xA5";
  track.red = 255, track.green = 128, track.blue = 1, track.alpha = 254;
  track.audioChannelCount = 6;
  track.isReturnTrack = track.isBus = track.isMaster = true;
  const bool told = p->setTrackInfo(track);
  o = run(*p);
  const bool clap = d.format == "CLAP", vst3 = d.format == "VST3";
  check(told == (d.format != "LV2"), n + "it says whether it can be told of its track");
  check(!told || (o[NameBytes] == 9.0f && o[NameEnd] == (float) 0xA5), n + "the track's name");
  check(clap || vst3 ? o[HasColour] == 1.0f && o[Red] == 255.0f && o[Green] == 128.0f && o[Blue] == 1.0f &&
                           o[Alpha] == 254.0f
                     : o[HasColour] == 0.0f,
        n + "its colour");
  check(clap ? o[TrackChannels] == 6.0f && o[Return] == 1.0f && o[Bus] == 1.0f && o[Master] == 1.0f
             : o[TrackChannels] == -1.0f && o[Return] == 0.0f,
        n + "its channels and what kind it is");
  p->setTrackInfo(TrackInfo());
  o = run(*p);
  check(o[NameBytes] == -1.0f && o[HasColour] == 0.0f && o[Return] == 0.0f, n + "and that it is so no more");
}

static void theirs(const PluginDescription& d) {
  enum { Positions, Notes, Ordered, Speed, Frame, BarNo, BarBeat, Beat, Unit, PerBar, Bpm };
  const std::string n = "someone else's LV2: ";
  auto p = loadPlugin(d);
  check(p && p->prepare(kRate, kBlock, 2), n + "loads");
  if (!p) return;
  auto o = run(*p);
  check(o[Positions] == 0.0f, n + "nothing sent when nothing was said");
  MidiBuffer notes;
  notes.addEvent(MidiMessage(0x90, 60, 100), 10);
  p->setTransport(sixEight());
  o = run(*p, kBlock, &notes);
  check(o[Positions] == 1.0f && o[Notes] == 1.0f && o[Ordered] == 1.0f,
        n + "a position and a note on the one port, in order");
  check(o[Speed] == 1.0f && o[Frame] == 240000.0f && o[BarNo] == 2.0f, n + "speed, frame, bar");
  // The beat of 6/8 is the eighth: three of them into the bar, 180 a minute.
  check(closeTo(o[BarBeat], 3.0) && closeTo(o[Beat], 15.0) && o[Unit] == 8.0f && o[PerBar] == 6.0f &&
            closeTo(o[Bpm], 180.0),
        n + "beats in the signature's own");

  // A minute of blocks, each told exactly where it is.
  TransportInfo t = sixEight();
  t.tempo = 133.7; // which a float does not hold
  p->setTransport(t);
  o = run(*p);
  const float before = o[Positions];
  for (int i = 1; i <= 6000; ++i) {
    TransportInfo at = t;
    const double s = (double) i * kBlock / kRate;
    at.positionSeconds += s;
    at.positionBeats += s * t.tempo / 60.0;
    p->setTransport(at);
    o = run(*p);
  }
  check(o[Positions] == before, n + "not told again what it can work out");
  t.positionBeats = 0.0;
  t.positionSeconds = 0.0;
  p->setTransport(t);
  o = run(*p);
  check(o[Positions] == before + 1.0f && o[Beat] == 0.0f, n + "told of a jump");
  p->reset();
  o = run(*p);
  check(o[Positions] == before + 2.0f, n + "told again after a reset");
  check(p->prepare(kRate, kBlock, 2), n + "prepared again");
  o = run(*p);
  check(o[Positions] == 1.0f, n + "and a new instance is told");
}

static void inGraph(const PluginDescription& d) {
  const std::string n = "graph of " + d.format + ": ";
  PluginGraph g;
  const PluginGraph::NodeId a = g.addNode(loadPlugin(d));
  const PluginGraph::NodeId b = g.addNode(loadPlugin(d));
  g.connect(PluginGraph::kInput, a);
  g.connect(a, b);
  g.connect(b, PluginGraph::kOutput);
  if (!g.prepare(kRate, kBlock, 2)) return check(false, n + "prepares");
  g.setTransport(sixEight());
  // The second is 480 samples behind: a hundredth of a second, 0.015 beats.
  auto o = run(g);
  check(closeTo(o[Beats], 7.485, 1e-3) && closeTo(o[Seconds], 4.99, 1e-3),
        n + "one behind a latency hears of the music that reaches it");
  g.setOffline(true);
  const PluginGraph::NodeId late = g.addNode(loadPlugin(d));
  check(g.node(a)->isOffline() && g.node(late)->isOffline() && g.prepare(kRate, kBlock, 2) &&
            run(g)[Offline] == 1.0f,
        n + "an export is one for every plugin in it, one added later too");
  g.setTransport(sixEight());
  run(g);
  o = run(g, 4 * kBlock); // sliced
  check(closeTo(o[Beats], 7.5, 1e-3) && closeTo(o[3 * kBlock + Beats], 7.545, 1e-3),
        n + "each slice of a long block has its own position");

  // Played from its first beat, and never before: the music that reaches the
  // second is from before the song, until the latency has gone by.
  PluginGraph fresh;
  const PluginGraph::NodeId first = fresh.addNode(loadPlugin(d));
  const PluginGraph::NodeId second = fresh.addNode(loadPlugin(d));
  fresh.connect(PluginGraph::kInput, first);
  fresh.connect(first, second);
  fresh.connect(second, PluginGraph::kOutput);
  if (!fresh.prepare(kRate, kBlock, 2)) return check(false, n + "prepares again");
  TransportInfo t = sixEight();
  t.positionBeats = t.positionSeconds = 0.0;
  fresh.setTransport(t);
  o = run(fresh);
  check(o[HasBeats] == 1.0f && o[HasSeconds] == 1.0f && closeTo(o[Beats], -0.015, 1e-3) && o[Bar] == -1.0f,
        n + "from the song's first beat, one behind a latency starts just before it");
  for (int i = 0; i < 100; ++i) o = run(fresh);
  check(o[HasBeats] == 1.0f && closeTo(o[Beats], 1.485, 1e-3) && closeTo(o[Seconds], 0.99, 1e-3) && o[Bar] == 0.0f,
        n + "and knows where it is a second later");
}

int main(int argc, char** argv) {
#if defined(SONORE_BUILD_AU)
  AudioComponentDescription unit{};
  unit.componentType = kAudioUnitType_Effect;
  unit.componentSubType = 'Trns';
  unit.componentManufacturer = 'SnrT';
  AudioComponentRegister(&unit, CFSTR("Sonorie: Transport Fixture"), 0x10000,
                         (AudioComponentFactoryFunction) SonoreAUFactory);
  PluginDescription d;
  d.format = "AU";
  d.id = sonore::host::detail::auIdFor(unit.componentType, unit.componentSubType,
                                       unit.componentManufacturer);
  ours(d);
  inGraph(d);
#endif
  for (int i = 1; i < argc; ++i) {
    const auto found = describeFile(argv[i]);
    check(!found.empty(), std::string("finds ") + argv[i]);
    if (found.empty()) continue;
    if (found[0].id == "urn:sonore:test:lv2-time") {
      theirs(found[0]);
      continue;
    }
    ours(found[0]);
    inGraph(found[0]);
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_checks > 0 && g_failures == 0 ? 0 : 1;
}
