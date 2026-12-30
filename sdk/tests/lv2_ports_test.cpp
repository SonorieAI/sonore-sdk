// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: sonore/host.h gives an LV2 plugin what the core spec requires.
//
// A bundle path ending in a directory separator, every port connected before
// run(), CV ports included, and a urid:map that holds up when several threads
// map at once. The fixture records all three in the process environment.
//
// And it survives a plugin that gets its atom output wrong: the same binary's
// second plugin, described by a bundle this test writes beside a copy of it,
// leaves its output unwritten or claims a sequence longer than its buffer.
//
// And its third, with an interface, talks to that interface in atoms both
// ways, through the host.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <sonore/graph.h>
#include <sonore/host.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static std::string var(const char* name) {
  char text[1024] = {0};
#if defined(_WIN32)
  GetEnvironmentVariableA(name, text, (DWORD) sizeof(text));
#else
  if (const char* v = std::getenv(name)) std::snprintf(text, sizeof(text), "%s", v);
#endif
  return text;
}

static void setVar(const char* name, const char* value) {
#if defined(_WIN32)
  SetEnvironmentVariableA(name, value);
#else
  setenv(name, value, 1);
#endif
}

static void clearVar(const char* name) { setVar(name, "0"); }

namespace fs = std::filesystem;

/** A bundle of the test's own: the fixture's binary copied from the build's
 *  bundle, and `ttl` as its manifest, with BINARY replaced by the binary's
 *  file name. Empty if it could not be made. */
static std::string writeBundle(const std::string& from, const char* leaf, std::string ttl) {
  std::error_code error;
  const fs::path dir = fs::temp_directory_path(error) /
                       (std::string(leaf) + "-" +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                        ".lv2");
  fs::remove_all(dir, error);
  if (!fs::create_directories(dir, error)) return std::string();
  std::string binary;
  for (const auto& entry : fs::directory_iterator(fs::u8path(from), error)) {
    const std::string ext = entry.path().extension().u8string();
    if (ext != ".dll" && ext != ".so" && ext != ".dylib") continue;
    binary = entry.path().filename().u8string();
    fs::copy_file(entry.path(), dir / entry.path().filename(), error);
    if (error) return std::string();
  }
  if (binary.empty()) return std::string();
  for (size_t at = ttl.find("BINARY"); at != std::string::npos; at = ttl.find("BINARY", at))
    ttl.replace(at, 6, binary);
  std::ofstream(dir / "manifest.ttl", std::ios::binary) << ttl;
  return dir.u8string();
}

static void removeBundle(const std::string& dir) {
  std::error_code error;
  if (!dir.empty()) fs::remove_all(fs::u8path(dir), error);
}

/** The atom-port misbehaviours. A sequence is what the plugin WRITES into
 *  the buffer the host gave it, and the host trusted it: an output the
 *  plugin left alone still held the last block's events, read again as new,
 *  and a size past the buffer was walked, past the end of the host's heap
 *  block. */
static void checkAtomOutput(const std::string& fixtureBundle) {
  std::printf("── LV2 atom output a plugin got wrong ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-atoms", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Atoms Fixture" ;
  lv2:binary <BINARY> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports midi:MidiEvent ; lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 1 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 2 ; lv2:symbol "mode" ; lv2:name "Mode" ;
      lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 4 ] .
)TTL");
  check(!bundle.empty(), "a bundle for the atom fixture is written");
  if (bundle.empty()) return;
  {
    const auto found = sonore::host::describeFile(bundle);
    std::unique_ptr<sonore::host::HostedPlugin> plugin =
        found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    int mode = -1;
    for (int i = 0; plugin && i < plugin->numParameters(); ++i)
      if (plugin->parameter(i).name == "Mode") mode = i;
    const bool ready = plugin && mode >= 0 && plugin->acceptsMidi() && plugin->prepare(48000.0, 64, 2);
    check(ready, "...which loads and prepares, MIDI in and out and a mode control");
    if (ready) {
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::MidiBuffer note;
      note.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 0);
      sonore::AudioBlock<float> io(ch, 2, 64);

      plugin->setParameterValue(mode, 0.0);
      plugin->process(io, &note);
      const int echoed = plugin->producedMidi().getNumEvents();
      check(echoed == 1, "a plugin echoing a note hands back one note");
      // SysEx was sent neither way, a program change went out a byte too long
      // and came back, at its own two, not at all.
      {
        sonore::MidiBuffer mixed;
        const uint8_t dump[] = {0xF0, 0x7D, 1, 2, 3, 4, 5, 6, 0xF7};
        mixed.addEvent(sonore::MidiMessage(0xC1, 42, 0), 3);
        mixed.addSysex(dump, sizeof(dump), 10);
        mixed.addEvent(sonore::MidiMessage::noteOn(0, 61, 90), 20);
        plugin->process(io, &mixed);
        const sonore::MidiBuffer& back = plugin->producedMidi();
        const bool whole = back.getNumSysex() == 1 && back.sysexBegin()->length == sizeof(dump) &&
                           back.sysexBegin()->samplePosition == 10 &&
                           std::memcmp(back.sysexData(*back.sysexBegin()), dump, sizeof(dump)) == 0;
        int program = -1;
        for (const auto& e : back)
          if (e.message.isProgramChange()) program = e.message.getProgramChangeNumber();
        char text[200];
        std::snprintf(text, sizeof(text), "SysEx goes in and comes back whole (%d back), and a program change is "
                      "its two bytes (number %d back; %s bytes heard, 14 sent)", back.getNumSysex(), program,
                      var("SONORE_LV2_ATOMS_MIDI_BYTES").c_str());
        check(whole && program == 42 && back.getNumEvents() == 2 && var("SONORE_LV2_ATOMS_MIDI_BYTES") == "14", text);
      }

      // A caller's MidiBuffer does not know how long the block is, and may
      // hold positions at or past its end. CLAP moved such an event inside;
      // LV2 handed the plugin a time past the frames run() was given.
      clearVar("SONORE_LV2_FIXTURE_LATE_EVENTS");
      sonore::MidiBuffer stray;
      stray.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 63);
      stray.addEvent(sonore::MidiMessage::noteOff(0, 60), 64);
      stray.addEvent(sonore::MidiMessage::noteOn(0, 62, 100), 1000);
      plugin->process(io, &stray);
      char late[160];
      std::snprintf(late, sizeof(late), "every event reaches the plugin inside its 64-frame block "
                    "(%s outside)", var("SONORE_LV2_FIXTURE_LATE_EVENTS").c_str());
      check(var("SONORE_LV2_FIXTURE_LATE_EVENTS") == "0", late);

      plugin->setParameterValue(mode, 1.0);
      plugin->process(io, nullptr);
      const int stale = plugin->producedMidi().getNumEvents();
      char line[200];
      std::snprintf(line, sizeof(line), "an output the plugin did not write this block hands back "
                    "nothing, not the last block's note again (%d)", stale);
      check(stale == 0, line);

      // A size of two gigabytes: walked as given, this reads off the end of
      // the host's buffer, which only a crash or a sanitizer reports.
      plugin->setParameterValue(mode, 2.0);
      plugin->process(io, nullptr);
      const int claimed = plugin->producedMidi().getNumEvents();
      std::snprintf(line, sizeof(line), "a sequence claiming more than its buffer is not walked "
                    "past it (%d events taken)", claimed);
      check(claimed <= 1, line);

      // The plugin's own word that there is something to save.
      const bool before = plugin->takeStateDirty();
      plugin->setParameterValue(mode, 4.0);
      plugin->process(io, nullptr);
      const bool said = plugin->takeStateDirty();
      check(!before && said && !plugin->takeStateDirty() && plugin->producedMidi().getNumEvents() == 0,
            "a state:StateChanged is the host's cue to save, once, and no MIDI");
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** A port index the core spec does not allow -- below zero, or past the
 *  ports the plugin declares -- in an otherwise good bundle. The host sized
 *  its control array by the highest index and wrote every control's default
 *  at its index: -1 landed four bytes BEFORE the array, in the heap's own
 *  bookkeeping, and two billion asked for 8 GB. A description like that is
 *  refused, as a missing binary is. */
static void checkPortIndices(const std::string& fixtureBundle) {
  std::printf("── LV2 port indices the spec does not allow ──\n");
  for (const char* index : {"-1", "2000000000", "3", "two"}) {
    std::string ttl = R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Atoms Fixture" ;
  lv2:binary <BINARY> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports midi:MidiEvent ; lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 1 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index INDEX ; lv2:symbol "mode" ; lv2:name "Mode" ;
      lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 2 ] .
)TTL";
    const std::string value = std::string(index) == "two" ? "\"two\"" : index;
    ttl.replace(ttl.find("INDEX"), 5, value);
    const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-index", ttl);
    bool refused = false;
    {
      const auto found = sonore::host::describeFile(bundle);
      refused = found.size() == 1 && !sonore::host::loadPlugin(found.front());
    }
    char line[160];
    std::snprintf(line, sizeof(line), "a control port at lv2:index %s, of three ports, is refused",
                  value.c_str());
    check(refused, line);
    removeBundle(bundle);
  }
}

/** An LV2 interface hears the plugin's output controls -- its meters, its
 *  gain reduction, whatever it reports -- through port_event, from the host,
 *  because it shares no memory with the plugin. This host sent the UI its
 *  INPUT controls only, so every meter in an LV2 editor it opened stood still:
 *  the SDK's own LV2 editors' among them. The fixture's interface records
 *  what it is sent; it draws nothing, so any non-null parent will do. */
static void checkEditorHearsOutputs(const std::string& fixtureBundle) {
  std::printf("── An LV2 editor hears the plugin's output controls ──\n");
#if defined(_WIN32)
  const char* uiType = "ui:WindowsUI";
#elif defined(__APPLE__)
  const char* uiType = "ui:CocoaUI";
#else
  const char* uiType = "ui:X11UI";
#endif
  std::string ttl = R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix ui: <http://lv2plug.in/ns/extensions/ui#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Atoms Fixture" ;
  lv2:binary <BINARY> ;
  ui:ui <urn:sonore:test:lv2-atoms#ui> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports midi:MidiEvent ; lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 1 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 2 ; lv2:symbol "mode" ; lv2:name "Mode" ;
      lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 2 ] ,
    [ a lv2:OutputPort , lv2:ControlPort ; lv2:index 3 ; lv2:symbol "level" ; lv2:name "Level" ] .
