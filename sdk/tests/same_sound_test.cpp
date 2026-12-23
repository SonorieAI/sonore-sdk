// SPDX-License-Identifier: Apache-2.0
// The same song through the same plugin is the same sound.
//
// Whatever it is cut into: a DAW plays in one block size, bounces in another and
// cuts either where a loop or an automation point falls. Whatever format it is
// in. And whether it was opened just now, is the one that was playing a moment
// ago, or came out of a saved project. Every sample of it, not nearly: nearly is
// a null test that does not null, and a voice that starts a block late.
//
// And at another sample rate it is as loud, at every moment: a project opened at
// 96 kHz is not another mix.
//
//   same_sound_test <the plugin> [the plugin in another format ...]
#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <sonore/host.h>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

struct Dice {
  uint32_t s;
  uint32_t operator()(uint32_t below) {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s % below;
  }
};

constexpr size_t kFrames = 60000;
/** Where a knob is moved, and so where every way of cutting the song cuts it: the
 *  host's setParameterValue() is heard from the start of a block. */
constexpr size_t kMove = 4096;
constexpr double kRate = 48000.0;

struct Event {
  size_t at;
  MidiMessage message;
};
struct Song {
  std::vector<float> left, right;
  std::vector<Event> events;
};

static Song compose() {
  Song song;
  Dice dice{77};
  // Pedal up, both wheels at rest: a DAW says so before it plays from the top, and
  // a plugin may well keep a controller where the last song left it.
  song.events.push_back({0, MidiMessage(0xb0, 64, 0)});
  song.events.push_back({0, MidiMessage(0xb0, 1, 0)});
  song.events.push_back({0, MidiMessage(0xe0, 0, 64)});
  for (size_t i = 0; i < kFrames; ++i) {
    const float loud = (i / 9000) % 2 ? 0.3f : 0.02f;
    song.left.push_back(loud * ((float) dice(2000) / 1000.0f - 1.0f));
    song.right.push_back(0.2f * std::sin((float) i * 0.05f));
  }
  for (size_t t = 100; t < kFrames - 9000; t += dice(3000)) {
    const int note = 40 + (int) dice(40);
    song.events.push_back({t, MidiMessage::noteOn(1, note, 20 + (int) dice(100))});
    song.events.push_back({t + 500 + dice(7000), MidiMessage::noteOff(1, note)});
    if (dice(4) == 0) song.events.push_back({t + dice(300), MidiMessage(0xe0, (int) dice(128), (int) dice(128))});
    if (dice(6) == 0) song.events.push_back({t + dice(300), MidiMessage(0xb0, 64, dice(2) ? 127 : 0)});
    if (dice(6) == 0) song.events.push_back({t + dice(300), MidiMessage(0xb0, 1, (int) dice(128))});
  }
  std::stable_sort(song.events.begin(), song.events.end(),
                   [](const Event& a, const Event& b) { return a.at < b.at; });
  return song;
}

struct Heard {
  std::vector<float> audio;
  std::vector<std::string> notes;
  float loudest = 0.0f;
  bool operator==(const Heard& o) const { return audio == o.audio && notes == o.notes; }
};

/** Between formats, and only there: a value that went by way of 0 to 1 is not
 *  the same float. */
static float apart(const Heard& a, const Heard& b) {
  if (a.audio.size() != b.audio.size()) return 1e9f;
  float most = 0.0f;
  for (size_t i = 0; i < a.audio.size(); ++i) most = std::max(most, std::fabs(a.audio[i] - b.audio[i]));
  return most;
}

static std::unique_ptr<host::HostedPlugin> open(const host::PluginDescription& d, uint32_t block,
                                                double rate = kRate) {
  std::unique_ptr<host::HostedPlugin> p = host::loadPlugin(d);
  if (!p || !p->isValid()) return nullptr;
  return p->prepare(rate, block, 2) ? std::move(p) : nullptr;
}

