// SPDX-License-Identifier: Apache-2.0
// Sonore SDK — the hosting API against a plugin this SDK did not make.
//
// stranger_plugin.cpp has the reasons. It answers in its audio: what went in
// comes out while the host keeps every promise its format makes, and -1 comes
// out when it does not.
//
//   host_stranger_test <the built stranger_plugin>

#include <sonore/host.h>
#include <sonore/path_io.h>
#include <sonore/plugin_cache.h>
#include <sonore/preset_file.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "temp_path.h"

static int g_checks = 0, g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static bool writeFile(const std::string& path, const std::string& text) {
  std::FILE* f = sonore::pathio::open(path.c_str(), "wb");
  if (!f) return false;
  const bool all = std::fwrite(text.data(), 1, text.size(), f) == text.size();
  return std::fclose(f) == 0 && all;
}

/** A bundle around the binary: LV2 is the one format where that is not the
 *  whole plugin. It has no buses either: which ports are the sidechain, and
 *  which outputs are not the main one, is a property on each. */
static bool writeBundle(const std::string& directory, const std::string& binary,
                        const std::string& more = "", const std::string& moreUi = "",
                        const std::string& middle = "1") {
  std::error_code failed;
  std::filesystem::create_directories(directory, failed);
  std::filesystem::copy_file(binary, directory + "/stranger.so",
                             std::filesystem::copy_options::overwrite_existing, failed);
  if (failed) return false;
  const std::string prefixes = "@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n"
                               "@prefix pg: <http://lv2plug.in/ns/ext/port-groups#> .\n"
                               "@prefix doap: <http://usefulinc.com/ns/doap#> .\n"
                               "@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .\n"
                               "@prefix atom: <http://lv2plug.in/ns/ext/atom#> .\n"
                               "@prefix rsz: <http://lv2plug.in/ns/ext/resize-port#> .\n"
                               "@prefix ui: <http://lv2plug.in/ns/extensions/ui#> .\n"
                               "@prefix units: <http://lv2plug.in/ns/extensions/units#> .\n"
                               "@prefix rdf: <http://www.w3.org/1999/02/22-rdf-syntax-ns#> .\n";
#if defined(_WIN32)
  const std::string window = "ui:WindowsUI";
#elif defined(__APPLE__)
  const std::string window = "ui:CocoaUI";
#else
  const std::string window = "ui:X11UI";
#endif
  // Optional or not, it reads what it declared.
  const std::string key = " ; lv2:portProperty lv2:isSideChain , lv2:connectionOptional";
  const std::string atoms = " ; atom:bufferType atom:Sequence ; rsz:minimumSize 20000";
  std::string ports;
  const struct {
    const char *direction, *kind, *symbol;
    std::string also;
  } all[] = {{"Input", "Audio", "in", ""},
             {"Input", "Audio", "key_l", key},
             {"Input", "Audio", "key_r", key},
             {"Output", "Audio", "out", " ; pg:group <urn:test:out>"},
             {"Output", "Audio", "extra_l", " ; pg:group <urn:test:extra>"},
             {"Output", "Audio", "extra_r", " ; pg:group <urn:test:extra>"},
             {"Input", "CV", "cv", ""},
             {"Input", "Atom", "atoms",
              atoms + " ; atom:supports <http://lv2plug.in/ns/ext/time#Position>"},
             {"Output", "Atom", "notify", atoms},
             {"Input", "Control", "level", " ; lv2:default 1.0 ; lv2:minimum 0.0 ; lv2:maximum 1.0 ; "
                                          "units:unit units:db"},
             {"Output", "Control", "meter", ""},
             {"Input", "Control", "kind",
              " ; lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 2 ; lv2:portProperty "
              "lv2:enumeration ; lv2:scalePoint [ rdfs:label \"Low\" ; rdf:value 0 ] , "
              "[ rdfs:label \"Band\" ; rdf:value " + middle + " ] , [ rdfs:label \"High\" ; rdf:value 2 ]"},
             {"Output", "Control", "late", " ; lv2:designation lv2:latency"}};
  // An atom port is atom:AtomPort, the one kind that is not the core's.
  for (int i = 0; i < 13; ++i)
    ports += std::string(i ? " , " : "") + "[ a lv2:" + all[i].direction + "Port , " +
             (std::string(all[i].kind) == "Atom" ? "atom:" : "lv2:") + all[i].kind + "Port ; lv2:index " + std::to_string(i) + " ; lv2:symbol \"" +
             all[i].symbol + "\" ; lv2:name \"" + all[i].symbol + "\"" + all[i].also + " ]";
  return writeFile(directory + "/manifest.ttl",
                   prefixes + "<urn:test:stranger> a lv2:Plugin ; lv2:binary <stranger.so> ; "
                              "ui:ui <urn:test:stranger#ui> ; "
                              "rdfs:seeAlso <stranger.ttl> .\n"
                              "<urn:test:stranger#ui> a " + window + " ; "
                              "ui:binary <stranger.so> ; rdfs:seeAlso <ui.ttl> .\n") &&
         writeFile(directory + "/ui.ttl",
                   prefixes + "<urn:test:stranger#ui> lv2:requiredFeature ui:idleInterface , "
                              "<http://lv2plug.in/ns/ext/instance-access>" + moreUi + " .\n") &&
         writeFile(directory + "/stranger.ttl",
                   prefixes + "<urn:test:stranger> a lv2:Plugin ; doap:name \"Stranger\" ; "
                              "lv2:requiredFeature <http://lv2plug.in/ns/ext/urid#map> , "
                              "<http://lv2plug.in/ns/ext/urid#unmap> , "
                              "<http://lv2plug.in/ns/ext/options#options> , "
                              "<http://lv2plug.in/ns/ext/buf-size#boundedBlockLength> , "
                              "<http://lv2plug.in/ns/ext/worker#schedule>" + more + " ; "
                              "pg:mainOutput <urn:test:out> ; "
                              "lv2:port " + ports + " .\n"
                              "<urn:test:extra> a pg:StereoGroup ; lv2:name \"Other\" .\n");
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::fprintf(stderr, "usage: host_stranger_test <stranger plugin>\n");
    return 2;
  }
  const std::string binary = argv[1];
  const std::string bundle = sonoretest::tempPath("stranger.lv2");
  check(writeBundle(bundle, binary), "a bundle for the LV2 one");

  const std::string classId = sonore::vst3uid::toText("StrangerStranger");
  const struct {
    const char *format, *path, *id;
  } formats[] = {{"CLAP", binary.c_str(), "test.stranger"},
                 {"VST3", binary.c_str(), classId.c_str()},
                 {"LV2", bundle.c_str(), "urn:test:stranger"}};