<urn:sonore:test:lv2-atoms#ui> a UITYPE ; ui:binary <BINARY> .
)TTL";
  ttl.replace(ttl.find("UITYPE"), 6, uiType);
  // The three places an interface may name its binary. ui:binary is "redundant
  // and deprecated: new UIs should use lv2:binary instead, however hosts must
  // still support ui:binary"; and the rest of it may be in a file of its own.
  for (const char* where : {"ui:binary <BINARY>", "lv2:binary <BINARY>",
                            "<http://www.w3.org/2000/01/rdf-schema#seeAlso> <ui.ttl>"}) {
    std::string named = ttl;
    named.replace(named.find("ui:binary <BINARY>"), 18, where);
    const std::string dir = writeBundle(fixtureBundle, "sonore-lv2-uibinary", named);
    std::string file;
    for (const auto& entry : fs::directory_iterator(fs::u8path(dir)))
      if (entry.path().extension() != ".ttl") file = entry.path().filename().u8string();
    std::ofstream(fs::u8path(dir) / "ui.ttl", std::ios::binary)
        << "<urn:sonore:test:lv2-atoms#ui> <http://lv2plug.in/ns/lv2core#binary> <" << file << "> .\n";
    const auto described = sonore::host::describeFile(dir);
    int window = 0;
    {
      auto one = described.size() == 1 ? sonore::host::loadPlugin(described.front()) : nullptr;
      const bool opens = one && one->hasEditor() && one->prepare(48000.0, 64, 2) && one->openEditor(&window);
      const std::string what = std::string("an interface opens whose binary is ") + where;
      check(opens, what.c_str());
    }
    removeBundle(dir);
  }
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-ui", ttl);
  {
    const auto found = sonore::host::describeFile(bundle);
    std::unique_ptr<sonore::host::HostedPlugin> plugin =
        found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    int mode = -1;
    for (int i = 0; plugin && i < plugin->numParameters(); ++i)
      if (plugin->parameter(i).name == "Mode") mode = i;
    int parent = 0;
    const bool open = plugin && mode >= 0 && plugin->hasEditor() &&
                      plugin->prepare(48000.0, 64, 2) && plugin->openEditor(&parent);
    check(open, "the fixture's interface opens, in any parent, as it draws nothing");
    if (open) {
      clearVar("SONORE_LV2_UI_PORT3");
      plugin->setParameterValue(mode, 1.0); // the plugin reports 0.25 + 1/8
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
      plugin->idleEditor();
      char line[160];
      std::snprintf(line, sizeof(line), "the plugin's output control reaches its interface after "
                    "a block and an idle (0.%s, expected 0.375)",
                    var("SONORE_LV2_UI_PORT3").c_str());
      check(var("SONORE_LV2_UI_PORT3") == "375", line);
      std::snprintf(line, sizeof(line), "...and the mode it was set to, an input, as before (%s)",
                    var("SONORE_LV2_UI_PORT2").c_str());
      check(var("SONORE_LV2_UI_PORT2") == "1000", line);
      plugin->closeEditor();

      // The features a window is offered: that it will be idled, its ports by
      // name, and the marks of a gesture, which the caller had from CLAP and
      // VST3 and not from here.
      const auto edited = [&] {
        std::vector<sonore::host::ParamEdit> edits;
        plugin->drainParameterEdits(edits);
        std::string text;
        for (const auto& e : edits)
          if (e.index == mode)
            text += e.kind == sonore::host::ParamEdit::Kind::kGestureBegin ? "(" :
                    e.kind == sonore::host::ParamEdit::Kind::kGestureEnd   ? ")" : "v";
        return text;
      };
      edited();
      setVar("SONORE_LV2_UI_TOUCH", "1");
      const bool again = plugin->openEditor(&parent);
      const std::string during = edited();
      plugin->closeEditor();
      const std::string after = edited();
      clearVar("SONORE_LV2_UI_TOUCH");
      const std::string given = var("SONORE_LV2_UI_FEATURES");
      std::snprintf(line, sizeof(line), "an interface is told it is idled, finds its ports by name (\"%s\")", given.c_str());
      check(again && given == "idle mode=2 none touch", line);
      std::snprintf(line, sizeof(line), "...and its gestures reach the caller: %s, and closed while held, %s",
                    during.c_str(), after.c_str());
      check(during == "(v)(" && after == ")", line);

#if !defined(_WIN32) // where a host reads a window's size, and this one has none
      // An interface that takes another size than the one asked for, and says
      // so from inside the call: the answer was written over with the request.
      setVar("SONORE_LV2_UI_SIZED", "1");
      uint32_t w = 0, h = 0;
      const bool sized = plugin->openEditor(&parent) && plugin->editorSize(w, h) && w == 400 && h == 300;
      const bool took = plugin->setEditorSize(500, 350) && plugin->editorSize(w, h);
      check(sized && took && w == 500 && h == 350, "an interface opens at its size and takes another");
      const bool nearest = plugin->setEditorSize(1000, 500) && plugin->editorSize(w, h);
      std::snprintf(line, sizeof(line), "asked for 1000x500, one that says 800x500 is that (%ux%u)", w, h);
      check(nearest && w == 800 && h == 500, line);
      const bool refused = !plugin->setEditorSize(13, 13) && plugin->editorSize(w, h);
      check(refused && w == 800 && h == 500, "...and one that refuses stays as it was");
      plugin->closeEditor();
      const bool kept = plugin->openEditor(&parent) && plugin->editorSize(w, h);
      check(kept && w == 800 && h == 500, "...also closed and opened again");
      plugin->closeEditor();
      clearVar("SONORE_LV2_UI_SIZED");
#endif
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** An interface that talks to its plugin in atoms -- a file browser, a
 *  state view, the SDK's own web interface -- writes them through
 *  write_function as atom:eventTransfer, and hears the plugin's atom
 *  outputs through port_event the same way. This host gave such an
 *  interface no urid:map to name either with, dropped every atom it wrote,
 *  and forwarded nothing the plugin sent: an LV2 editor never had its
 *  plugin's state, its held notes, or the answer to a file it loaded. */
static std::string writeEchoBundle(const std::string& fixtureBundle, const char* leaf) {
#if defined(_WIN32)
  const char* uiType = "ui:WindowsUI";
#elif defined(__APPLE__)
  const char* uiType = "ui:CocoaUI";
#else
  const char* uiType = "ui:X11UI";
#endif
  std::string ttl = R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix ui: <http://lv2plug.in/ns/extensions/ui#> .
<urn:sonore:test:lv2-echo> a lv2:Plugin ;
  doap:name "Sonore LV2 Echo Fixture" ;
  lv2:binary <BINARY> ;
  ui:ui <urn:sonore:test:lv2-echo#ui> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports <urn:sonore:test:echo#message> ;
             lv2:index 0 ; lv2:symbol "control" ; lv2:name "Control" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports <urn:sonore:test:echo#message> ;
      lv2:index 1 ; lv2:symbol "notify" ; lv2:name "Notify" ] ,
    [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 2 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 3 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] .
<urn:sonore:test:lv2-echo#ui> a UITYPE ; ui:binary <BINARY> ;
  ui:portNotification [ ui:plugin <urn:sonore:test:lv2-echo> ; lv2:symbol "notify" ;
                        ui:protocol atom:eventTransfer ] .
)TTL";
  ttl.replace(ttl.find("UITYPE"), 6, uiType);
  return writeBundle(fixtureBundle, leaf, ttl);
}