static Heard play(host::HostedPlugin& p, const Song& song, std::function<uint32_t()> length, bool moving) {
  Heard heard;
  std::vector<float> l = song.left, r = song.right;
  heard.audio.assign(kFrames * 2, 0.0f);
  size_t next = 0;
  for (size_t at = 0; at < kFrames;) {
    if (moving && at % kMove == 0) {
      Dice dice{(uint32_t) (at / kMove) * 7919u + 3u};
      for (int i = 0; i < p.numParameters(); ++i) {
        const host::HostedParam& param = p.parameter(i);
        const double to = param.minValue + (param.maxValue - param.minValue) * dice(1000) / 999.0;
        // Not the two that one format has among its parameters and another has not.
        if (dice(2) && param.name != "Bypass" && param.name != "Preset")
          p.setParameterValue(i, to);
      }
    }
    const size_t n = std::min(std::min((size_t) length(), kFrames - at), kMove - at % kMove);
    MidiBuffer midi;
    for (; next < song.events.size() && song.events[next].at < at + n; ++next)
      midi.addEvent(song.events[next].message, (int) (song.events[next].at - at));
    float* main[2] = {&l[at], &r[at]};
    AudioBlock<float> io(main, 2, n);
    p.process(io, &midi);
    for (size_t c = 0; c < 2; ++c)
      std::copy(main[c], main[c] + n, heard.audio.begin() + (long) (kFrames * c + at));
    for (const auto& made : p.producedMidi()) {
      const MidiMessage& m = made.getMessage();
      heard.notes.push_back(std::to_string(at + (size_t) made.samplePosition) + (m.isNoteOn() ? " on " : " ") +
                            std::to_string(m.getRawData1()) + " " + std::to_string(m.getRawData2()));
    }
    at += n;
  }
  for (float v : heard.audio) heard.loudest = std::max(heard.loudest, std::fabs(v));
  return heard;
}

/** How loud it is in each tenth of a second, in every channel, and when it
 *  sends its notes: the same two seconds at any rate. */
struct Levels {
  std::vector<double> rms;
  std::vector<std::pair<double, int>> notes;
};
constexpr double kWindow = 0.1, kSeconds = 2.0;

static Levels levelsAt(const host::PluginDescription& d, double rate) {
  Levels levels;
  std::unique_ptr<host::HostedPlugin> p = open(d, 512, rate);
  if (!p) return levels;
  const size_t late = p->latencySamples(), window = (size_t) (kWindow * rate);
  const size_t frames = (size_t) (kSeconds * rate);
  // Nothing in it that a low rate has no room for, so it does not stop dead
  // either: a click is as wide as the rate lets it be.
  const auto sound = [](double t) {
    double sum = 0.0;
    for (int k = 0; k < 40; ++k) sum += std::sin(2.0 * 3.141592653589793 * 60.0 * std::pow(1.13, k) * t + k * k);
    const double end = std::min(t, 1.3 - t) / 0.05;
    const double fade = end <= 0.0 ? 0.0 : end >= 1.0 ? 1.0 : 0.5 - 0.5 * std::cos(3.141592653589793 * end);
    return (float) (0.02 * sum * fade);
  };
  std::vector<std::pair<size_t, MidiMessage>> events;
  for (const auto& [from, to, key] : {std::tuple<double, double, int>{0.1, 0.9, 57}, {0.3, 0.7, 64}, {1.0, 1.4, 69}}) {
    events.push_back({(size_t) (from * rate), MidiMessage::noteOn(0, key, 100)});
    events.push_back({(size_t) (to * rate), MidiMessage::noteOff(0, key)});
  }
  std::stable_sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

  std::vector<double> sums((size_t) (kSeconds / kWindow + 0.5) * 2, 0.0);
  std::vector<float> l(512), r(512);
  size_t next = 0;
  for (size_t at = 0; at < frames + late; at += 512) {
    for (size_t i = 0; i < 512; ++i) l[i] = r[i] = sound((double) (at + i) / rate);
    MidiBuffer midi;
    for (; next < events.size() && events[next].first < at + 512; ++next)
      midi.addEvent(events[next].second, (int) (events[next].first - at));
    float* main[2] = {l.data(), r.data()};
    AudioBlock<float> io(main, 2, 512);
    p->process(io, &midi);
    for (size_t c = 0; c < 2; ++c)
      for (size_t i = 0; i < 512; ++i) {
        if (at + i < late) continue;
        const size_t slot = ((at + i - late) / window) * 2 + c;
        const double v = main[c][i];
        if (slot < sums.size()) sums[slot] += v * v / (double) window;
      }
    for (const auto& made : p->producedMidi())
      levels.notes.push_back({(double) (at + (size_t) made.samplePosition) / rate,
                              made.getMessage().isNoteOn() ? made.getMessage().getNoteNumber() : -1});
  }
  for (double v : sums) levels.rms.push_back(std::sqrt(v));
  return levels;
}