#if defined(__linux__)
  std::printf("  ---- a loop, and objects that are held by it ----\n");
  {
    // Each gives back everything of its own when it goes, and is only there for
    // as long as the loop has it.
    struct Handler {
      sonore::host::EditorLoop& loop;
      int& gone;
      ~Handler() {
        ++gone;
        loop.stopTimer((const void*) this);
        loop.unwatchSocket((const void*) this);
        loop.stopTimer((const void*) &gone);
      }
    };
    sonore::host::EditorLoop loop;
    int gone = 0, called = 0;
    const auto add = [&] {
      auto handler = std::make_shared<Handler>(Handler{loop, gone});
      gone = 0;
      const void* const owner = handler.get();
      loop.every(owner, 1.0, [handler] {});
      return owner;
    };
    loop.every(&called, 1.0, [&] { ++called; });
    const void* const first = add();
    for (int i = 0; i < 5; ++i) loop.every(&gone, 1.0, [] {});
    loop.every(&called, 1.0, [&] { ++called; });
    check(loop.stopTimer(first) && gone == 1, "one that is given back goes, once");
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    loop.run();
    check(called == 2 && !loop.stopTimer(&gone),
          "and what it had asked for with it, and nobody else's");
    add();
    loop.clear();
    called = 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    loop.run();
    check(gone == 1 && called == 0, "all of them at once is the same");
  }
#endif

#if defined(_WIN32)
  if (argc > 2) {
    for (const char slash : {'\\', '/'}) {
      std::string path = argv[2];
      for (char& c : path)
        if (c == '\\' || c == '/') c = slash;
      const auto needy = sonore::host::detail::openLib(path.c_str());
      const auto answer = (int (*)()) sonore::host::detail::libSymbol(needy, "needyAnswer");
      check(answer && answer() == 42, "a plugin that brought a library along is loaded with it");
      sonore::host::detail::closeLib(needy);
    }
  }