static void checkUiAtoms(const std::string& fixtureBundle) {
  std::printf("── An LV2 interface and its plugin talk in atoms ──\n");
  const std::string bundle = writeEchoBundle(fixtureBundle, "sonore-lv2-echo");
  for (const char* name :
       {"SONORE_LV2_ECHO_SEND", "SONORE_LV2_ECHO_BYTES", "SONORE_LV2_ECHO_HEARD",
        "SONORE_LV2_ECHO_INTACT", "SONORE_LV2_ECHO_LATE", "SONORE_LV2_ECHO_NO_ROOM",
        "SONORE_LV2_ECHO_UNCONNECTED", "SONORE_LV2_ECHO_UI_MAP", "SONORE_LV2_ECHO_UI_GOT",
        "SONORE_LV2_ECHO_UI_INTACT", "SONORE_LV2_ECHO_UI_LAST", "SONORE_LV2_ECHO_UI_MIDI",
        "SONORE_LV2_ECHO_UI_ODD", "SONORE_LV2_ECHO_UI_DISORDER"})
    clearVar(name);
  {
    const auto found = sonore::host::describeFile(bundle);
    std::unique_ptr<sonore::host::HostedPlugin> plugin =
        found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    int parent = 0;
    const bool open = plugin && plugin->hasEditor() && plugin->prepare(48000.0, 64, 2) &&
                      plugin->openEditor(&parent);
    check(open, "the echo fixture loads, prepares, and its interface opens");
    if (open) {
      auto n = [](const char* name) { return std::atoi(var(name).c_str()); };
      check(var("SONORE_LV2_ECHO_UI_MAP") == "1",
            "the interface is given urid:map, to name what it sends with");
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);

      // A short message and a long one, written on two ticks of the
      // interface, then a block.
      setVar("SONORE_LV2_ECHO_BYTES", "40");
      setVar("SONORE_LV2_ECHO_SEND", "1");
      plugin->idleEditor();
      setVar("SONORE_LV2_ECHO_BYTES", "3000");
      setVar("SONORE_LV2_ECHO_SEND", "1");
      plugin->idleEditor();
      plugin->process(io, nullptr);
      char line[240];
      std::snprintf(line, sizeof(line), "both atoms the interface wrote reach the plugin's atom "
                    "input at the next block, whole (%d heard, %d whole, %d outside the block)",
                    n("SONORE_LV2_ECHO_HEARD"), n("SONORE_LV2_ECHO_INTACT"),
                    n("SONORE_LV2_ECHO_LATE"));
      check(n("SONORE_LV2_ECHO_HEARD") == 2 && n("SONORE_LV2_ECHO_INTACT") == 2 &&
                n("SONORE_LV2_ECHO_LATE") == 0,
            line);
      plugin->idleEditor();
      std::snprintf(line, sizeof(line), "the plugin's echo on its notify port reaches the "
                    "interface at the next idle, an atom per event, whole and in order (%d got, "
                    "%d whole, last %d, %d malformed)", n("SONORE_LV2_ECHO_UI_GOT"),
                    n("SONORE_LV2_ECHO_UI_INTACT"), n("SONORE_LV2_ECHO_UI_LAST"),
                    n("SONORE_LV2_ECHO_UI_ODD"));
      check(n("SONORE_LV2_ECHO_UI_GOT") == 2 && n("SONORE_LV2_ECHO_UI_INTACT") == 2 &&
                n("SONORE_LV2_ECHO_UI_LAST") == 2 && n("SONORE_LV2_ECHO_UI_ODD") == 0,
            line);

      // MIDI the plugin plays is the caller's, through producedMidi(), and
      // nothing is delivered twice.
      sonore::MidiBuffer note;
      note.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 0);
      plugin->process(io, &note);
      const int midi = plugin->producedMidi().getNumEvents();
      plugin->idleEditor();
      plugin->process(io, nullptr);
      plugin->idleEditor();
      std::snprintf(line, sizeof(line), "the plugin's MIDI goes to producedMidi() (%d) and not to "
                    "the interface (%d), and no atom arrives twice (%d heard, %d got)", midi,
                    n("SONORE_LV2_ECHO_UI_MIDI"), n("SONORE_LV2_ECHO_HEARD"),
                    n("SONORE_LV2_ECHO_UI_GOT"));
      check(midi == 1 && n("SONORE_LV2_ECHO_UI_MIDI") == 0 && n("SONORE_LV2_ECHO_HEARD") == 2 &&
                n("SONORE_LV2_ECHO_UI_GOT") == 2,
            line);

      // Three hundred kilobyte messages in one tick, with no block to take
      // them: the queue is bounded, so the ones that do not fit are dropped
      // and counted -- never waited for, never torn -- and the rest arrive,
      // in order, over the blocks that follow. Twice, so each queue has
      // wrapped round its end by the second.
      for (int burst = 0; burst < 2; ++burst) {
        setVar("SONORE_LV2_ECHO_BYTES", "1000");
        setVar("SONORE_LV2_ECHO_SEND", "300");
        plugin->idleEditor();
        for (int i = 0; i < 40; ++i) {
          plugin->process(io, nullptr);
          plugin->idleEditor();
        }
      }
      const int heard = n("SONORE_LV2_ECHO_HEARD") - 2, got = n("SONORE_LV2_ECHO_UI_GOT") - 2;
      const auto* lv2 = dynamic_cast<const sonore::host::Lv2Plugin*>(plugin.get());
      const long long dropped = lv2 ? (long long) lv2->droppedUiEvents() : -1;
      std::snprintf(line, sizeof(line), "two bursts of 300 are bounded: %d reach the plugin and %d "
                    "come back, whole and in order (%d torn, %d out of order), %lld counted as "
                    "dropped", heard, got, n("SONORE_LV2_ECHO_UI_GOT") - n("SONORE_LV2_ECHO_UI_INTACT"),
                    n("SONORE_LV2_ECHO_UI_DISORDER"), dropped);
      check(heard > 0 && heard < 600 && got == heard && heard + dropped == 600 &&
                n("SONORE_LV2_ECHO_INTACT") == n("SONORE_LV2_ECHO_HEARD") &&
                n("SONORE_LV2_ECHO_UI_INTACT") == n("SONORE_LV2_ECHO_UI_GOT") &&
                n("SONORE_LV2_ECHO_UI_DISORDER") == 0 && n("SONORE_LV2_ECHO_LATE") == 0,
            line);
      plugin->closeEditor();
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** An LV2 interface's idle() answers non-zero when it has closed itself --
 *  a close box of its own, a renderer that died -- and the host is to stop
 *  calling it. This host went on calling idle() and port_event() on it at
 *  every tick, and since the interface was still "open" the caller could not
 *  open it again: an editor gone from the screen and impossible to bring
 *  back. Now it is cleaned up like one the caller closed, and opens again. */
static void checkUiClosesItself(const std::string& fixtureBundle) {
  std::printf("── An LV2 interface that closes itself ──\n");
  const std::string bundle = writeEchoBundle(fixtureBundle, "sonore-lv2-echo-close");
  for (const char* name : {"SONORE_LV2_ECHO_CLOSE", "SONORE_LV2_ECHO_SEND",
                           "SONORE_LV2_ECHO_IDLE_AFTER_CLOSE", "SONORE_LV2_ECHO_EVENTS_AFTER_CLOSE",
                           "SONORE_LV2_ECHO_UI_CLEANUPS", "SONORE_LV2_ECHO_UI_GOT"})
    clearVar(name);
  {
    const auto found = sonore::host::describeFile(bundle);
    std::unique_ptr<sonore::host::HostedPlugin> plugin =
        found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    int parent = 0;
    const bool open = plugin && plugin->prepare(48000.0, 64, 2) && plugin->openEditor(&parent);
    check(open, "the echo fixture's interface opens");
    if (open) {
      auto n = [](const char* name) { return std::atoi(var(name).c_str()); };
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      // A message on its way back to the interface when it closes, and the
      // ticks and blocks a host goes on running.
      setVar("SONORE_LV2_ECHO_SEND", "1");
      plugin->idleEditor();
      plugin->process(io, nullptr);
      setVar("SONORE_LV2_ECHO_CLOSE", "1");
      plugin->idleEditor();
      for (int i = 0; i < 5; ++i) {
        plugin->process(io, nullptr);
        plugin->idleEditor();
      }
      char line[240];
      std::snprintf(line, sizeof(line), "after its idle() says it has closed, the interface is "
                    "called no more (%d idle, %d port_event) and is cleaned up once (%d)",
                    n("SONORE_LV2_ECHO_IDLE_AFTER_CLOSE"), n("SONORE_LV2_ECHO_EVENTS_AFTER_CLOSE"),
                    n("SONORE_LV2_ECHO_UI_CLEANUPS"));
      check(n("SONORE_LV2_ECHO_IDLE_AFTER_CLOSE") == 0 &&
                n("SONORE_LV2_ECHO_EVENTS_AFTER_CLOSE") == 0 && n("SONORE_LV2_ECHO_UI_CLEANUPS") == 1,
            line);
      // Closed is closed: the caller can bring it back as it would one it
      // had closed itself, and it works.
      const bool reopened = plugin->openEditor(&parent);
      clearVar("SONORE_LV2_ECHO_UI_GOT");
      setVar("SONORE_LV2_ECHO_SEND", "1");
      plugin->idleEditor();
      plugin->process(io, nullptr);
      plugin->idleEditor();
      std::snprintf(line, sizeof(line), "the editor opens again with no closeEditor() between "
                    "(%s), and talks to its plugin (%d back)", reopened ? "yes" : "no",
                    n("SONORE_LV2_ECHO_UI_GOT"));
      check(reopened && n("SONORE_LV2_ECHO_UI_GOT") == 1, line);
      plugin->closeEditor();
      plugin->closeEditor();
      std::snprintf(line, sizeof(line), "...and the caller's close cleans that one up, once "
                    "(%d in all)", n("SONORE_LV2_ECHO_UI_CLEANUPS"));
      check(n("SONORE_LV2_ECHO_UI_CLEANUPS") == 2, line);
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** A blank node belongs to the file it is written in. A MOD device's
 *  modgui.ttl describes the plugin's ports again, as blank nodes with an
 *  lv2:index and an lv2:symbol each, and a bundle lists it beside the file
 *  with the real ports. The parser names each file's blank nodes _:sonore1,
 *  _:sonore2 and on, and the host merged the files' triples into one
 *  document -- so the GUI's second blank node and the second port were one
 *  node, with two indices, and whichever file came first said which. */
static void checkBlankNodesStayInTheirFile(const std::string& fixtureBundle) {
  std::printf("── Blank nodes in two files of one bundle ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-modgui", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .
<urn:sonore:test:lv2-ports> a lv2:Plugin ;
  lv2:binary <BINARY> ;
  rdfs:seeAlso <modgui.ttl> , <ports.ttl> .
)TTL");
  std::error_code error;
  fs::copy_file(fs::u8path(fixtureBundle) / "ports.ttl", fs::u8path(bundle) / "ports.ttl", error);
  std::ofstream(fs::u8path(bundle) / "modgui.ttl", std::ios::binary) << R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix modgui: <http://moddevices.com/ns/modgui#> .
<urn:sonore:test:lv2-ports> modgui:gui [
    modgui:brand "Sonorie" ;
    modgui:port [ lv2:index 4 ; lv2:symbol "gain" ; lv2:name "Gain" ] ,
                [ lv2:index 2 ; lv2:symbol "mod" ; lv2:name "Mod" ]
  ] .
)TTL";
  {
    clearVar("SONORE_LV2_FIXTURE_UNCONNECTED");
    const auto found = sonore::host::describeFile(bundle);
    auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    const bool ready = plugin && plugin->prepare(48000.0, 64, 2);
    if (ready) {
      std::vector<float> l(64, 0.25f), r(64, 0.25f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
    }
    char line[200];
    std::snprintf(line, sizeof(line), "a bundle whose modgui.ttl names ports as blank nodes loads "
                  "(%s), with its one parameter (%d) and every port connected (%s unconnected)",
                  ready ? "yes" : "no", plugin ? plugin->numParameters() : -1,
                  var("SONORE_LV2_FIXTURE_UNCONNECTED").c_str());
    check(ready && plugin->numParameters() == 1 &&
              var("SONORE_LV2_FIXTURE_UNCONNECTED") == "0",
          line);
  }
  removeBundle(bundle);
}

/** An LV2 latency is a float output port, and a plugin can write anything
 *  in it. The host converted it to uint32 as it found it: 1e10, which no
 *  uint32 holds, is undefined behaviour, and came back from latencySamples()
 *  as 1,410,065,408. It read the port the plugin was writing, too, from the
 *  main thread. A latency is now a number of samples below a billion, as
 *  the LADSPA side has it, read from the copy the audio thread leaves. */
/** What a plugin built with the DPF framework needs to exist: options:options,
 *  carrying its block size and rate. It refused to instantiate without them,
 *  and the host gave a plugin urid:map and nothing else. */
static void checkHostOptions(const std::string& fixtureBundle) {
  std::printf("── An LV2 plugin that will not instantiate without options:options ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-options", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix opts: <http://lv2plug.in/ns/ext/options#> .
@prefix bufsz: <http://lv2plug.in/ns/ext/buf-size#> .
@prefix urid: <http://lv2plug.in/ns/ext/urid#> .
<urn:sonore:test:lv2-options> a lv2:Plugin ;
  doap:name "Sonore LV2 Options Fixture" ;
  lv2:binary <BINARY> ;
  lv2:requiredFeature opts:options , urid:map , bufsz:boundedBlockLength ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] .
)TTL");
  for (const char* name : {"SONORE_LV2_OPTIONS_MAX", "SONORE_LV2_OPTIONS_MIN", "SONORE_LV2_OPTIONS_RATE",
                           "SONORE_LV2_OPTIONS_SEQUENCE", "SONORE_LV2_OPTIONS_BOUNDED",
                           "SONORE_LV2_OPTIONS_UNMAP"})
    clearVar(name);
  {
    const auto found = sonore::host::describeFile(bundle);
    auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    const bool ready = plugin && plugin->prepare(44100.0, 96, 2);
    check(ready, "a plugin that requires options:options instantiates and prepares");
    char line[240];
    std::snprintf(line, sizeof(line),
                  "...told its block size and rate (max %s, min %s, %s Hz, a %s-byte sequence)",
                  var("SONORE_LV2_OPTIONS_MAX").c_str(), var("SONORE_LV2_OPTIONS_MIN").c_str(),
                  var("SONORE_LV2_OPTIONS_RATE").c_str(), var("SONORE_LV2_OPTIONS_SEQUENCE").c_str());
    check(var("SONORE_LV2_OPTIONS_MAX") == "96" && var("SONORE_LV2_OPTIONS_MIN") == "1" &&
              var("SONORE_LV2_OPTIONS_RATE") == "44100" && std::atoi(var("SONORE_LV2_OPTIONS_SEQUENCE").c_str()) >= 8192,
          line);
    check(var("SONORE_LV2_OPTIONS_BOUNDED") == "1",
          "...and promised bounded block lengths, which process() keeps to");
    check(var("SONORE_LV2_OPTIONS_UNMAP") == "1", "...and given urid:unmap, answering for the same map");
    if (ready) {
      std::vector<float> l(96, 0.5f), r(96, 0.5f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 96);
      plugin->process(io, nullptr);
      check(l[95] == 0.5f, "...and runs");
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** What a sampler needs to load a file without stopping the audio: the
 *  worker extension. Without worker:schedule such a plugin does not
 *  instantiate, and the host gave none. */
static void checkHostWorker(const std::string& fixtureBundle) {
  std::printf("── An LV2 plugin that does its slow work on the host's worker ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-worker", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix work: <http://lv2plug.in/ns/ext/worker#> .
<urn:sonore:test:lv2-worker> a lv2:Plugin ;
  doap:name "Sonore LV2 Worker Fixture" ;
  lv2:binary <BINARY> ;
  lv2:requiredFeature work:schedule ;
  lv2:extensionData work:interface ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] .
)TTL");
  {
    const auto found = sonore::host::describeFile(bundle);
    auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    const bool ready = plugin && plugin->prepare(48000.0, 64, 2);
    check(ready, "a plugin that requires worker:schedule instantiates and prepares");
    if (ready) {
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      // A block every millisecond for up to two seconds, until twenty jobs
      // have come back -- the worker answers on its own thread, in its time.
      int blocks = 0;
      for (; blocks < 2000 && std::atoi(var("SONORE_LV2_WORKER_RESPONSES").c_str()) < 20; ++blocks) {
        plugin->process(io, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      char line[240];
      std::snprintf(line, sizeof(line),
                    "...its jobs are done and answered in order (%s answers to %s runs, %s wrong, "
                    "work() off the audio thread: %s)",
                    var("SONORE_LV2_WORKER_RESPONSES").c_str(), var("SONORE_LV2_WORKER_RUNS").c_str(),
                    var("SONORE_LV2_WORKER_BAD").c_str(), var("SONORE_LV2_WORKER_OFF_THREAD").c_str());
      check(std::atoi(var("SONORE_LV2_WORKER_RESPONSES").c_str()) >= 20 &&
                var("SONORE_LV2_WORKER_BAD") == "0" && var("SONORE_LV2_WORKER_OFF_THREAD") == "1",
            line);
      check(var("SONORE_LV2_WORKER_END_RUNS") == var("SONORE_LV2_WORKER_RUNS"),
            "...and end_run() follows every run()");
      plugin->release();
    }
    // Destroyed here with work possibly still queued: the worker stops
    // before the instance goes.
  }
  removeBundle(bundle);

  // The ring between the two threads, round its end many times: messages of
  // every length from 0 to 40 bytes through 100 bytes of room, each one
  // checked whole, and one too long for the room refused.
  {
    sonore::host::detail::HostLv2WorkRing ring;
    ring.allocate(100);
    std::vector<uint8_t> out(ring.capacity());
    int whole = 0, total = 0;
    uint8_t pattern[64];
    for (int n = 0; n < 2000; ++n) {
      const uint32_t length = (uint32_t) (n % 41);
      for (uint32_t i = 0; i < length; ++i) pattern[i] = (uint8_t) (n * 7 + i);
      if (!ring.write(length, pattern)) continue;
      ++total;
      uint32_t got = 0;
      if (ring.read(out.data(), &got) && got == length && std::memcmp(out.data(), pattern, length) == 0)
        ++whole;
    }
    char line[160];
    std::snprintf(line, sizeof(line), "the worker's ring keeps every message whole round its end "
                  "(%d of %d)", whole, total);
    check(total == 2000 && whole == total, line);
    check(!ring.write(97, pattern), "...and refuses one longer than its room");
  }
}

static void checkLatencyPort(const std::string& fixtureBundle) {
  std::printf("── An LV2 latency port that holds no number of samples ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-latency", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Atoms Fixture" ;
  lv2:binary <BINARY> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports midi:MidiEvent ; lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 1 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 2 ; lv2:symbol "mode" ; lv2:name "Mode" ;
      lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 3 ] ,
    [ a lv2:OutputPort , lv2:ControlPort ; lv2:index 3 ; lv2:symbol "latency" ;
      lv2:name "Latency" ] .
)TTL");
  {
    const auto found = sonore::host::describeFile(bundle);
    auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    int mode = -1;
    for (int i = 0; plugin && i < plugin->numParameters(); ++i)
      if (plugin->parameter(i).name == "Mode") mode = i;
    const bool ready = plugin && mode >= 0 && plugin->prepare(48000.0, 64, 2);
    check(ready, "the fixture with a latency port loads and prepares");
    if (ready) {
      plugin->setParameterValue(mode, 3.0);
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
      char line[160];
      std::snprintf(line, sizeof(line), "a latency port reading 1e10 is no latency (%u samples "
                    "reported)", plugin->latencySamples());
      check(plugin->latencySamples() == 0, line);
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** The host's own ports, named by what they ARE -- lv2:designation -- and not
 *  by their symbols, which the bundle chooses. The DPF framework calls the
 *  first two "lv2_latency" and "lv2_enabled"; the host looked for "latency",
 *  "enabled" and "freewheel" alone, so such a plugin reported no latency --
 *  a graph did not compensate it -- had no bypass, and listed the host's
 *  switches among its user's parameters. The fixture's port 3 reports
 *  0.25 + mode / 8: mode 512 is 64 samples. */
static void checkDesignatedPorts(const std::string& fixtureBundle) {
  std::printf("── LV2 ports the host drives, known by their designation ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-designated", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Designated Fixture" ;
  lv2:binary <BINARY> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports midi:MidiEvent ; lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
      atom:supports midi:MidiEvent ; lv2:index 1 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 2 ; lv2:symbol "mode" ; lv2:name "Mode" ;
      lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 1000 ;
      lv2:portProperty <http://lv2plug.in/ns/ext/port-props#notAutomatic> ,
        <http://lv2plug.in/ns/ext/port-props#notOnGUI> ] ,
    [ a lv2:OutputPort , lv2:ControlPort ; lv2:index 3 ; lv2:symbol "lv2_latency" ;
      lv2:name "Latency" ; lv2:designation lv2:latency ;
      lv2:portProperty lv2:reportsLatency , lv2:integer ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 4 ; lv2:symbol "lv2_enabled" ;
      lv2:name "Enabled" ; lv2:default 1 ; lv2:minimum 0 ; lv2:maximum 1 ;
      lv2:designation lv2:enabled ; lv2:portProperty lv2:toggled ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 5 ; lv2:symbol "lv2_freewheel" ;
      lv2:name "Freewheel" ; lv2:default 0 ; lv2:minimum 0 ; lv2:maximum 1 ;
      lv2:designation lv2:freeWheeling ; lv2:portProperty lv2:toggled ] .
)TTL");
  check(!bundle.empty(), "a bundle whose host ports are named as DPF names them is written");
  if (bundle.empty()) return;
  {
    const auto found = sonore::host::describeFile(bundle);
    auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    int mode = -1;
    std::string names;
    for (int i = 0; plugin && i < plugin->numParameters(); ++i) {
      if (plugin->parameter(i).name == "Mode") mode = i;
      names += (names.empty() ? "" : ", ") + plugin->parameter(i).name;
    }
    const bool ready = plugin && mode >= 0 && plugin->prepare(48000.0, 64, 2);
    check(ready, "...which loads and prepares");
    char line[240];
    std::snprintf(line, sizeof(line), "...and lists only the plugin's own control (%s)",
                  names.c_str());
    check(plugin && plugin->numParameters() == 1, line);
    check(mode >= 0 && !plugin->parameter(mode).automatable && plugin->parameter(mode).hidden &&
              !plugin->parameter(mode).readOnly,
          "...which its bundle says is not for automation, nor to be shown");
    if (ready) {
      plugin->setParameterValue(mode, 512.0);
      std::vector<float> l(64, 0.0f), r(64, 0.0f);
      float* ch[2] = {l.data(), r.data()};
      sonore::AudioBlock<float> io(ch, 2, 64);
      plugin->process(io, nullptr);
      std::snprintf(line, sizeof(line), "a latency port designated lv2:latency is the latency "
                    "(%u samples, 64 written)", plugin->latencySamples());
      check(plugin->latencySamples() == 64, line);
      const bool bypassed = plugin->setBypassed(true) && plugin->isBypassed();
      std::snprintf(line, sizeof(line), "a port designated lv2:enabled is the bypass (has one: %s, "
                    "bypassed: %s)", plugin->hasBypass() ? "yes" : "no", bypassed ? "yes" : "no");
      check(plugin->hasBypass() && bypassed, line);
      plugin->setBypassed(false);
      check(!plugin->isBypassed(), "...and switching it back un-bypasses");
      plugin->release();
    }
  }
  removeBundle(bundle);
}

/** A file in a plugin's state. LV2's own example sampler, and the convolvers
 *  and samplers written after it, save and restore one only through
 *  state:mapPath, which this host did not have: the session was said to be
 *  saved, and the sample was not in it. */
static void checkStateFiles(const std::string& fixtureBundle) {
  std::printf("── A file in an LV2 plugin's state ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-files", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix state: <http://lv2plug.in/ns/ext/state#> .
<urn:sonore:test:lv2-files> a lv2:Plugin ;
  doap:name "Sonore LV2 Files Fixture" ;
  lv2:binary <BINARY> ;
  lv2:requiredFeature state:mapPath ;
  lv2:extensionData state:interface ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] .
)TTL");
  {
    const auto found = sonore::host::describeFile(bundle);
    const auto load = [&] { return found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr; };
    const std::string sample = "/music/kits/snare 1.wav";
    setVar("SONORE_LV2_FILES_START", sample.c_str());
    auto plugin = load();
    std::vector<uint8_t> blob;
    const bool saved = plugin && plugin->prepare(48000.0, 64, 2) && plugin->saveState(blob);
    check(saved, "a plugin that requires state:mapPath loads, and saves");
    setVar("SONORE_LV2_FILES_START", ""); // from here on only a state can say which
    char line[400];
    if (saved) {
      setVar("SONORE_LV2_FILES_NOW", "");
      plugin->prepare(48000.0, 256, 2);
      std::snprintf(line, sizeof(line), "prepared again, for other blocks, it has its file (\"%s\")",
                    var("SONORE_LV2_FILES_NOW").c_str());
      check(var("SONORE_LV2_FILES_NOW") == sample, line);
      setVar("SONORE_LV2_FILES_NOW", "");
      auto reopened = load();
      const bool restored = reopened && reopened->loadState(blob.data(), blob.size()) &&
                            reopened->prepare(48000.0, 64, 2);
      std::snprintf(line, sizeof(line), "...and in the session opened again (\"%s\")",
                    var("SONORE_LV2_FILES_NOW").c_str());
      check(restored && var("SONORE_LV2_FILES_NOW") == sample, line);
      const std::string beside = var("SONORE_LV2_FILES_BESIDE");
      std::snprintf(line, sizeof(line), "...where a path that does not say where from is in the bundle (\"%s\")",
                    beside.c_str());
      check(beside == bundle + "/kits/kick.wav", line);
    }
  }
  removeBundle(bundle);
}

/** URIDs inside the values of a plugin's state. A choice kept as an atom:URID
 *  was saved as the number it had, and numbers are handed out in the order
 *  they are asked for: a session loaded before prepare(), as a graph's is, had
 *  another choice in it. So had the type of an atom:Vector's elements. */
static void checkStateIds(const std::string& fixtureBundle) {
  std::printf("── URIDs in the values of an LV2 plugin's state ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-ids", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix state: <http://lv2plug.in/ns/ext/state#> .
<urn:sonore:test:lv2-ids> a lv2:Plugin ;
  doap:name "Sonore LV2 Ids Fixture" ;
  lv2:binary <BINARY> ;
  lv2:extensionData state:interface ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] .
)TTL");
  const auto found = sonore::host::describeFile(bundle);
  const auto load = [&] { return found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr; };
  char line[300];
  using Bytes = std::vector<uint8_t>;
  Bytes blob;
  setVar("SONORE_LV2_IDS_START", "2");
  setVar("SONORE_LV2_IDS_AHEAD", "0");
  {
    auto plugin = load();
    if (!plugin || !plugin->prepare(48000.0, 64, 2) || !plugin->saveState(blob)) {
      check(false, "a plugin with URIDs in its state loads, and saves");
      removeBundle(bundle);
      return;
    }
  }
  setVar("SONORE_LV2_IDS_START", "0"); // from here on only a state can say which
  /** What the plugin finds in `state`, loaded before or after prepare(), with
   *  so many URIs mapped ahead of its own. */
  const auto opened = [&](const Bytes& state, bool before, const char* ahead) {
    setVar("SONORE_LV2_IDS_NOW", "nothing");
    setVar("SONORE_LV2_IDS_AHEAD", ahead);
    auto plugin = load();
    const auto take = [&] { return plugin->loadState(state.data(), state.size()); };
    if (!plugin || (before && !take()) || !plugin->prepare(48000.0, 64, 2) || (!before && !take()))
      return std::string("refused");
    return var("SONORE_LV2_IDS_NOW");
  };
  const std::string early = opened(blob, true, "0"), late = opened(blob, false, "0"),
                    others = opened(blob, true, "9"), othersLate = opened(blob, false, "9");
  std::snprintf(line, sizeof(line), "a choice and what is in a tuple come back, loaded before prepare() (\"%s\") and "
                "after (\"%s\")", early.c_str(), late.c_str());
  check(early == "2 same" && late == "2 same", line);
  std::snprintf(line, sizeof(line), "...and where every URI has another number (\"%s\", \"%s\")", others.c_str(),
                othersLate.c_str());
  check(others == "2 same" && othersLate == "2 same", line);

  // Saved again by a plugin that was given it and never prepared, and by one
  // that was, over and over.
  {
    auto held = load();
    Bytes again;
    check(held && held->loadState(blob.data(), blob.size()) && held->saveState(again) &&
              again.size() == blob.size() && opened(again, true, "5") == "2 same",
          "saved again before there is an instance, it says the same");
    bool steady = true;
    for (int i = 0; i < 4; ++i) {
      setVar("SONORE_LV2_IDS_AHEAD", i % 2 ? "3" : "11");
      auto plugin = load();
      steady = steady && plugin && plugin->loadState(again.data(), again.size()) &&
               plugin->prepare(48000.0, 64, 2) && plugin->saveState(again) && again.size() == blob.size();
    }
    check(steady && opened(again, true, "0") == "2 same", "...and so it does after many sessions, no longer than at first");
  }

  // Through a graph.
  {
    using sonore::host::PluginGraph;
    setVar("SONORE_LV2_IDS_AHEAD", "0");
    setVar("SONORE_LV2_IDS_START", "1");
    PluginGraph first, second;
    first.addNode(load());
    Bytes session;
    const bool saved = first.prepare(48000.0, 64, 2) && first.saveState(session);
    setVar("SONORE_LV2_IDS_START", "0");
    setVar("SONORE_LV2_IDS_NOW", "nothing");
    const bool back = saved &&
                      second.loadState(session.data(), session.size(),
                                       [&](const sonore::host::PluginDescription&) { return load(); }) &&
                      second.prepare(48000.0, 64, 2);
    std::snprintf(line, sizeof(line), "a graph opened again has the plugin's choice (\"%s\")",
                  var("SONORE_LV2_IDS_NOW").c_str());
    check(back && var("SONORE_LV2_IDS_NOW") == "1 same", line);
  }

  // The names of the ids are at the end, after what a build from before them
  // reads. Without them it is a session from before, and opens as it did.
  const char symbols[] = {'S', 'Y', 'M', 'B', 0, 0, 0, 0}, mark[] = {'U', 'R', 'I', 'D'};
  const auto last = std::search(blob.begin(), blob.end(), symbols, symbols + 8);
  const Bytes older(blob.begin(), last == blob.end() ? last : last + 8);
  setVar("SONORE_LV2_IDS_AHEAD", "0");
  check(blob.size() > older.size() + 4 && std::equal(mark, mark + 4, blob.begin() + (ptrdiff_t) older.size()) &&
            opened(older, false, "0") == "2 same" && opened(older, true, "0") != "refused",
        "a session from before the names opens as it did");
  auto plugin = load();
  bool refused = plugin && plugin->prepare(48000.0, 64, 2);
  for (size_t cut = older.size() + 4; cut < blob.size(); ++cut)
    refused = refused && !plugin->loadState(blob.data(), cut);
  check(refused, "a session cut inside the names is refused");
  // Damaged anywhere: taken or refused, and nothing read past its end.
  uint32_t seed = 1;
  size_t taken = 0;
  for (int i = 0; plugin && i < 4000; ++i) {
    Bytes bad = blob;
    for (int n = 0; n <= i % 3; ++n) {
      seed = seed * 1664525u + 1013904223u;
      bad[(seed >> 8) % bad.size()] = (uint8_t) ((seed & 1) ? seed >> 24 : (seed >> 24) % 12);
    }
    taken += plugin->loadState(bad.data(), bad.size()) ? 1 : 0;
  }
  std::snprintf(line, sizeof(line), "4000 damaged ones are taken or refused (%d taken), and the good one after them",
                (int) taken);
  check(plugin && plugin->loadState(blob.data(), blob.size()) && var("SONORE_LV2_IDS_NOW") == "2 same", line);
  // A tuple in a tuple in a tuple, a hundred thousand deep: a walk that
  // followed it all the way would run out of stack.
  {
    size_t tuple = 0;
    const std::string kind = "http://lv2plug.in/ns/ext/atom#Tuple";
    const auto word = [](Bytes& out, uint32_t v) {
      for (int i = 0; i < 4; ++i) out.push_back((uint8_t) (v >> (8 * i)));
    };
    const uint32_t deep = 100000;
    Bytes nested;
    word(nested, 0); // no controls
    word(nested, 1);
    word(nested, 9);
    for (const char c : std::string("urn:a:key")) nested.push_back((uint8_t) c);
    word(nested, (uint32_t) kind.size());
    nested.insert(nested.end(), kind.begin(), kind.end());
    word(nested, deep * 8);
    for (uint32_t i = 1; i <= deep; ++i, ++tuple) {
      const uint32_t header[2] = {(deep - i) * 8, 7};
      const auto* h = reinterpret_cast<const uint8_t*>(header);
      nested.insert(nested.end(), h, h + sizeof(header));
    }
    nested.insert(nested.end(), mark, mark + 4);
    word(nested, 1);
    word(nested, 7);
    word(nested, (uint32_t) kind.size());
    nested.insert(nested.end(), kind.begin(), kind.end());
    auto fresh = load();
    Bytes back;
    check(fresh && fresh->loadState(nested.data(), nested.size()) && fresh->saveState(back) &&
              back.size() >= tuple * 8,
          "atoms nested without end are kept as they are");
  }
  plugin.reset();
  removeBundle(bundle);
}

/** A state restored while the audio runs. LV2's restore() "MUST NOT be
 *  called concurrently with any other function on the same plugin
 *  instance" -- unlike CLAP's state load and VST3's setState, which a plugin
 *  must take beside its process() -- and the host called it from the main
 *  thread straight into a plugin the audio thread was running, and its
 *  worker working: a sampler that swaps its sample in restore() swapped it
 *  under its own run(). The fixture counts every meeting. */
static void checkRestoreAlone(const std::string& fixtureBundle) {
  std::printf("── An LV2 state restored while the audio runs ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-state", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix work: <http://lv2plug.in/ns/ext/worker#> .
@prefix state: <http://lv2plug.in/ns/ext/state#> .
<urn:sonore:test:lv2-state> a lv2:Plugin ;
  doap:name "Sonore LV2 State Fixture" ;
  lv2:binary <BINARY> ;
  lv2:requiredFeature work:schedule ;
  lv2:extensionData state:interface , work:interface ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] .
)TTL");
  check(!bundle.empty(), "a bundle for the state fixture is written");
  if (bundle.empty()) return;
  {
    const auto found = sonore::host::describeFile(bundle);
    auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
    const bool ready = plugin && plugin->prepare(48000.0, 64, 2);
    std::vector<uint8_t> blob;
    const bool saved = ready && plugin->saveState(blob);
    check(ready && saved, "...which loads, prepares and saves its state");
    if (ready && saved) {
      std::atomic<bool> stop{false};
      std::atomic<int> blocks{0};
      std::thread audio([&] {
        std::vector<float> l(64, 0.5f), r(64, 0.5f);
        float* ch[2] = {l.data(), r.data()};
        sonore::AudioBlock<float> io(ch, 2, 64);
        while (!stop.load()) {
          plugin->process(io, nullptr);
          // A reset now and then, from the thread that calls process(), as
          // a host's transport does: its deactivate() and activate() are no
          // more allowed beside a restore() or a work() than run() is.
          if (blocks.fetch_add(1) % 50 == 49) plugin->reset();
        }
      });
      setVar("SONORE_LV2_STATE_ACTIVATIONS", "0");
      int loaded = 0, resaved = 0;
      std::vector<double> waits;
      for (int i = 0; i < 40; ++i) {
        const auto start = std::chrono::steady_clock::now();
        if (plugin->loadState(blob.data(), blob.size())) ++loaded;
        const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - start;
        waits.push_back(took.count());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        // An autosave, which the format lets run beside a run() and a work()
        // but not beside a reset's two calls.
        std::vector<uint8_t> again;
        if (plugin->saveState(again)) ++resaved;
      }
      const int before = blocks.load();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      stop.store(true);
      audio.join();
      const int after = blocks.load();
      plugin->release();
      plugin.reset(); // its last count, from cleanup()
      char line[240];
      std::snprintf(line, sizeof(line), "40 restores while the audio runs and resets (%d taken, %s seen, "
                    "%s activations), and none of them beside a run(), a work() or a reset's "
                    "deactivate() and activate(), nor these beside a save() (%s overlaps)", loaded,
                    var("SONORE_LV2_STATE_RESTORES").c_str(), var("SONORE_LV2_STATE_ACTIVATIONS").c_str(),
                    var("SONORE_LV2_STATE_OVERLAPS").c_str());
      check(loaded == 40 && resaved == 40 && var("SONORE_LV2_STATE_RESTORES") == "40" &&
                std::atoi(var("SONORE_LV2_STATE_ACTIVATIONS").c_str()) > 1 &&
                var("SONORE_LV2_STATE_OVERLAPS") == "0",
            line);
      // And each waits for the block and the job under way, no more, with an
      // audio thread that never pauses -- an offline render -- and a worker
      // always busy. Waiting its turn for the instance and the worker's lock,
      // a restore lost every race to a thread that took them straight back:
      // seconds a load, 168 s for these 40 on a busy machine. That was every
      // one of them, so it is the middle one that is judged: the longest of 40
      // is whatever else the machine was doing, 180 ms once with nothing wrong.
      std::sort(waits.begin(), waits.end());
      std::snprintf(line, sizeof(line), "...and none of them waits on the audio thread or the "
                    "worker (half took %.1f ms or less, the longest %.1f; its own restore() takes 2)",
                    waits[waits.size() / 2], waits.back());
      check(waits[waits.size() / 2] < 100.0, line);
      std::snprintf(line, sizeof(line), "...and the audio went on, before and after them (%d blocks, "
                    "%d after the last; %s run by the plugin)", after, after - before,
                    var("SONORE_LV2_STATE_RUNS").c_str());
      check(before > 0 && after > before && std::atoi(var("SONORE_LV2_STATE_RUNS").c_str()) > 1000, line);
    }
  }
  removeBundle(bundle);
}

/** A plugin's update may add controls and renumber its ports; a session saved
 *  before it still opens, each value on the control it was for. */
static void checkStateAcrossVersions(const std::string& fixtureBundle) {
  std::printf("\n-- a session across an update of the plugin --\n");
  const auto load = [&](const char* leaf, const char* controls) {
    const std::string bundle = writeBundle(fixtureBundle, leaf, std::string(R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Versions" ;
  lv2:binary <BINARY> ;
  lv2:port )TTL") + controls + " .\n");
    const auto found = sonore::host::describeFile(bundle);
    return found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
  };
#define CONTROL(index, symbol, value)                                                            \
  "[ a lv2:ControlPort , lv2:InputPort ; lv2:index " index " ; lv2:symbol \"" symbol              \
  "\" ; lv2:name \"" symbol "\" ; lv2:default " value " ; lv2:minimum 0.0 ; lv2:maximum 10.0 ]"
  auto first = load("sonore-lv2-v1", CONTROL("0", "gain", "1.0") " , " CONTROL("1", "tone", "2.0"));
  auto second = load("sonore-lv2-v2", CONTROL("0", "drive", "3.0") " , " CONTROL("1", "tone", "2.0") " , "
                                          CONTROL("2", "gain", "1.0"));
  auto other = load("sonore-lv2-v3", CONTROL("0", "size", "4.0") " , " CONTROL("1", "decay", "5.0"));
#undef CONTROL
  check(first && second && other && first->numParameters() == 2 && second->numParameters() == 3,
        "two versions of a plugin and a stranger load");
  if (!first || !second || !other) return;
  const auto value = [](sonore::host::HostedPlugin& plugin, const std::string& name) {
    for (int i = 0; i < plugin.numParameters(); ++i)
      if (plugin.parameter(i).name == name) return plugin.parameterValue(i);
    return -1.0;
  };
  check(first->parameter(0).symbol == "gain" && first->parameter(0).id == 0 &&
            second->parameter(2).symbol == "gain" && second->parameter(2).id == 2,
        "a control's symbol is the same in both, where its id is not");
  first->setParameterValue(0, 7.0);
  first->setParameterValue(1, 8.0);
  std::vector<uint8_t> blob;
  check(first->saveState(blob), "the first saves");
  second->setParameterValue(0, 9.0);
  check(second->loadState(blob.data(), blob.size()) && value(*second, "gain") == 7.0 &&
            value(*second, "tone") == 8.0 && value(*second, "drive") == 3.0,
        "the second opens that: each value on its own control, and the new one at its default");
  std::vector<uint8_t> newer;
  first->setParameterValue(0, 0.0);
  check(second->saveState(newer) && first->loadState(newer.data(), newer.size()) &&
            value(*first, "gain") == 7.0 && value(*first, "tone") == 8.0,
        "...and back in the first, which has no such control");
  check(!other->loadState(blob.data(), blob.size()) && value(*other, "size") == 4.0,
        "a plugin none of whose controls it names refuses it");

  // As it was written before there were names: two values and no properties.
  std::vector<uint8_t> old(blob.begin(), blob.begin() + 16);
  first->setParameterValue(0, 0.0);
  check(first->loadState(old.data(), old.size()) && value(*first, "gain") == 7.0 &&
            value(*first, "tone") == 8.0,
        "a session from before the names opens as it did");
  check(!second->loadState(old.data(), old.size()), "...and only where it fits");
  bool refused = true; // from past the four bytes that say names follow
  for (size_t cut = 20; cut < blob.size(); ++cut) refused = refused && !first->loadState(blob.data(), cut);
  check(refused, "a session cut inside the names is refused");
}

/** The ranges that are fractions of the sample rate, and the ones a bundle
 *  gives one end of. The atoms plugin again: its meter says what its "mode"
 *  control was, 0.25 + mode / 8. It also logs as it is made. */
static void checkRanges(const std::string& fixtureBundle) {
  std::printf("── LV2 ranges, by the sample rate and with an end missing ──\n");
  const std::string head = R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix midi: <http://lv2plug.in/ns/ext/midi#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix rsz: <http://lv2plug.in/ns/ext/resize-port#> .
<urn:sonore:test:lv2-atoms> a lv2:Plugin ;
  doap:name "Sonore LV2 Atoms Fixture" ;
  lv2:requiredFeature <http://lv2plug.in/ns/ext/log#log> ;
  lv2:binary <BINARY> ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ;
             atom:supports midi:MidiEvent ; lv2:index 0 ; lv2:symbol "midi_in" ; lv2:name "MIDI In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ; rsz:minimumSize 200001 ;
      atom:supports midi:MidiEvent ; lv2:index 1 ; lv2:symbol "midi_out" ; lv2:name "MIDI Out" ] ,
    [ a lv2:OutputPort , lv2:ControlPort ; lv2:index 3 ; lv2:symbol "level" ; lv2:name "Level" ;
      lv2:minimum 0 ; lv2:maximum 100000 ] ,
    [ a lv2:InputPort , lv2:ControlPort ; lv2:index 2 ; lv2:symbol "mode" ; lv2:name "Mode" ;
)TTL";
  struct Logged {
    int warnings = 0;
    std::string text;
  } logged;
  sonore::host::setPluginLog(
      [](void* context, const char*, sonore::host::PluginLogLevel level, const char* message) {
        auto* l = static_cast<Logged*>(context);
        l->warnings += level == sonore::host::PluginLogLevel::kWarning;
        l->text = message;
      },
      &logged);
  char line[300];
  std::vector<float> l(64, 0.0f), r(64, 0.0f);
  float* ch[2] = {l.data(), r.data()};
  sonore::AudioBlock<float> io(ch, 2, 64);
  const auto load = [&](const std::string& bundle) {
    const auto found = sonore::host::describeFile(bundle);
    return found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
  };
  /** What the plugin found in its port, by its meter. */
  const auto heard = [&](sonore::host::HostedPlugin& plugin) {
    plugin.process(io, nullptr);
    return (plugin.parameterValue(1) - 0.25) * 8.0;
  };

  const std::string rate = writeBundle(
      fixtureBundle, "sonore-lv2-rate",
      head + "lv2:portProperty lv2:sampleRate ; lv2:default 0.25 ; lv2:minimum 0.0 ; lv2:maximum 0.5 ] .\n");
  {
    auto plugin = load(rate);
    check(plugin && plugin->numParameters() == 2, "a plugin that requires log:log loads");
    if (plugin && plugin->numParameters() == 2) {
      const auto& p = plugin->parameter(0);
      plugin->prepare(44100.0, 64, 2);
      const double at = heard(*plugin);
      std::snprintf(line, sizeof(line), "a range that is a fraction of the rate is one: 0.25 of 0 to 0.5 is "
                    "%.0f of %.0f to %.0f at 44.1 kHz, and the plugin hears %.0f", p.defaultValue, p.minValue,
                    p.maxValue, at);
      check(p.minValue == 0.0 && p.maxValue == 22050.0 && p.defaultValue == 11025.0 && at == 11025.0, line);
      const int room = std::atoi(var("SONORE_LV2_ATOMS_ROOM").c_str());
      std::snprintf(line, sizeof(line), "an atom port that says it needs 200001 bytes has them (%d)", room);
      check(room >= 200001 - 8, line);
      std::snprintf(line, sizeof(line), "...and what it logs is the application's (\"%s\")", logged.text.c_str());
      check(logged.warnings == 1 && logged.text == "3 atoms in here", line);
      plugin->takeParameterInfoChanged();
      plugin->prepare(96000.0, 64, 2);
      const double untouched = heard(*plugin);
      const bool told = plugin->takeParameterInfoChanged() && !plugin->takeParameterInfoChanged();
      std::snprintf(line, sizeof(line), "at 96 kHz it goes to %.0f, one nobody set follows it to %.0f, and the "
                    "caller is told once", p.maxValue, untouched);
      check(told && p.maxValue == 48000.0 && untouched == 24000.0, line);

      plugin->setParameterValue(0, 40000.0);
      std::vector<uint8_t> session;
      plugin->saveState(session);
      auto again = load(rate);
      const bool restored = again && again->loadState(session.data(), session.size());
      const double before = restored ? again->parameterValue(0) : -1.0;
      if (again) again->prepare(96000.0, 64, 2);
      const double after = again ? heard(*again) : -1.0;
      std::snprintf(line, sizeof(line), "a 96 kHz session restored before prepare() keeps its 40000 (%.0f, then "
                    "%.0f)", before, after);
      check(restored && before == 40000.0 && after == 40000.0, line);
      if (again) {
        again->prepare(48000.0, 64, 2);
        const double low = heard(*again);
        again->prepare(96000.0, 64, 2);
        const double back = heard(*again);
        std::snprintf(line, sizeof(line), "...held to %.0f at 48 kHz, and back at %.0f at 96", low, back);
        check(low == 24000.0 && back == 40000.0, line);
      }
    }
  }
  removeBundle(rate);

  const struct {
    const char* ttl;
    double low, high, def;
    const char* what;
  } open[] = {
      {"lv2:minimum 20 ] .\n", 20.0, 21.0, 20.0, "from 20 up, no default"},
      {"lv2:maximum -8 ] .\n", -9.0, -8.0, -9.0, "up to -8, no default"},
      {"lv2:default 440 ; lv2:minimum 16 ] .\n", 16.0, 440.0, 440.0, "from 16 up, at 440"},
      {"lv2:portProperty lv2:sampleRate ; lv2:default 1000 ; lv2:minimum 0 ; lv2:maximum 0.5 ] .\n", 0.0, 24000.0,
       1000.0, "a default that is a value beside bounds that are fractions"},
  };
  for (const auto& o : open) {
    const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-open", head + o.ttl);
    {
      auto plugin = load(bundle);
      const bool ready = plugin && plugin->numParameters() == 2 && plugin->prepare(48000.0, 64, 2);
      const sonore::host::HostedParam p = ready ? plugin->parameter(0) : sonore::host::HostedParam();
      const double at = ready ? heard(*plugin) : -1e9;
      std::snprintf(line, sizeof(line), "%s: %.0f to %.0f, at %.0f", o.what, p.minValue, p.maxValue, at);
      check(ready && p.minValue == o.low && p.maxValue == o.high && p.defaultValue == o.def && at == o.def, line);
    }
    removeBundle(bundle);
  }
  sonore::host::setPluginLog(nullptr);
}

/** The settings that are no port: patch:writable and patch:readable. */
static void checkSettings(const std::string& fixtureBundle) {
  std::printf("── LV2 settings that are not ports ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-settings", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix patch: <http://lv2plug.in/ns/ext/patch#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .
@prefix s: <urn:sonore:test:lv2-settings#> .
s:sample a lv2:Parameter ; rdfs:label "Sample" ; rdfs:comment "The file it plays" ; rdfs:range atom:Path .
s:depth a lv2:Parameter ; rdfs:label "Depth" ; rdfs:range atom:Float ; lv2:minimum 0.0 ; lv2:maximum 1.0 .
s:blocks a lv2:Parameter ; rdfs:range atom:Int .
s:shape a lv2:Parameter ; rdfs:label "Shape" ; rdfs:range atom:Vector .
<urn:sonore:test:lv2-settings> a lv2:Plugin ;
  doap:name "Sonore LV2 Settings Fixture" ;
  lv2:binary <BINARY> ;
  patch:writable s:sample , s:depth , s:shape ;
  patch:readable s:sample , s:blocks ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ; atom:supports patch:Message ;
             lv2:designation lv2:control ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ; atom:supports patch:Message ;
      lv2:designation lv2:control ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] .
)TTL");
  using Type = sonore::host::HostedProperty::Type;
  using Value = sonore::host::HostedPropertyValue;
  char line[300];
  std::vector<float> l(64, 0.0f), r(64, 0.0f);
  float* ch[2] = {l.data(), r.data()};
  sonore::AudioBlock<float> io(ch, 2, 64);
  const auto load = [&] {
    const auto found = sonore::host::describeFile(bundle);
    return found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
  };
  const auto file = [](const char* path) {
    Value v;
    v.text = path;
    return v;
  };
  const auto number = [](double x) {
    Value v;
    v.number = x;
    return v;
  };
  setVar("SONORE_LV2_SETTINGS_FILE", "");
  clearVar("SONORE_LV2_SETTINGS_PICK");
  {
    auto plugin = load();
    const int count = plugin ? plugin->numProperties() : -1;
    std::snprintf(line, sizeof(line), "three settings of a type a host can show, of four (%d)", count);
    check(count == 3, line);
    if (count != 3) {
      removeBundle(bundle);
      return;
    }
    const auto &sample = plugin->property(0), &depth = plugin->property(1), &blocks = plugin->property(2);
    check(sample.name == "Sample" && sample.type == Type::kPath && !sample.readOnly &&
              sample.description == "The file it plays" && sample.uri == "urn:sonore:test:lv2-settings#sample",
          "a file: its name, what it is for, and that it can be set");
    check(depth.type == Type::kFloat && depth.hasMin && depth.hasMax && depth.maxValue == 1.0 &&
              blocks.type == Type::kInt && blocks.readOnly && blocks.name == "blocks",
          "a number with its range, and one only the plugin changes");

    plugin->prepare(48000.0, 64, 2);
    plugin->process(io, nullptr);
    std::vector<int> changed;
    plugin->drainPropertyChanges(changed);
    std::snprintf(line, sizeof(line), "asked by prepare(), it says what they are: depth %.2f, %.0f block",
                  plugin->propertyValue(1).number, plugin->propertyValue(2).number);
    check(changed == std::vector<int>({1, 2}) && plugin->propertyValue(1).number == 0.25 &&
              plugin->propertyValue(2).number == 1.0,
          line);

    const char* path = "/samples/caf\xc3\xa9 one.wav";
    const bool set = plugin->setPropertyValue(0, file(path)) && plugin->setPropertyValue(1, number(7.0));
    std::vector<uint8_t> early;
    plugin->saveState(early);
    plugin->process(io, nullptr);
    changed.clear();
    const size_t mine = plugin->drainPropertyChanges(changed);
    std::snprintf(line, sizeof(line), "a file set is the plugin's at the next block (%s), and no news",
                  var("SONORE_LV2_SETTINGS_FILE").c_str());
    check(set && var("SONORE_LV2_SETTINGS_FILE") == path && mine == 0, line);
    check(plugin->propertyValue(1).number == 1.0, "a number past its range is held to it");
    check(!plugin->setPropertyValue(2, number(3.0)) && !plugin->setPropertyValue(3, number(3.0)) &&
              !plugin->setPropertyValue(1, number(std::nan(""))) &&
              !plugin->setPropertyValue(0, file(std::string(5000, 'x').c_str())),
          "refused: a read-only one, one there is not, a number that is none, a path past 4000 bytes");

    setVar("SONORE_LV2_SETTINGS_PICK", "1");
    plugin->process(io, nullptr);
    changed.clear();
    plugin->drainPropertyChanges(changed);
    check(changed == std::vector<int>({0}) && plugin->propertyValue(0).text == "/picked/in the window.wav",
          "one the plugin changes itself is heard, once");

    // Prepared again, which is a new instance, with one more set just before.
    plugin->setPropertyValue(1, number(0.5));
    plugin->prepare(96000.0, 64, 2);
    plugin->process(io, nullptr);
    changed.clear();
    plugin->drainPropertyChanges(changed);
    check(plugin->propertyValue(0).text == "/picked/in the window.wav" && plugin->propertyValue(1).number == 0.5,
          "both survive a prepare() at another rate");

    // The session saved between setting the file and the block that took it.
    plugin->setPropertyValue(0, file("/overruled.wav"));
    const bool loaded = plugin->loadState(early.data(), early.size());
    const std::string shown = plugin->propertyValue(0).text;
    plugin->process(io, nullptr);
    plugin->process(io, nullptr);
    changed.clear();
    plugin->drainPropertyChanges(changed);
    std::snprintf(line, sizeof(line), "a session saved before the block that took the file has it (%s)",
                  shown.c_str());
    check(loaded && shown == path && plugin->propertyValue(0).text == path && plugin->propertyValue(1).number == 1.0,
          line);

    auto again = load();
    changed.clear();
    const bool held = again && again->loadState(early.data(), early.size());
    const size_t news = again ? again->drainPropertyChanges(changed) : 0;
    const std::string before = again ? again->propertyValue(0).text : std::string();
    if (again) {
      again->setPropertyValue(1, number(0.75));
      again->prepare(48000.0, 64, 2);
      again->process(io, nullptr);
      changed.clear();
      again->drainPropertyChanges(changed);
    }
    check(held && news == 2 && before == path && again->propertyValue(0).text == path &&
              again->propertyValue(1).number == 0.75,
          "loaded before prepare(), it shows at once, and a change after it holds");

    // Nobody takes the news for a long while: the queue fills, and then the
    // plugin is asked again.
    if (again) {
      for (int i = 0; i < 2000; ++i) {
        setVar("SONORE_LV2_SETTINGS_PICK", "1");
        again->process(io, nullptr);
      }
      again->setPropertyValue(0, file("/last.wav"));
      again->process(io, nullptr);
      changed.clear();
      again->drainPropertyChanges(changed);
      again->process(io, nullptr);
      again->drainPropertyChanges(changed);
      check(again->propertyValue(0).text == "/last.wav", "news that found no room is asked for again");
    }
  }
  removeBundle(bundle);
}

/** What a bundle says of a plugin's own state: the one it starts from
 *  (state:loadDefaultState), and the ones its presets are. */
static void checkBundleState(const std::string& fixtureBundle) {
  std::printf("── LV2 starting state and presets that are state ──\n");
  const std::string head = R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
@prefix patch: <http://lv2plug.in/ns/ext/patch#> .
@prefix pset: <http://lv2plug.in/ns/ext/presets#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .
@prefix state: <http://lv2plug.in/ns/ext/state#> .
@prefix xsd: <http://www.w3.org/2001/XMLSchema#> .
@prefix s: <urn:sonore:test:lv2-settings#> .
s:sample a lv2:Parameter ; rdfs:label "Sample" ; rdfs:range atom:Path .
s:depth a lv2:Parameter ; rdfs:label "Depth" ; rdfs:range atom:Float .
<urn:sonore:test:kick> a pset:Preset ; lv2:appliesTo <urn:sonore:test:lv2-settings> ; rdfs:label "Kick" ;
  state:state [ s:sample <kits/kick%20one.wav> ; s:depth 1 ] .
<urn:sonore:test:snare> a pset:Preset ; lv2:appliesTo <urn:sonore:test:lv2-settings> ; rdfs:label "Snare" ;
  state:state [ s:sample "kits/snare.wav"^^atom:Path ] .
<urn:sonore:test:odd> a pset:Preset ; lv2:appliesTo <urn:sonore:test:lv2-settings> ; rdfs:label "Odd" ;
  state:state [ s:depth "0.9"^^xsd:float ; s:sample [ a atom:Tuple ] ] .
<urn:sonore:test:lv2-settings> a lv2:Plugin ;
  doap:name "Sonore LV2 Settings Fixture" ;
  lv2:binary <BINARY> ;
  patch:writable s:sample , s:depth ;
  lv2:port [ a lv2:InputPort , atom:AtomPort ; atom:bufferType atom:Sequence ; atom:supports patch:Message ;
             lv2:designation lv2:control ; lv2:index 0 ; lv2:symbol "in" ; lv2:name "In" ] ,
    [ a lv2:OutputPort , atom:AtomPort ; atom:bufferType atom:Sequence ; atom:supports patch:Message ;
      lv2:designation lv2:control ; lv2:index 1 ; lv2:symbol "out" ; lv2:name "Out" ] ;
  lv2:requiredFeature state:loadDefaultState )TTL";
  char line[300];
  std::vector<float> l(64, 0.0f), r(64, 0.0f);
  float* ch[2] = {l.data(), r.data()};
  sonore::AudioBlock<float> io(ch, 2, 64);
  std::vector<int> changed;
  const auto load = [&](const std::string& bundle) {
    const auto found = sonore::host::describeFile(bundle);
    return found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
  };
  /** What the plugin itself holds: it is asked, and has a block to answer. */
  const auto settle = [&](sonore::host::HostedPlugin& plugin) {
    for (int i = 0; i < 2; ++i) plugin.process(io, nullptr);
    changed.clear();
    plugin.drainPropertyChanges(changed);
  };
  const std::string bundle = writeBundle(
      fixtureBundle, "sonore-lv2-state",
      head + "; state:state [ s:sample <first.wav> ; s:depth \"0.75\"^^xsd:float ] .\n");
  const std::string first = bundle + "/first.wav", kick = bundle + "/kits/kick one.wav",
                    snare = bundle + "/kits/snare.wav";
  {
    auto plugin = load(bundle);
    check(plugin && plugin->numPresets() == 3, "a plugin that requires its default state loads, with its presets");
    if (!plugin || plugin->numPresets() != 3) {
      removeBundle(bundle);
      return;
    }
    const auto preset = [&](const char* name) {
      for (int i = 0; i < plugin->numPresets(); ++i)
        if (plugin->presetName(i) == name) return i;
      return -1;
    };
    const auto text = [&] { return plugin->propertyValue(0).text; };
    const auto depth = [&] { return plugin->propertyValue(1).number; };
    const bool shown = text() == first && depth() == 0.75 && plugin->drainPropertyChanges(changed) == 0;
    plugin->prepare(48000.0, 64, 2);
    settle(*plugin);
    std::snprintf(line, sizeof(line), "it starts from that state: depth %.2f, and the sample beside the TTL", depth());
    check(shown && text() == first && depth() == 0.75, line);

    const bool loaded = plugin->loadPreset(preset("Kick"));
    settle(*plugin);
    std::snprintf(line, sizeof(line), "a preset that is state is the plugin's: depth %.2f, \"%s\"", depth(),
                  text().substr((std::min)(text().size(), bundle.size())).c_str());
    check(loaded && text() == kick && depth() == 1.0, line);

    sonore::host::HostedPropertyValue v;
    v.number = 0.5;
    plugin->setPropertyValue(1, v);
    v.text = "/older.wav";
    plugin->setPropertyValue(0, v);
    const bool second = plugin->loadPreset(preset("Snare"));
    settle(*plugin);
    std::snprintf(line, sizeof(line), "one of the sample alone leaves the depth just set (%.2f), and not the older "
                  "sample", depth());
    check(second && text() == snare && depth() == 0.5, line);

    const bool odd = plugin->loadPreset(preset("Odd"));
    settle(*plugin);
    check(!odd && text() == snare && depth() == 0.5, "one with a value that has no reading is refused, whole");

    auto early = load(bundle);
    const bool before = early && early->loadPreset(preset("Snare"));
    if (early) {
      early->prepare(48000.0, 64, 2);
      settle(*early);
    }
    check(before && early->propertyValue(0).text == snare && early->propertyValue(1).number == 0.75,
          "loaded before prepare(), it goes over the state the plugin starts from");
  }
  removeBundle(bundle);

  const std::string without = writeBundle(fixtureBundle, "sonore-lv2-nostate", head + ".\n");
  check(load(without) == nullptr, "a plugin that requires a default state its bundle does not have is refused");
  removeBundle(without);
}

/** Ports that say which loudspeaker they are, in LV2's own order and others:
 *  each of the caller's channels reaches its own, and comes back from it. */
static void checkSpeakers(const std::string& fixtureBundle) {
  std::printf("── LV2 ports that say which loudspeaker they are ──\n");
  struct Case {
    const char* what;
    const char* names[6];
    uint32_t width;
    float gains[6]; // of each of the caller's channels: the port it is, from one
  };
  const Case cases[] = {
      {"LV2's own 5.1, for left, right, centre, subwoofer and the back",
       {"left", "center", "right", "rearLeft", "rearRight", "lowFrequencyEffects"}, 6, {1, 3, 2, 6, 4, 5}},
      {"...with the sides for the back", {"left", "center", "right", "sideLeft", "sideRight", "lowFrequencyEffects"},
       6, {1, 3, 2, 6, 4, 5}},
      {"...and its left and right for a stereo caller",
       {"left", "center", "right", "rearLeft", "rearRight", "lowFrequencyEffects"}, 2, {1, 3}},
      {"a layout that is not the usual one, by role",
       {"left", "centerLeft", "center", "centerRight", "right", "lowFrequencyEffects"}, 6, {1, 5, 3, 6, 2, 4}},
      {"two ports that say the same one, by number",
       {"left", "center", "right", "left", "rearRight", "lowFrequencyEffects"}, 6, {1, 2, 3, 4, 5, 6}},
      {"ports that say nothing, by number", {"", "", "", "", "", ""}, 6, {1, 2, 3, 4, 5, 6}},
  };
  for (const Case& k : cases) {
    std::string ttl = R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-speakers> a lv2:Plugin ;
  doap:name "Sonore LV2 Speakers Fixture" ;
  lv2:binary <BINARY> ;
  lv2:port )TTL";
    for (int p = 0; p < 12; ++p) {
      const std::string number = std::to_string(p), name = k.names[p % 6];
      ttl += std::string(p ? " , " : "") + "[ a lv2:AudioPort , " + (p < 6 ? "lv2:InputPort" : "lv2:OutputPort") +
             " ; lv2:index " + number + " ; lv2:symbol \"p" + number + "\" ; lv2:name \"P" + number + "\"" +
             (name.empty() ? "" : " ; lv2:designation <http://lv2plug.in/ns/ext/port-groups#" + name + ">") + " ]";
    }
    const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-speakers", ttl + " .\n");
    {
      const auto found = sonore::host::describeFile(bundle);
      auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
      bool right = plugin && plugin->prepare(48000.0, 64, k.width);
      if (right) {
        std::vector<std::vector<float>> audio;
        std::vector<float*> ptrs;
        for (uint32_t c = 0; c < k.width; ++c) audio.emplace_back(64, 0.1f * (float) (c + 1));
        for (auto& channel : audio) ptrs.push_back(channel.data());
        sonore::AudioBlock<float> io(ptrs.data(), (int) k.width, 64);
        plugin->process(io, nullptr);
        for (uint32_t c = 0; c < k.width; ++c)
          right = right && std::fabs(audio[c][63] - k.gains[c] * 0.1f * (float) (c + 1)) < 1e-5f;
        plugin->release();
      }
      check(right, k.what);
    }
    removeBundle(bundle);
  }
}

/** A stereo plugin on a mono track. Its right input was a buffer nobody
 *  filled, so one that sums its sides was at half its level, in this format
 *  alone. */
static void checkMonoTrack(const std::string& fixtureBundle) {
  std::printf("── A stereo LV2 plugin on a mono track ──\n");
  const std::string bundle = writeBundle(fixtureBundle, "sonore-lv2-sum", R"TTL(
@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-sum> a lv2:Plugin ;
  doap:name "Sonore LV2 Sum Fixture" ;
  lv2:binary <BINARY> ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol "l" ; lv2:name "L" ] ,
    [ a lv2:AudioPort , lv2:InputPort ; lv2:index 1 ; lv2:symbol "r" ; lv2:name "R" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 2 ; lv2:symbol "ol" ; lv2:name "OL" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 3 ; lv2:symbol "or" ; lv2:name "OR" ] .
)TTL");
  const auto found = sonore::host::describeFile(bundle);
  auto plugin = found.size() == 1 ? sonore::host::loadPlugin(found.front()) : nullptr;
  std::vector<float> l(64, 0.5f), r(64, 0.25f);
  float* ch[2] = {l.data(), r.data()};
  sonore::AudioBlock<float> mono(ch, 1, 64), stereo(ch, 2, 64);
  char line[200];
  const bool ready = plugin && plugin->prepare(48000.0, 64, 1);
  if (ready) plugin->process(mono, nullptr);
  std::snprintf(line, sizeof(line), "prepared for one channel, it hears the track in both its inputs (%g of 0.5)",
                (double) l[63]);
  check(ready && l[0] == 0.5f && l[63] == 0.5f, line);
  // Two of the caller's all the same: each its own, and nothing left of the last block.
  std::fill(l.begin(), l.end(), 0.5f);
  if (ready) plugin->process(stereo, nullptr);
  check(ready && l[63] == 0.375f, "...and given two channels, hears both of them");
  if (plugin) plugin->release();
  plugin.reset();

  sonore::host::PluginGraph graph;
  const auto node = found.size() == 1 ? graph.addNode(sonore::host::loadPlugin(found.front())) : 0;
  std::fill(l.begin(), l.end(), 0.5f);
  const bool wired = found.size() == 1 && graph.connect(sonore::host::PluginGraph::kInput, node) &&
                     graph.connect(node, sonore::host::PluginGraph::kOutput) && graph.prepare(48000.0, 64, 1);
  if (wired) graph.process(mono);
  check(wired && l[63] == 0.5f, "...and in a mono graph the same");
  graph.release();
  removeBundle(bundle);
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::printf("usage: lv2_ports_test <SonorePortsFixture.lv2>\n");
    return 2;
  }
  std::printf("── LV2 bundle path and port connection: %s ──\n", argv[1]);

  const auto found = sonore::host::describeFile(argv[1]);
  check(found.size() == 1 && found.front().format == "LV2", "the fixture bundle is described");
  if (found.empty()) return 1;
  auto plugin = sonore::host::loadPlugin(found.front());
  check(plugin != nullptr, "...and loads");
  if (!plugin) return 1;
  check(plugin->prepare(48000.0, 256, 2), "...and prepares");

  std::vector<float> l(256, 0.25f), r(256, 0.75f);
  float* ch[2] = {l.data(), r.data()};
  sonore::AudioBlock<float> io(ch, 2, 256);
  plugin->process(io, nullptr);

  char line[1200];
  // The fixture is MONO -- one audio input, one output, at a gain of 1 --
  // and the caller stereo. The plugin's one output is what both sides hear,
  // as a mono effect is heard on a stereo track in the other three formats
  // here. The right channel was connected to nothing and came back silent.
  std::snprintf(line, sizeof(line), "a mono plugin on a stereo caller is heard on both sides "
                "(left %g, right %g; 0.25 each)", (double) l[100], (double) r[100]);
  check(l[100] == 0.25f && r[100] == 0.25f && r[255] == 0.25f, line);
  std::fill(r.begin(), r.end(), 0.25f);
  const std::string bundle = var("SONORE_LV2_FIXTURE_BUNDLE");
  const char last = bundle.empty() ? '\0' : bundle.back();
  std::snprintf(line, sizeof(line), "instantiate() is given the bundle path WITH its trailing "
                "separator (\"%s\")", bundle.c_str());
  check(last == '/' || last == '\\', line);

  const std::string unconnected = var("SONORE_LV2_FIXTURE_UNCONNECTED");
  std::snprintf(line, sizeof(line), "run() finds every port connected, CV ports included "
                "(%s unconnected)", unconnected.empty() ? "0" : unconnected.c_str());
  check(unconnected.empty() || unconnected == "0", line);

  const std::string mapErrors = var("SONORE_LV2_FIXTURE_MAP_ERRORS");
  std::snprintf(line, sizeof(line), "urid:map from four threads at once answers consistently "
                "(%s inconsistent ids)", mapErrors.c_str());
  check(mapErrors == "0", line);

  // ── A state blob from a session file it did not write ──────────────────
  //
  // The host's LV2 state is its own format: the control values, then the
  // state extension's properties. It wrote each value straight into its
  // port as it read it, so a NaN or 1e30 in a session file went to the
  // plugin as the gain -- setParameterValue() clamps, this did not -- and a
  // blob found broken further on returned false with its controls already
  // applied: half a restore, reported as none. The fixture's one control is
  // its gain, 0..2, read every sample.
  {
    plugin->setParameterValue(0, 1.0);
    std::vector<uint8_t> good;
    check(plugin->saveState(good) && good.size() >= 12, "the fixture's state saves");
    auto withGain = [&](float gain, bool truncate) {
      std::vector<uint8_t> blob(good.begin(), good.begin() + 8);
      std::memcpy(blob.data() + 4, &gain, sizeof(gain));
      const uint32_t properties = truncate ? 5u : 0u; // five promised, none there
      for (int i = 0; i < 4; ++i) blob.push_back((uint8_t) (properties >> (8 * i)));
      return blob;
    };
    const std::vector<uint8_t> nan = withGain(std::numeric_limits<float>::quiet_NaN(), false);
    const bool tookNan = plugin->loadState(nan.data(), nan.size());
    std::fill(l.begin(), l.end(), 0.25f);
    std::fill(r.begin(), r.end(), 0.25f);
    plugin->process(io, nullptr);
    std::snprintf(line, sizeof(line), "a NaN gain in a blob is refused (%s), the gain stays %g "
                  "and the output finite (%g)", tookNan ? "taken" : "refused",
                  plugin->parameterValue(0), (double) l[0]);
    check(!tookNan && plugin->parameterValue(0) == 1.0 && std::isfinite(l[0]), line);

    const std::vector<uint8_t> huge = withGain(1e30f, false);
    const bool tookHuge = plugin->loadState(huge.data(), huge.size());
    std::snprintf(line, sizeof(line), "a gain of 1e30 is held to the port's maximum (%g)",
                  plugin->parameterValue(0));
    check(tookHuge && plugin->parameterValue(0) == 2.0, line);

    plugin->setParameterValue(0, 1.0);
    const std::vector<uint8_t> cut = withGain(0.5f, true);
    const bool tookCut = plugin->loadState(cut.data(), cut.size());
    std::snprintf(line, sizeof(line), "a blob cut short after its controls is refused whole: "
                  "%s, gain %g", tookCut ? "taken" : "refused", plugin->parameterValue(0));
    check(!tookCut && plugin->parameterValue(0) == 1.0, line);
  }

  plugin->release();
  plugin.reset();

  checkMonoTrack(argv[1]);
  checkStateAcrossVersions(argv[1]);
  checkRanges(argv[1]);
  checkSettings(argv[1]);
  checkBundleState(argv[1]);
  checkAtomOutput(argv[1]);
  checkPortIndices(argv[1]);
  checkEditorHearsOutputs(argv[1]);
  checkUiAtoms(argv[1]);
  checkUiClosesItself(argv[1]);
  checkBlankNodesStayInTheirFile(argv[1]);
  checkLatencyPort(argv[1]);
  checkDesignatedPorts(argv[1]);
  checkSpeakers(argv[1]);
  checkHostOptions(argv[1]);
  checkHostWorker(argv[1]);
  checkRestoreAlone(argv[1]);
  checkStateFiles(argv[1]);
  checkStateIds(argv[1]);

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE LV2 PORTS PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