/** The most it is louder or quieter anywhere, in dB, among what can be heard. */
static double louder(const Levels& a, const Levels& b, size_t& where) {
  if (a.rms.empty() || a.rms.size() != b.rms.size()) return 1e9;
  double most = 0.0;
  for (size_t i = 0; i < a.rms.size(); ++i) {
    if (std::max(a.rms[i], b.rms[i]) < 1e-4) continue; // -80 dB
    const double db = std::fabs(20.0 * std::log10(std::max(a.rms[i], 1e-9) / std::max(b.rms[i], 1e-9)));
    if (db > most) {
      most = db;
      where = i;
    }
  }
  return most;
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  const Song song = compose();
  Heard first[2];
  for (int file = 1; file < argc; ++file) {
    const std::vector<host::PluginDescription> found = host::describeFile(argv[file]);
    check(!found.empty(), std::string(argv[file]) + " describes a plugin");
    if (found.empty()) continue;
    const host::PluginDescription& d = found[0];
    std::printf("-- %s, %s --\n", d.name.c_str(), d.format.c_str());

    // What it says about itself, in a host that writes its numbers with a comma.
    {
      const std::string locale = std::setlocale(LC_NUMERIC, nullptr);
      const auto described = [&] {
        std::vector<std::string> said;
        const std::vector<host::PluginDescription> again = host::describeFile(argv[file]);
        const std::unique_ptr<host::HostedPlugin> p = again.empty() ? nullptr : open(again[0], 512);
        for (int i = 0; p && i < p->numParameters(); ++i) {
          const host::HostedParam& it = p->parameter(i);
          const double middle = it.minValue + 0.37 * (it.maxValue - it.minValue);
          said.push_back(it.name + " " + std::to_string((long long) std::llround(it.minValue * 1e5)) + " " +
                         std::to_string((long long) std::llround(it.maxValue * 1e5)) + " " +
                         std::to_string((long long) std::llround(it.defaultValue * 1e5)) + " " +
                         p->parameterText(i, middle));
        }
        return said;
      };
      const std::vector<std::string> here = described();
      if (std::setlocale(LC_NUMERIC, "de-DE") || std::setlocale(LC_NUMERIC, "de_DE.UTF-8")) {
        const std::vector<std::string> there = described();
        std::setlocale(LC_NUMERIC, locale.c_str());
        check(!here.empty() && here == there, "its ranges and defaults are the same in a German host");
        for (size_t i = 0; i < here.size() && i < there.size(); ++i)
          if (here[i] != there[i]) std::printf("       %s is %s there\n", here[i].c_str(), there[i].c_str());
      } else {
        std::printf("  ---- no comma locale on this machine: the German host did not run ----\n");
      }
    }

    const Levels usual = levelsAt(d, kRate);
    for (const double rate : {44100.0, 96000.0, 192000.0}) {
      const Levels here = levelsAt(d, rate);
      size_t where = 0;
      const double db = louder(here, usual, where);
      bool onTime = here.notes.size() == usual.notes.size();
      for (size_t i = 0; onTime && i < here.notes.size(); ++i)
        onTime = here.notes[i].second == usual.notes[i].second &&
                 std::fabs(here.notes[i].first - usual.notes[i].first) < 0.001;
      char line[160];
      std::snprintf(line, sizeof(line), "as loud at %g Hz as at %g, and as punctual: at most %.2f dB apart (%zu)",
                    rate, kRate, db, where);
      check(db < 1.0 && onTime, line);
    }

    for (const bool moving : {false, true}) {
      const std::string how = moving ? ", with its controls moved" : "";
      std::unique_ptr<host::HostedPlugin> p = open(d, 512);
      check(p != nullptr, "it opens" + how);
      if (!p) break;
      const Heard whole = play(*p, song, [] { return 512u; }, moving);
      check(whole.loudest > 0.01f || !whole.notes.empty(), "it is heard" + how);
      if (file == 1) first[moving] = whole;
      else check(whole.notes == first[moving].notes && apart(whole, first[moving]) < 1e-4f,
                 "it is what it is in the other format" + how);

      Dice dice{5};
      const struct {
        const char* name;
        uint32_t most;
        std::function<uint32_t()> length;
      } ways[] = {
          {"in blocks of 32", 32, [] { return 32u; }},
          {"in blocks of 4096", 4096, [] { return 4096u; }},
          {"in blocks of any length", 512, [&dice] { return 1 + dice(512); }},
          {"in blocks of a few samples", 512, [&dice] { return 1 + dice(7); }},
      };
      for (const auto& way : ways) {
        std::unique_ptr<host::HostedPlugin> other = open(d, way.most);
        check(other && play(*other, song, way.length, moving) == whole, std::string("the same ") + way.name + how);
      }

      // The one that has just played it, against one from its saved project.
      std::vector<uint8_t> saved;
      std::unique_ptr<host::HostedPlugin> reopened = open(d, 512);
      const bool loaded = p->saveState(saved) && reopened && reopened->loadState(saved.data(), saved.size());
      check(loaded, "it is saved and opened again" + how);
      if (!loaded) continue;
      p->reset();
      reopened->reset();
      const Heard again = play(*p, song, [] { return 512u; }, false);
      check(play(*reopened, song, [] { return 512u; }, false) == again, "and is what was saved" + how);
      if (!moving) check(again == whole, "and played again from the top it is the same");
    }
  }
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