#endif

  std::printf("  ---- where they are ----\n");
  {
    namespace fs = std::filesystem;
    const std::string folder = sonoretest::tempPath("where");
    fs::create_directory(folder);
    for (const char* name : {"/Stranger.vst3", "/Loud.VST3"}) {
      const std::string vst3 = folder + name;
      fs::create_directory(vst3);
      const std::string inside = sonore::host::vst3BinaryPath(vst3);
      std::error_code failed;
      fs::create_directories(fs::path(inside).parent_path(), failed);
      fs::copy_file(binary, inside, failed);
      check(!failed && sonore::host::describeFile(vst3).size() == 1 &&
                sonore::host::describeFile(vst3 + "/").size() == 1,
            "it is found, with a slash after its name and without");
      const auto there = sonore::host::describeFile(vst3 + "/");
      check(there.size() == 1 && there[0].path == vst3 &&
                sonore::host::loadPlugin(there[0]) != nullptr,
            "and is the same one, and loads");
    }
    check(sonore::host::scanDirectory(folder).size() == 2, "however its name is written");
#if defined(__APPLE__)
    // One that was renamed, and says inside what it is still called.
    for (const char* name : {"/Renamed.vst3", "/Renamed.clap"}) {
      const std::string plugin = std::string(sonoretest::tempPath("renamed")) + name;
      const std::string inside = plugin + "/Contents/MacOS/The Stranger";
      std::error_code failed;
      fs::create_directories(plugin + "/Contents/MacOS", failed);
      fs::copy_file(binary, inside, fs::copy_options::overwrite_existing, failed);
      check(!failed && writeFile(plugin + "/Contents/Info.plist",
                                 "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
                                 "<key>CFBundleExecutable</key><string>The Stranger</string>"
                                 "<key>CFBundleIdentifier</key><string>test.stranger</string>"
                                 "<key>CFBundlePackageType</key><string>BNDL</string>"
                                 "</dict></plist>"),
            "one under another name");
      const auto there = sonore::host::describeFile(plugin);
      auto loaded = there.empty() ? nullptr : sonore::host::loadPlugin(there[0]);
      check(loaded != nullptr, "is found by what its bundle says, and loads");
      if (!loaded || there[0].format != "VST3") continue;
      const auto lib = sonore::host::detail::openLib(inside.c_str());
      const auto given = (int (*)()) sonore::host::detail::libSymbol(lib, "stranger_has_bundle");
      check(given && given() == 1, "and a VST3 is handed its bundle, to find its own files in");
      sonore::host::detail::closeLib(lib);
    }
#endif
    check(sonore::host::describeFile(bundle + "/").size() == 1, "and an LV2 is");

    // The same one as other people put them together.
    const std::string theirs = folder + "/their own%.lv2";
    std::error_code failed;
    check(writeBundle(theirs, binary), "a bundle that is laid out some other way");
    fs::create_directories(theirs + "/64 bit", failed);
    fs::rename(theirs + "/stranger.so", theirs + "/64 bit/The Stranger.so", failed);
    const auto rewrite = [&](const char* from, const char* to, const std::string& more) {
      std::string text;
      if (std::FILE* f = sonore::pathio::open((theirs + from).c_str(), "rb")) {
        char part[4096];
        for (size_t n; (n = std::fread(part, 1, sizeof(part), f)) > 0;) text.append(part, n);
        std::fclose(f);
      }
      const auto swap = [&text](const std::string& was, const std::string& is) {
        for (size_t at = 0; (at = text.find(was, at)) != std::string::npos; at += is.size())
          text.replace(at, was.size(), is);
      };
      swap("<stranger.so>", "<64%20bit/The%20Stranger.so>");
      swap("<stranger.ttl>", "<about%20it.ttl>");
      swap("@prefix lv2: <http://lv2plug.in/ns/lv2core#> .",
           "PREFIX lv2: <http://lv2plug.in/ns/lv2core#>");
      fs::remove(theirs + from, failed);
      return writeFile(theirs + to, text + more);
    };
    check(rewrite("/manifest.ttl", "/manifest.ttl",
                  "<urn:test:stranger> a lv2:InstrumentPlugin ; "
                  "rdfs:comment [ lv2:index 40 ; lv2:symbol \"not a port\" ] .\n") &&
              rewrite("/stranger.ttl", "/about it.ttl", ""),
          "with spaces in its names, and a nameless node in each of its files");
    const auto found = sonore::host::describeFile(theirs);
    check(found.size() == 1 && found[0].name == "Stranger" && found[0].isInstrument,
          "is described, with what only its manifest says");
    auto loaded = found.empty() ? nullptr : sonore::host::loadPlugin(found[0]);
    check(loaded && loaded->prepare(48000.0, 64, 1), "and loads");
    if (loaded) {
      std::vector<float> l(64, 0.25f);
      float* pointers[1] = {l.data()};
      sonore::AudioBlock<float> io(pointers, 1, 64);
      loaded->process(io);
      check(l[0] == 0.25f, "with every port where it was");
    }
  }

  for (const auto& f : formats) {
    std::printf("  ---- %s ----\n", f.format);
    sonore::host::PluginDescription description;
    description.format = f.format;
    description.path = f.path;
    description.id = f.id;
    auto plugin = sonore::host::loadPlugin(description);
    check(plugin != nullptr, "it loads");
    if (!plugin) continue;
    check(plugin->hasAudioInput(), "and has an input");

    // Mono inside, whatever the caller has.
    for (const uint32_t channels : {2u, 1u}) {
      check(plugin->prepare(48000.0, 64, channels),
            channels == 2 ? "it prepares for stereo" : "and for mono");
      std::vector<float> l(64), r(64);
      float* pointers[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(pointers, channels, 64);
      bool right = true;
      for (int block = 0; block < 4; ++block) {
        for (size_t i = 0; i < 64; ++i) {
          l[i] = 0.25f;
          r[i] = 0.75f;
        }
        plugin->process(io);
        const float want = 0.25f; // the first channel, on every one of the caller's
        for (size_t i = 0; i < 64; ++i)
          if (l[i] != want || r[i] != (channels == 2 ? want : 0.75f)) right = false;
      }
      std::printf("  ---- %.3f %.3f ----\n", l[0], r[0]);
      check(right, channels == 2 ? "all of its buses are there, and both sides go through it"
                                 : "in a mono track too");
    }

    // The LV2 one runs out of its bundle, and that copy does its own counting.
    const auto held = sonore::host::detail::openLib(
        (description.format == "LV2" ? bundle + "/stranger.so" : binary).c_str());
    const auto count = [&](const char* name) {
      return ((int (*)()) sonore::host::detail::libSymbol(held, name))();
    };
    // Its meters, which move in every block and are nobody's edit, nor are they
    // held. And its knob, which it turned itself, once, and is.
    const auto meterIn = [&](const std::vector<sonore::host::ParamEdit>& edits) {
      return std::any_of(edits.begin(), edits.end(), [&](const auto& e) { return plugin->parameter(e.index).readOnly; });
    };
    if (description.format != "LV2") {
      const int meter = description.format == "CLAP" ? 0 : 1, knob = 1 - meter;
      std::vector<sonore::host::ParamEdit> edits;
      plugin->drainParameterEdits(edits);
      check(plugin->parameterValue(meter) == 0.5, "a meter can be read");
      const auto knobs = std::count_if(edits.begin(), edits.end(), [&](const auto& e) {
        return e.index == knob && e.value == 0.25;
      });
      check(knobs == 1 && plugin->parameterValue(knob) == 0.25, "and the knob it turned itself, once");
      check(!meterIn(edits), "but its meter is nobody's edit");
    }
    if (description.format == "LV2") {
      check(plugin->numParameters() == 3 && !plugin->parameter(0).readOnly && !plugin->parameter(1).readOnly &&
                plugin->parameter(2).readOnly && !plugin->setParameterValue(2, 0.1) &&
                plugin->parameterValue(2) == 0.5,
            "its meter can be read, and is not a knob");
      check(!plugin->parameter(0).stepped && plugin->parameterText(0, -6.0) == "-6 dB" &&
                plugin->parameter(1).stepped && plugin->parameterText(1, 1.0) == "Band",
            "its numbers are shown as what they mean");
      check(plugin->setParameterValue(1, 1.7) && plugin->parameterValue(1) == 2.0,
            "and a choice cannot be left between two of them");
      // A session that was cut short, at whatever byte.
      std::vector<uint8_t> state;
      check(plugin->setParameterValue(0, 0.5) && plugin->saveState(state) && state.size() > 20 &&
                std::memcmp(state.data() + 16, "SYMB", 4) == 0 && plugin->setParameterValue(0, 0.25) && plugin->setParameterValue(1, 1.0),
            "its settings are saved");
      const auto untouched = [&] {
        return plugin->parameterValue(0) == 0.25 && plugin->parameterValue(1) == 1.0;
      };
      bool refused = true;
      for (size_t length = 0; length < 12; ++length)
        refused = refused && !plugin->loadState(state.data(), length) && untouched();
      for (size_t length = 20; length < state.size(); ++length) // in the names of its controls
        refused = refused && !plugin->loadState(state.data(), length) && untouched();
      std::vector<uint8_t> broken = state;
      broken[12] = 1; // promises more, and ends
      check(refused && !plugin->loadState(broken.data(), broken.size()) && untouched(),
            "half of them is refused, and changes nothing");
      const uint8_t notANumber[4] = {0, 0, 0xC0, 0x7F};
      broken = state;
      std::memcpy(broken.data() + 4, notANumber, 4);
      check(!plugin->loadState(broken.data(), broken.size()) && untouched(),
            "nor is one with something in it that is not a number");
      check(!plugin->setParameterValue(0, std::nan("")) && untouched(), "which cannot be set either");
      check(plugin->loadState(state.data(), state.size()) && plugin->parameterValue(0) == 0.5,
            "and all of them are loaded");
      {
        plugin->release();
        plugin->release();
        check(plugin->prepare(48000.0, 64, 1), "released twice, it is prepared again");
        plugin->release();
        check(count("stranger_unpaired") == 0, "and was stopped as often as it was started");
        plugin->prepare(48000.0, 64, 1);
      }
      // How late it is goes by its level, and a host lays a track out by it
      // before there has been a block.
      {
        auto late = sonore::host::loadPlugin(description);
        late->setParameterValue(0, 0.25);
        const bool set = late->prepare(48000.0, 64, 1) && late->latencySamples() == 25;
        const bool restored = late->loadState(state.data(), state.size()) && late->prepare(48000.0, 64, 1) &&
                              late->latencySamples() == 50;
        std::printf("  ---- %u samples late ----\n", late->latencySamples());
        check(set && restored, "prepared, it is as late as its settings make it, and not those before");
      }
      // The blocks so far asked for something. All were asked by instances that
      // are gone, and were answered before those went.
      std::vector<float> l(64), r(64);
      float* pointers[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(pointers, 1, 64);
      const int before = count("stranger_answered");
      for (int i = 0; i < 2000 && count("stranger_answered") < before + 4; ++i) {
        plugin->process(io);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      check(count("stranger_answered") >= before + 4, "and while it runs, its answers come back");
      // Others come and go while it has work done.
      for (int i = 0; i < 10; ++i) {
        for (int k = 0; k < 4; ++k) plugin->process(io);
        auto other = sonore::host::loadPlugin(description);
        other->prepare(48000.0, 64, 1);
        for (int k = 0; k < 4; ++k) other->process(io);
      }
      plugin->process(io);
      plugin->release();
      plugin.reset();
      check(count("stranger_unpaired") == 0, "released and then closed, it is stopped once");
      std::printf("  ---- %d asked, %d answered ----\n", count("stranger_asked"),
                  count("stranger_answered"));
      // What was still waiting when an instance went is dropped, not done.
      check(count("stranger_answered") <= count("stranger_asked") &&
                count("stranger_misplaced") == 0,
            "in order, each to who asked, and never on the audio thread");
      description.path = sonoretest::tempPath("demanding.lv2");
      check(writeBundle(description.path, binary, " , <urn:test:unheard-of>") &&
                !sonore::host::loadPlugin(description),
            "one that requires what this host does not have is not loaded");
      writeBundle(description.path, binary, "", " , <urn:test:unheard-of>");
      auto faceless = sonore::host::loadPlugin(description);
      check(faceless && !faceless->hasEditor(),
            "and one whose interface does is, without the interface");
      faceless.reset(); // its file is about to be written over
      int nowhere = 0;
      writeBundle(description.path, binary);
      const auto early = sonore::host::loadPlugin(description);
      check(early && !early->openEditor(&nowhere),
            "an interface that wants the instance does not open before there is one");
    }
    if (description.format == "CLAP") {
      int somewhere = 0;
      uint32_t w = 0, h = 0;
      check(plugin->openEditor(&somewhere) && plugin->editorSize(w, h) && w == 200 && h == 100,
            "its interface opens");
      std::thread([&] { count("stranger_lose_face"); }).join();
      check(!plugin->editorSize(w, h) && count("stranger_faces") == 1,
            "it loses its window, on a thread of its own, and nothing is called back from there");
      plugin->idleEditor();
      check(count("stranger_faces") == 0, "what is left of it is destroyed when there is time");
      const bool again = plugin->openEditor(&somewhere);
      count("stranger_lose_face");
      check(again && plugin->openEditor(&somewhere) && count("stranger_faces") == 1,
            "and it can be opened again, time or no time");
      count("stranger_lose_face");
      plugin->closeEditor();
      plugin->closeEditor();
      check(count("stranger_faces") == 0 && count("stranger_face_wrong") == 0,
            "every one made is destroyed, once, and none is used after it was lost");
      const auto say = (void (*)(int, int, int, int)) sonore::host::detail::libSymbol(held, "stranger_note");
      const auto heard = [&] { // the keys let go of in the next block, each with its channel
        std::vector<float> l(64);
        float* pointers[1] = {l.data()};
        sonore::AudioBlock<float> io(pointers, 1, 64);
        plugin->process(io);
        std::string all;
        for (const auto m : plugin->producedMidi())
          if (m.getMessage().isNoteOff())
            all += std::to_string(m.getMessage().getChannel()) + ":" +
                   std::to_string(m.getMessage().getNoteNumber()) + " ";
        return all;
      };
      const auto chord = [&] {
        say(CLAP_EVENT_NOTE_ON, 0, 60, 7);
        say(CLAP_EVENT_NOTE_ON, 0, 64, 8);
        say(CLAP_EVENT_NOTE_ON, 2, 67, 9);
        heard();
      };
      chord();
      say(CLAP_EVENT_NOTE_OFF, -1, -1, 8);
      check(heard() == "1:64 ", "a note it lets go of by its id is that one");
      say(CLAP_EVENT_NOTE_OFF, -1, 67, -1);
      check(heard() == "3:67 ", "and one on any channel, on the one it is on");
      say(CLAP_EVENT_NOTE_OFF, 0, 72, -1);
      check(heard() == "1:72 ", "one nobody heard it begin is passed on");
      chord();
      say(CLAP_EVENT_NOTE_OFF, 0, -1, -1);
      check(heard() == "1:60 1:64 ", "every note of a channel is every note of it");
      chord();
      say(CLAP_EVENT_NOTE_CHOKE, -1, -1, -1);
      check(heard() == "1:60 1:64 3:67 ", "and every note there is, cut short, is all of them");
      say(CLAP_EVENT_NOTE_OFF, -1, -1, -1);
      check(heard().empty(), "when there are none it is none");

    }
    if (description.format == "CLAP") {
      // Named as somebody in Japan might, and with a way to go round for ever.
      const std::string top = std::string(sonoretest::tempPath("presets")) + "/\xE9\x9F\xB3";
      std::error_code failed;
      const auto folder = std::filesystem::u8path(top);
      std::filesystem::create_directories(folder / "Deep", failed);
      for (const char* name : {"bank.strange", "Lonely One.STRANGE", "Deep/down.strange", "readme.txt"})
        if (std::FILE* f = sonore::pathio::open((top + "/" + name).c_str(), "wb")) std::fclose(f);
#if !defined(_WIN32)
      std::filesystem::create_directory_symlink("..", folder / "Deep" / "round", failed);
#endif
      ((void (*)(const char*)) sonore::host::detail::libSymbol(held, "stranger_presets"))(top.c_str());
      auto other = sonore::host::loadPlugin(description);
      check(other != nullptr, "it loads with presets in files");
      std::vector<std::string> names;
      for (int i = 0; other && i < other->numPresets(); ++i) names.push_back(other->presetName(i));
      const auto at = [&](const char* name) {
        const auto found = std::find(names.begin(), names.end(), name);
        return found == names.end() ? -1 : (int) (found - names.begin());
      };
      check(count("stranger_misread") == 0 && count("stranger_preset_read") >= 3,
            "a folder of them is looked through, and it is asked about each");
      check(at("down") >= 0 && at("Lonely One") >= 0,
            "one with a file to itself is called what the file is");
      check(at("Everybody's") >= 0 && at("Ours") >= 0 && at("Another's") < 0 &&
                at("Another kind's") < 0,
            "one for several plugins is there for each, and one for others is not");
      check(at("Ours") >= 0 && other->loadPreset(at("Ours")) &&
                count("stranger_preset_loaded") == 4 && at("Lonely One") >= 0 &&
                other->loadPreset(at("Lonely One")) && count("stranger_preset_loaded") == 100,
            "and they load, with a key and without");
      if (other) {
        std::vector<sonore::host::ParamEdit> edits;
        other->drainParameterEdits(edits);
        check(!edits.empty() && !meterIn(edits), "with which its knob may have moved, and not its meter");
      }
      // Which one it is on, as its own window has it. Nobody was listening.
      if (other) {
        const auto said = (void (*)(int)) sonore::host::detail::libSymbol(held, "stranger_preset_said");
        check(other->currentPreset() == at("Lonely One") && other->currentPresetName() == "Lonely One",
              "it is on the one it was given");
        said(0);
        check(other->currentPreset() == at("Ours") && other->currentPresetName() == "Ours",
              "one chosen in its own window is the one it is on");
        said(1);
        check(other->currentPreset() == -1 && other->currentPresetName() == "My Lead v1.2",
              "one of the user's goes by its file's name");
        std::string why;
        sonore::host::setPluginLog(
            [](void* to, const char*, sonore::host::PluginLogLevel level, const char* text) {
              if (level == sonore::host::PluginLogLevel::kError) *static_cast<std::string*>(to) = text;
            }, &why);
        said(2);
        sonore::host::setPluginLog(nullptr);
        check(why == "no such file (/gone.strange)" && other->currentPreset() == -1,
              "and why one did not load is logged");
      }
      std::printf("  ---- %d presets out of %d files ----\n", (int) names.size(),
                  count("stranger_preset_read"));
    }
    // One module, two plugins, and the counting is the host's.
    if (description.format != "LV2") {
      auto second = sonore::host::loadPlugin(description);
      check(second && count("stranger_modules") == 1 && count("stranger_restarts") == 0,
            "a second one does not start the module again");
      second.reset();
      check(count("stranger_modules") == 1, "nor does closing it stop it for the first");
    }
    if (description.format == "CLAP") {
      // A folder is scanned while something out of it plays.
      const std::string copy = sonoretest::tempPath("stranger.clap");
      std::error_code failed;
      std::filesystem::copy_file(binary, copy, std::filesystem::copy_options::overwrite_existing,
                                 failed);
      description.path = copy;
      auto playing = sonore::host::loadPlugin(description);
      const auto its = sonore::host::detail::openLib(copy.c_str());
      const auto modules = (int (*)()) sonore::host::detail::libSymbol(its, "stranger_modules");
      const auto restarts = (int (*)()) sonore::host::detail::libSymbol(its, "stranger_restarts");
      check(!failed && playing && modules && sonore::host::describeFile(copy).size() == 1 &&
                modules() == 1 && restarts && restarts() == 0,
            "nor does scanning the file it is from");
      playing.reset();
      check(modules && modules() == 0, "and it stops with the last");
      sonore::host::detail::closeLib(its);
    }
    if (description.format != "VST3") {
      sonore::host::detail::closeLib(held);
      continue;
    }
    check(plugin->numParameters() == 2 &&
              plugin->parameter(0).name == "Gr\xC3\xB6\xC3\x9F" "e \xE9\x9F\xB3 \xF0\x9F\x8E\xB9",
          "a name that is not in English comes across");
    check(plugin->parameterText(0, 0.0) == "5 \xC2\xB5s\xEF\xBF\xBD",
          "and a value with its unit, half a character and all");
    std::vector<uint8_t> state;
    const size_t head = sizeof(sonore::host::detail::kVst3StateFrame);
    // Behind the mark that says there are two of them, and before the other.
    check(plugin->saveState(state) && state.size() == head + 8 + 13 + 8 + 1 &&
              state[head] == 13 && state[head + 8] == 9,
          "a state that goes back to fill in its length is saved as it was written");
    check(state.back() == 'a', "with what the editor wants kept behind it");
    if (state.size() == head + 30) {
      state.back() = 'q';
      check(plugin->loadState(state.data(), state.size()) && count("stranger_page") == 'q',
            "and both load, each into its own half");
      std::vector<sonore::host::ParamEdit> edits;
      plugin->drainParameterEdits(edits);
      check(!edits.empty() && !meterIn(edits), "with which its knob may have moved, and not its meter");
      check(plugin->loadState(state.data() + head + 8, 13) && count("stranger_page") == 'q',
            "a session from before there were two still loads");
      bool refused = true;
      for (size_t length = head; length < head + 30; ++length)
        refused = refused && !plugin->loadState(state.data(), length);
      check(refused, "and one that is cut short does not");

      // A preset file holds the two as every host writes them: each in a chunk
      // of its own, as the plugin gave it, and nothing of this host's.
      const std::string path = "host_stranger.vstpreset";
      check(sonore::host::savePresetFile(*plugin, description, path.c_str()), "it saves as a .vstpreset");
      sonore::Vst3PresetFile file;
      check(sonore::readVstPreset(path.c_str(), &file) && file.componentState.size() == 13 &&
                file.componentState[0] == 9 && file.controllerState == std::vector<uint8_t>{'q'},
            "...in which any other host finds both states");
      std::vector<uint8_t> component(state.begin() + (std::ptrdiff_t) head + 8,
                                     state.begin() + (std::ptrdiff_t) head + 8 + 13);
      check(sonore::writeVstPreset(path.c_str(), description.id, component, {'z'}) &&
                sonore::host::loadPresetFile(*plugin, description, path.c_str()) && count("stranger_page") == 'z',
            "a file from another host is loaded with its editor's state");
      check(sonore::writeVstPreset(path.c_str(), description.id, component) &&
                sonore::host::loadPresetFile(*plugin, description, path.c_str()) && count("stranger_page") == 'z',
            "...and one that has none leaves the editor's alone");
      state.back() = 'o'; // the whole blob as the component's, as this host wrote it
      check(sonore::writeVstPreset(path.c_str(), description.id, state) &&
                sonore::host::loadPresetFile(*plugin, description, path.c_str()) && count("stranger_page") == 'o',
            "...and one this host wrote before it knew better still loads");
      std::remove(path.c_str());
    }

    plugin.reset();
    check(count("stranger_modules") == 0, "which its own going does");
    std::printf("  ---- %d reference(s) not given back ----\n", count("stranger_owed"));
    check(count("stranger_owed") == 0, "with every reference given back");
    sonore::host::detail::closeLib(held);
  }

  // Its choices again, one of them at a half: they are at whatever numbers the
  // plugin has them, and that one was rounded to the next.
  {
    const std::string halves = sonoretest::tempPath("stranger-halves.lv2");
    const bool written = writeBundle(halves, binary, "", "", "0.5");
    const auto there = written ? sonore::host::describeFile(halves) : std::vector<sonore::host::PluginDescription>{};
    const auto plugin = there.empty() ? nullptr : sonore::host::loadPlugin(there[0]);
    check(plugin && plugin->setParameterValue(1, 0.5) && plugin->parameterValue(1) == 0.5 &&
              plugin->parameterText(1, 0.5) == "Band" && !plugin->parameter(1).stepped,
          "a choice at 0.5 can be chosen");
  }
  {
    const std::string unnamed = sonoretest::tempPath("stranger-unnamed.lv2");
    const bool written = writeBundle(unnamed, binary, "", "", "1 ] , [ rdf:value 1.5");
    const auto there = written ? sonore::host::describeFile(unnamed) : std::vector<sonore::host::PluginDescription>{};
    const auto plugin = there.empty() ? nullptr : sonore::host::loadPlugin(there[0]);
    check(plugin && plugin->setParameterValue(1, 1.5) && plugin->parameterValue(1) == 1.5,
          "and so can one that has no name");
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE HOST STRANGER PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
