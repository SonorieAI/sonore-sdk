// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: sonore/host.h hosts a VST3 plugin whose controller is its own
// object: the halves are connected, and the controller's edits reach the
// processor.
//
// The fixture's controller edits a visible parameter (100) and a hidden one
// (200) as soon as it has a component handler, as its editor would; the
// processor records what process() delivered for each, and both halves count
// their live IConnectionPoint connections in the process environment.
//
// The processor also moves a read-only meter (300) through its output
// parameter changes, which must reach the controller -- the plugin's own
// editor reads it there -- and the caller, as an edit.
//
// And the halves talk as a plugin built on Steinberg's SDK has them talk:
// through IMessages made by the host application initialize() is given, sent
// over the connection -- on the main thread, never from process().

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <sonore/graph.h>
#include <sonore/host.h>

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static int readEnv(const char* name) {
  char text[32] = {0};
#if defined(_WIN32)
  GetEnvironmentVariableA(name, text, (DWORD) sizeof(text));
#else
  if (const char* v = std::getenv(name)) std::snprintf(text, sizeof(text), "%s", v);
#endif
  return std::atoi(text);
}

static void setEnv(const char* name, const char* value) {
#if defined(_WIN32)
  SetEnvironmentVariableA(name, value);
#else
  setenv(name, value, 1);
#endif
}

static void clearEnv(const char* name) { setEnv(name, "0"); }

static std::string envText(const char* name) {
  char text[256] = {0};
#if defined(_WIN32)
  GetEnvironmentVariableA(name, text, (DWORD) sizeof(text));
#else
  if (const char* v = std::getenv(name)) std::snprintf(text, sizeof(text), "%s", v);
#endif
  return text;
}

/** A half that refuses initialize() -- a plugin missing a licence, or a
 *  host feature it requires -- and what host.h then does with it. It went
 *  on: a refused controller was used regardless, uninitialised, and either
 *  half was sent terminate() for an initialize() that never succeeded. */
static void checkRefusedInitialize(const sonore::host::PluginDescription& description) {
  std::printf("── A half that refuses initialize() ──\n");
  char line[200];
  for (const char* which : {"SONORE_SPLIT_REFUSE_INIT", "SONORE_SPLIT_REFUSE_CTRL_INIT"}) {
    clearEnv("SONORE_SPLIT_TERMINATED_UNINIT");
    clearEnv("SONORE_SPLIT_CONNECTED");
    setEnv(which, "1");
    bool loaded = false;
    {
      auto refused = sonore::host::loadPlugin(description);
      loaded = refused != nullptr;
    }
    clearEnv(which);
    const bool processor = std::string(which) == "SONORE_SPLIT_REFUSE_INIT";
    std::snprintf(line, sizeof(line), "a %s refusing initialize() is not loaded (%s), nor sent "
                  "terminate() for it (%d), nor left connected (%d)",
                  processor ? "processor" : "controller", loaded ? "loaded" : "refused",
                  readEnv("SONORE_SPLIT_TERMINATED_UNINIT"), readEnv("SONORE_SPLIT_CONNECTED"));
    check(!loaded && readEnv("SONORE_SPLIT_TERMINATED_UNINIT") == 0 &&
              readEnv("SONORE_SPLIT_CONNECTED") == 0,
          line);
  }
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 2) {
    std::printf("usage: vst3_split_test <SonoreVst3SplitFixture.vst3>\n");
    return 2;
  }
  std::printf("── VST3 with a separate controller: %s ──\n", argv[1]);
  for (const char* name :
       {"SONORE_SPLIT_CONNECTED", "SONORE_SPLIT_P100", "SONORE_SPLIT_P200", "SONORE_SPLIT_HOST_APP",
        "SONORE_SPLIT_SUPPORT", "SONORE_SPLIT_HELLO_SENT", "SONORE_SPLIT_HELLO_HEARD",
        "SONORE_SPLIT_HELLO_INTACT", "SONORE_SPLIT_CTRL_HEARD", "SONORE_SPLIT_RT_HEARD",
        "SONORE_SPLIT_RT_DELIVERED", "SONORE_SPLIT_TERMINATED_UNINIT", "SONORE_SPLIT_RENAMED",
        "SONORE_SPLIT_UNHIDDEN", "SONORE_SPLIT_RESTART", "SONORE_SPLIT_NO_NOTES", "SONORE_SPLIT_EVENTS", "SONORE_SPLIT_FLUSHES"})
    clearEnv(name);
  setEnv("SONORE_SPLIT_HELLO_LEFT", "-1");
  setEnv("SONORE_SPLIT_HOST_NAME", "(unset)");
  sonore::host::setHostName("Split Test Host");

  const auto found = sonore::host::describeFile(argv[1]);
  check(found.size() == 1, "the processor class is described, the controller class is not");
  if (found.empty()) return 1;
  auto plugin = sonore::host::loadPlugin(found.front());
  check(plugin != nullptr, "the plugin loads, controller and all");
  if (!plugin) return 1;

  char line[200];
  std::snprintf(line, sizeof(line), "the two halves are connected to each other (%d connections)",
                readEnv("SONORE_SPLIT_CONNECTED"));
  check(readEnv("SONORE_SPLIT_CONNECTED") == 2, line);
  const bool dirty = plugin->takeStateDirty(), again = plugin->takeStateDirty();
  check(dirty && !again, "the controller's setDirty marks the session unsaved, once");

  // ── The host context ─────────────────────────────────────────────────────
  //
  // initialize() was given null, so a plugin built on Steinberg's SDK had no
  // IHostApplication: no host name, and no way to make the IMessage its
  // halves talk in -- allocateMessage() answers null. Connected, and silent.
  check(readEnv("SONORE_SPLIT_HOST_APP") == 1,
        "initialize() is given a context holding an IHostApplication");
  std::snprintf(line, sizeof(line), "...which goes by the name the caller set (\"%s\")",
                envText("SONORE_SPLIT_HOST_NAME").c_str());
  check(envText("SONORE_SPLIT_HOST_NAME") == "Split Test Host", line);
  std::snprintf(line, sizeof(line), "...and says through IPlugInterfaceSupport which plugin "
                "interfaces it uses (%d of 7)", readEnv("SONORE_SPLIT_SUPPORT"));
  check(readEnv("SONORE_SPLIT_SUPPORT") == 7, line);
  check(readEnv("SONORE_SPLIT_CTRL_HEARD") == 1,
        "a message the controller sends on the main thread reaches the processor");

  check(plugin->prepare(48000.0, 64, 2), "it prepares");
  std::snprintf(line, sizeof(line), "the processor's message, made in initialize(), reaches the "
                "controller when activated (sent %d, heard %d)", readEnv("SONORE_SPLIT_HELLO_SENT"),
                readEnv("SONORE_SPLIT_HELLO_HEARD"));
  check(readEnv("SONORE_SPLIT_HELLO_SENT") == 1 && readEnv("SONORE_SPLIT_HELLO_HEARD") == 1, line);
  std::snprintf(line, sizeof(line), "...its int, float, string and binary attributes as they were "
                "set, copied from buffers since overwritten (%d of 31)",
                readEnv("SONORE_SPLIT_HELLO_INTACT"));
  check(readEnv("SONORE_SPLIT_HELLO_INTACT") == 31, line);
  std::snprintf(line, sizeof(line), "...and the plugin's own release is its last: the host keeps "
                "no reference to it (%d left)", readEnv("SONORE_SPLIT_HELLO_LEFT"));
  check(readEnv("SONORE_SPLIT_HELLO_LEFT") == 0, line);

  std::vector<float> l(64, 0.0f), r(64, 0.0f);
  float* ch[2] = {l.data(), r.data()};
  sonore::AudioBlock<float> io(ch, 2, 64);
  plugin->process(io, nullptr);
  std::snprintf(line, sizeof(line), "an edit made in the controller reaches the processor (0.%03d)",
                readEnv("SONORE_SPLIT_P100"));
  check(readEnv("SONORE_SPLIT_P100") == 750, line);
  std::snprintf(line, sizeof(line), "...hidden parameters included, which the host does not list "
                "(0.%03d)", readEnv("SONORE_SPLIT_P200"));
  check(readEnv("SONORE_SPLIT_P200") == 250, line);

  int meter = -1;
  for (int i = 0; i < plugin->numParameters(); ++i)
    if (plugin->parameter(i).name == "Meter") meter = i;
  check(meter >= 0, "the processor's read-only meter is listed");
  std::vector<sonore::host::ParamEdit> edits;
  plugin->drainParameterEdits(edits);
  int asEdits = 0;
  for (const auto& e : edits) asEdits += e.index == meter;
  check(asEdits == 0, "a value the processor reports of a meter is nobody's edit");
  const double shown = meter >= 0 ? plugin->parameterValue(meter) : -1.0;
  std::snprintf(line, sizeof(line), "...and is told to the controller, where the plugin's editor reads it, "
                "as the block left it (%.3f)", shown);
  check(std::fabs(shown - 0.625) < 1e-9, line);

  // Two hundred changes with no block between them -- a knob dragged while
  // no audio runs. The queue holds 64, and when it was full the NEWEST was
  // the one dropped: the processor stopped at some step of the drag while
  // the controller showed where it ended.
  bool allTaken = true;
  for (int i = 1; i <= 200; ++i)
    if (!plugin->setParameterValue(0, (double) i / 1000.0)) allTaken = false;
  plugin->process(io, nullptr);
  std::snprintf(line, sizeof(line), "after 200 changes between two blocks the processor has the "
                "last one (0.%03d)", readEnv("SONORE_SPLIT_P100"));
  check(allTaken && readEnv("SONORE_SPLIT_P100") == 200, line);

  // A meter reporting on every block, 1,200 blocks with nobody draining --
  // a UI asleep for a while, or blocks far smaller than its tick. The
  // reports went through one queue of 1,024, and a full queue refused the
  // NEWEST: the meter, and anything else the DSP moved, stayed at the value
  // of the 1,024th block. What matters is the latest, and that it arrives.
  for (int i = 0; i < 1200; ++i) plugin->process(io, nullptr);
  edits.clear();
  plugin->drainParameterEdits(edits);
  const double reported = meter >= 0 ? plugin->parameterValue(meter) : -1.0;
  const double expected = (double) (1202 % 997) / 1000.0; // the 1,202nd block in all
  std::snprintf(line, sizeof(line), "after 1,200 undrained blocks the newest meter value arrives "
                "(%.3f, expected %.3f)", reported, expected);
  check(std::fabs(reported - expected) < 1e-9, line);

  // A processor sending from process(): the controller's notify() is UI
  // code -- it allocates, locks, redraws -- and must not run on the audio
  // thread. Refused from the thread that loaded the plugin when it is the
  // one inside process(), as in an offline render, and from any other.
  setEnv("SONORE_SPLIT_RT_MSG", "1");
  plugin->process(io, nullptr);
  {
    std::thread audio([&] {
      std::vector<float> al(64, 0.0f), ar(64, 0.0f);
      float* ach[2] = {al.data(), ar.data()};
      for (int i = 0; i < 64; ++i) {
        sonore::AudioBlock<float> block(ach, 2, 64);
        plugin->process(block, nullptr);
      }
    });
    audio.join();
  }
  clearEnv("SONORE_SPLIT_RT_MSG");
  std::snprintf(line, sizeof(line), "a message the processor sends from process() never reaches "
                "the controller (%d heard, %d accepted, of 65)", readEnv("SONORE_SPLIT_RT_HEARD"),
                readEnv("SONORE_SPLIT_RT_DELIVERED"));
  check(readEnv("SONORE_SPLIT_RT_HEARD") == 0 && readEnv("SONORE_SPLIT_RT_DELIVERED") == 0, line);

  // A caller's MidiBuffer may hold a position at or past the end of the
  // block, or before its start; MidiBuffer does not know how long the block
  // is. CLAP moved such an event inside; VST3 handed the plugin a
  // sampleOffset past numSamples, which a plugin rendering up to its next
  // event's offset renders past its buffers for.
  clearEnv("SONORE_SPLIT_LATE_EVENTS");
  sonore::MidiBuffer stray;
  stray.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 63);
  stray.addEvent(sonore::MidiMessage::noteOff(0, 60), 64);
  stray.addEvent(sonore::MidiMessage::noteOn(0, 62, 100), 1000);
  check(plugin->acceptsMidi(), "the fixture takes notes");
  plugin->process(io, &stray);
  std::snprintf(line, sizeof(line), "every event reaches the plugin inside its 64-frame block "
                "(%d outside)", readEnv("SONORE_SPLIT_LATE_EVENTS"));
  check(readEnv("SONORE_SPLIT_LATE_EVENTS") == 0, line);

  // SysEx and one key's pressure, each an event of its own. Neither was sent.
  {
    for (const char* name : {"SONORE_SPLIT_SYSEX", "SONORE_SPLIT_PRESSURE", "SONORE_SPLIT_EVENTS"}) clearEnv(name);
    sonore::MidiBuffer midi;
    const uint8_t dump[] = {0xF0, 0x7D, 0x01, 0x02, 0x03, 0xF7}; // adds up to 618
    midi.addSysex(dump, sizeof(dump), 12);
    midi.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 5);
    midi.addEvent(sonore::MidiMessage::polyPressure(0, 60, 93), 40);
    plugin->process(io, &midi);
    std::snprintf(line, sizeof(line), "SysEx and a key's pressure reach the processor with the note (%d events; "
                  "bytes and frame %d, key and pressure %d)", readEnv("SONORE_SPLIT_EVENTS"),
                  readEnv("SONORE_SPLIT_SYSEX"), readEnv("SONORE_SPLIT_PRESSURE"));
    check(readEnv("SONORE_SPLIT_EVENTS") == 3 && readEnv("SONORE_SPLIT_SYSEX") == 61812 &&
              readEnv("SONORE_SPLIT_PRESSURE") == 60093, line);
  }

  // A knob moved while the song is stopped. The processor heard of it at its
  // next block, so a project saved first had the old value.
  {
    clearEnv("SONORE_SPLIT_FLUSHES");
    std::vector<sonore::host::ParamEdit> none;
    plugin->process(io, nullptr);
    plugin->setParameterValue(0, 0.444);
    plugin->drainParameterEdits(none);
    check(readEnv("SONORE_SPLIT_FLUSHES") == 0, "straight after a block, a change waits for the next one");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    plugin->drainParameterEdits(none);
    const int drained = readEnv("SONORE_SPLIT_P100"), once = readEnv("SONORE_SPLIT_FLUSHES");
    plugin->setParameterValue(0, 0.555);
    std::vector<uint8_t> saved;
    plugin->saveState(saved);
    std::snprintf(line, sizeof(line), "with audio stopped it reaches the processor in a process() of no samples "
                  "(0.%03d, %d of them), and before the state is saved (0.%03d)", drained, once,
                  readEnv("SONORE_SPLIT_P100"));
    check(drained == 444 && once == 1 && readEnv("SONORE_SPLIT_P100") == 555 &&
              readEnv("SONORE_SPLIT_FLUSHES") == 2, line);
    plugin->drainParameterEdits(none);
    plugin->saveState(saved);
    check(readEnv("SONORE_SPLIT_FLUSHES") == 2, "...and with nothing changed there is none");
  }

  // Audio that stops and starts, with changes and saves beside it: a flush
  // and a block never meet.
  {
    std::atomic<bool> done{false};
    std::thread audio([&] {
      std::vector<float> al(64, 0.0f), ar(64, 0.0f);
      float* ach[2] = {al.data(), ar.data()};
      for (int burst = 0; burst < 4; ++burst) {
        for (int i = 0; i < 200; ++i) {
          sonore::AudioBlock<float> block(ach, 2, 64);
          plugin->process(block, nullptr);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
      }
      done.store(true);
    });
    std::vector<sonore::host::ParamEdit> got;
    const int before = readEnv("SONORE_SPLIT_FLUSHES");
    for (int i = 0; !done.load(); ++i) {
      plugin->setParameterValue(0, (double) (i % 1000) / 1000.0);
      got.clear();
      plugin->drainParameterEdits(got);
    }
    audio.join();
    std::snprintf(line, sizeof(line), "...and one falls into every pause of audio that stops and starts (%d)",
                  readEnv("SONORE_SPLIT_FLUSHES") - before);
    check(readEnv("SONORE_SPLIT_FLUSHES") > before, line);
  }

  // IComponentHandler belongs to the UI thread, and plugins call it from
  // process() anyway: a gesture and a value from the audio thread, and now
  // and then a restart. The host kept those edits in a plain vector that
  // drainParameterEdits() copies and clears on the main thread, so the two
  // threads met inside one vector -- a heap-use-after-free under ASan --
  // and the audio thread allocated whenever it grew. Here the audio thread
  // runs 20,000 blocks while the main thread drains.
  {
    setEnv("SONORE_SPLIT_RT_EDITS", "1");
    size_t begins = 0, ends = 0, values = 0, misplaced = 0, reread = 0;
    std::vector<sonore::host::ParamEdit> got;
    // A change made with audio stopped goes in a process() of no samples, and
    // the plugin moves its knob in that one too: a gesture more for each. One
    // here, and as many as the audio thread below is held up for.
    const int flushed = readEnv("SONORE_SPLIT_FLUSHES");
    plugin->setParameterValue(0, 0.321);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    // What it moves in there waits for a block. It was sent on in a process()
    // of no samples again, which moved it again: one for every drain, for as
    // long as audio stood still.
    for (int i = 0; i < 50; ++i) plugin->drainParameterEdits(got);
    for (const auto& e : got) {
      if (e.kind == sonore::host::ParamEdit::Kind::kGestureBegin) ++begins;
      if (e.kind == sonore::host::ParamEdit::Kind::kGestureEnd) ++ends;
    }
    const size_t early = begins;
    std::atomic<bool> done{false};
    std::thread audio([&] {
      std::vector<float> al(64, 0.0f), ar(64, 0.0f);
      float* ach[2] = {al.data(), ar.data()};
      for (int i = 0; i < 20000; ++i) {
        sonore::AudioBlock<float> block(ach, 2, 64);
        plugin->process(block, nullptr);
      }
      done.store(true);
    });
    // One gesture a block: more is an edit read twice.
    for (bool last = false; !last;) {
      last = done.load();
      got.clear();
      plugin->drainParameterEdits(got);
      if (plugin->takeParameterInfoChanged()) ++reread; // beside process(), which reads the list
      for (const auto& e : got) {
        if (e.index < 0 || e.index >= plugin->numParameters()) ++misplaced;
        if (e.kind == sonore::host::ParamEdit::Kind::kGestureBegin) ++begins;
        if (e.kind == sonore::host::ParamEdit::Kind::kGestureEnd) ++ends;
        if (e.kind == sonore::host::ParamEdit::Kind::kValue) ++values;
      }
    }
    audio.join();
    clearEnv("SONORE_SPLIT_RT_EDITS");
    const size_t blocks = 20000 + (size_t) (readEnv("SONORE_SPLIT_FLUSHES") - flushed);
    std::snprintf(line, sizeof(line), "edits a plugin makes from inside process() reach the main "
                  "thread's drain, each once (%zu gestures begun, %zu before audio, %zu ended, %zu "
                  "values, %zu misplaced, in %zu blocks)", begins, early, ends, values, misplaced, blocks);
    check(early == 1 && begins > early && values > 0 && begins <= blocks && ends <= blocks && misplaced == 0, line);
    std::snprintf(line, sizeof(line), "...and names re-read beside it (%zu times) leave its list alone",
                  reread);
    check(reread > 0 && plugin->parameter(0).name == "Gain", line);
  }

  // What restartComponent says beside values and latency. A new title was
  // ignored, so a macro renamed for what it drives kept its first name; a
  // parameter that stopped being hidden never appeared; and a plugin asking
  // to be reloaded was not even set up again.
  {
    const auto say = [&](int flags) {
      setEnv("SONORE_SPLIT_RESTART", std::to_string(flags).c_str());
      plugin->process(io, nullptr);
      clearEnv("SONORE_SPLIT_RESTART");
    };
    plugin->takeParameterInfoChanged();
    plugin->takeRestartRequest();
    const int listed = plugin->numParameters();
    setEnv("SONORE_SPLIT_RENAMED", "1");
    say(Steinberg_Vst_RestartFlags_kParamTitlesChanged);
    const bool told = plugin->takeParameterInfoChanged(), twice = plugin->takeParameterInfoChanged();
    std::snprintf(line, sizeof(line), "a parameter renamed while the plugin runs has its new name "
                  "(\"%s\"), told once, with no restart", plugin->parameter(0).name.c_str());
    check(told && !twice && !plugin->takeRestartRequest() && plugin->parameter(0).name == "Drive" &&
              plugin->numParameters() == listed, line);

    setEnv("SONORE_SPLIT_UNHIDDEN", "1");
    say(Steinberg_Vst_RestartFlags_kParamTitlesChanged);
    const bool early = plugin->takeParameterInfoChanged();
    const int during = plugin->numParameters();
    const bool asks = plugin->takeRestartRequest();
    plugin->process(io, nullptr); // still on the list it was prepared with
    const bool back = plugin->prepare(48000.0, 64, 2);
    const bool late = plugin->takeParameterInfoChanged();
    std::snprintf(line, sizeof(line), "one that stops being hidden asks for a restart (%d listed until "
                  "then), and is listed after it (%d)", during, plugin->numParameters());
    check(!early && during == listed && asks && back && late && plugin->numParameters() == listed + 1 &&
              plugin->parameter(1).name == "Hidden", line);
    // The places moved, and everything that goes by them moved along.
    plugin->setParameterValue(1, 0.321);
    plugin->process(io, nullptr);
    plugin->process(io, nullptr);
    std::vector<sonore::host::ParamEdit> drained;
    plugin->drainParameterEdits(drained);
    std::snprintf(line, sizeof(line), "...and can be set by its new place (0.%03d reached the processor), "
                  "the meter read at its own (%.3f)", readEnv("SONORE_SPLIT_P200"),
                  plugin->parameterValue(2));
    check(readEnv("SONORE_SPLIT_P200") == 321 && plugin->parameter(2).name == "Meter" &&
              plugin->parameterValue(2) > 0.0, line);

    // Its note input there, gone and back. It was asked about at load only.
    setEnv("SONORE_SPLIT_NO_NOTES", "1");
    say(Steinberg_Vst_RestartFlags_kIoChanged);
    const bool askedAgain = plugin->takeRestartRequest() && plugin->prepare(48000.0, 64, 2);
    const bool without = !plugin->acceptsMidi();
    clearEnv("SONORE_SPLIT_NO_NOTES");
    say(Steinberg_Vst_RestartFlags_kIoChanged);
    plugin->prepare(48000.0, 64, 2);
    plugin->takeRestartRequest();
    clearEnv("SONORE_SPLIT_EVENTS");
    sonore::MidiBuffer note;
    note.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 0);
    plugin->process(io, &note);
    std::snprintf(line, sizeof(line), "a note input that goes and comes back is played again once it is "
                  "prepared (%d event heard)", readEnv("SONORE_SPLIT_EVENTS"));
    check(askedAgain && without && plugin->acceptsMidi() && readEnv("SONORE_SPLIT_EVENTS") == 1, line);

    say(Steinberg_Vst_RestartFlags_kReloadComponent);
    check(plugin->takeRestartRequest(), "a plugin that asks to be reloaded asks for a restart");
    clearEnv("SONORE_SPLIT_RENAMED");
    clearEnv("SONORE_SPLIT_UNHIDDEN");
    plugin->prepare(48000.0, 64, 2);
    check(plugin->numParameters() == listed && plugin->parameter(0).name == "Gain",
          "...and is read again as it is set up");
  }

  // The track it is on, which the host had no way to say.
  {
    sonore::TrackInfo track;
    track.hasName = track.hasColour = true;
    track.name = "Gitarr \xF0\x9F\x8E\xB8"; // a guitar, two units of UTF-16
    track.red = 0x12, track.green = 0x34, track.blue = 0x56, track.alpha = 0xFE;
    const bool heard = plugin->setTrackInfo(track);
    const std::string named = envText("SONORE_SPLIT_TRACK");
    plugin->setTrackInfo(sonore::TrackInfo());
    const std::string plain = envText("SONORE_SPLIT_TRACK");
    std::snprintf(line, sizeof(line), "the plugin hears its track's name and colour (%s), and that it has neither "
                  "(%s)", named.c_str(), plain.c_str());
    check(heard && named == "9 9 0047 dfb8 fe123456" && plain == "0 -1 0000 0000 ffffffffffffffff", line);
  }

  // An editor that resizes itself -- its corner dragged, its zoom changed --
  // asks through IPlugFrame::resizeView, and the frame said no to every
  // request: a view that waits for onSize(), as Steinberg's own do, kept its
  // size, editorSize() never moved, and the caller, told to follow it, had
  // nothing to follow. The fixture's view asks for 640x480 as it is attached.
  {
    int notAWindow = 0; // the fixture's view never touches the window
    const bool opened = plugin->hasEditor() && plugin->openEditor(&notAWindow);
    check(opened, "the fixture's editor opens");
    if (opened) {
      uint32_t w = 0, h = 0;
      const bool sized = plugin->editorSize(w, h);
      std::snprintf(line, sizeof(line), "an editor that asks for 640x480 is that size, for the "
                    "caller to follow (%ux%u; resizeView %s, onSize %s)", (unsigned) w,
                    (unsigned) h, readEnv("SONORE_SPLIT_RESIZE_ANSWER") == 1 ? "accepted" : "refused",
                    envText("SONORE_SPLIT_RESIZE_ONSIZE").empty()
                        ? "never"
                        : envText("SONORE_SPLIT_RESIZE_ONSIZE").c_str());
      check(sized && w == 640 && h == 480 && readEnv("SONORE_SPLIT_RESIZE_ANSWER") == 1, line);
      // And the caller's window dragged to 800x600: canResize(),
      // checkSizeConstraint() and onSize(), as a Steinberg host does.
      const bool took = plugin->setEditorSize(800, 600);
      const bool resized = plugin->editorSize(w, h);
      std::snprintf(line, sizeof(line), "the caller resizes the editor to 800x600 (%s, %ux%u, onSize %s)",
                    took ? "taken" : "refused", (unsigned) w, (unsigned) h,
                    envText("SONORE_SPLIT_RESIZE_ONSIZE").c_str());
      check(took && resized && w == 800 && h == 600 && envText("SONORE_SPLIT_RESIZE_ONSIZE") == "800x600",
            line);
      plugin->closeEditor();
    }
  }

  plugin->release();
  plugin.reset();
  std::snprintf(line, sizeof(line), "and unloading disconnects both before terminating them "
                "(%d left)", readEnv("SONORE_SPLIT_CONNECTED"));
  check(readEnv("SONORE_SPLIT_CONNECTED") == 0, line);

  checkRefusedInitialize(found.front());

  // ── Two parts, each with programs, and groups in them ────────────────────
  {
    for (const char* name : {"SONORE_SPLIT_RENAMED", "SONORE_SPLIT_UNHIDDEN", "SONORE_SPLIT_P401",
                             "SONORE_SPLIT_P402", "SONORE_SPLIT_NEW_PROGRAMS"})
      clearEnv(name);
    setEnv("SONORE_SPLIT_UNITS", "1");
    auto parts = sonore::host::loadPlugin(found.front());
    clearEnv("SONORE_SPLIT_UNITS");
    const bool ready = parts && parts->prepare(48000.0, 64, 2);
    check(ready && parts->numParameters() == 3, "a plugin of two parts loads, one program control of its two hidden");
    if (ready && parts->numParameters() == 3) {
      check(parts->parameter(0).automatable && !parts->parameter(1).automatable && parts->parameter(1).readOnly &&
                !parts->parameter(2).automatable && !parts->parameter(2).readOnly,
            "one of them can be automated: not its meter, nor a control the plugin does not say it of");
      check(parts->parameter(0).module == "Part 1/Filter" && parts->parameter(1).module.empty() &&
                parts->parameter(2).module == "Part 2",
            ("a parameter is in the group the plugin has it in (\"" + parts->parameter(0).module + "\", \"" +
             parts->parameter(2).module + "\")").c_str());
      const std::string gain = parts->parameterText(0, 0.5), off = parts->parameterText(0, 0.0),
                        meter = parts->parameterText(1, 0.5);
      std::snprintf(line, sizeof(line), "a value reads with the unit the plugin names beside it, once (\"%s\", \"%s\", "
                    "\"%s\")", gain.c_str(), off.c_str(), meter.c_str());
      check(gain == "-6.0 dB" && off == "Off" && meter == "2.30 kHz", line);
      std::snprintf(line, sizeof(line), "the presets are the first part's, one with no name in its place (%d: "
                    "\"%s\", \"%s\", \"%s\")", parts->numPresets(), parts->presetName(0).c_str(),
                    parts->presetName(1).c_str(), parts->presetName(2).c_str());
      check(parts->numPresets() == 3 && parts->presetName(0) == "Piano" && parts->presetName(1).empty() &&
                parts->presetName(2) == "Strings", line);
      const bool loaded = parts->loadPreset(1);
      parts->process(io, nullptr);
      std::snprintf(line, sizeof(line), "...and are loaded into it, by its hidden control (0.%03d there, %d in the "
                    "other)", readEnv("SONORE_SPLIT_P401"), readEnv("SONORE_SPLIT_P402"));
      check(loaded && readEnv("SONORE_SPLIT_P401") == 500 && readEnv("SONORE_SPLIT_P402") == 0, line);

      parts->takeParameterInfoChanged();
      setEnv("SONORE_SPLIT_RENAMED", "1");
      setEnv("SONORE_SPLIT_NEW_PROGRAMS", "1");
      parts->process(io, nullptr);
      clearEnv("SONORE_SPLIT_NEW_PROGRAMS");
      const bool told = parts->takeParameterInfoChanged();
      check(told && parts->presetName(2) == "Choir", "a preset renamed in the plugin's editor has its new name");

      // Its list changes under a change nobody has delivered yet.
      parts->setParameterValue(0, 0.123);
      setEnv("SONORE_SPLIT_UNHIDDEN", "1");
      setEnv("SONORE_SPLIT_RESTART", std::to_string(Steinberg_Vst_RestartFlags_kParamTitlesChanged).c_str());
      parts->process(io, nullptr);
      clearEnv("SONORE_SPLIT_RESTART");
      parts->takeParameterInfoChanged();
      parts->setParameterValue(0, 0.234);
      const bool again = parts->takeRestartRequest() && parts->prepare(48000.0, 64, 2);
      parts->process(io, nullptr);
      std::snprintf(line, sizeof(line), "a change waiting as the list is read again still arrives (%d listed, 0.%03d)",
                    parts->numParameters(), readEnv("SONORE_SPLIT_P100"));
      check(again && parts->numParameters() == 4 && readEnv("SONORE_SPLIT_P100") == 234, line);
      clearEnv("SONORE_SPLIT_RENAMED");
      clearEnv("SONORE_SPLIT_UNHIDDEN");
    }
  }

  // ── Automation, as a plugin that joins the points hears it ───────────────
  //
  // VST3 has a plugin draw a straight line from point to point, so a step is
  // two of them: the old value on the sample before, and the new one.
  {
    auto moved = sonore::host::loadPlugin(found.front());
    moved->setAutomationRoom(16);
    std::vector<float> l(256, 0.0f), r(256, 0.0f);
    float* ch[2] = {l.data(), r.data()};
    sonore::AudioBlock<float> io(ch, 2, 256);
    const bool ready = moved->prepare(48000.0, 256, 2);
    moved->process(io, nullptr);
    const auto points = [&](std::initializer_list<int> want) {
      setEnv("SONORE_SPLIT_QUEUES", "0");
      setEnv("SONORE_SPLIT_POINTS", "0");
      moved->process(io, nullptr);
      bool same = readEnv("SONORE_SPLIT_QUEUES") == 1 && readEnv("SONORE_SPLIT_POINTS") == (int) want.size();
      int k = 0;
      for (const int w : want) same = same && readEnv(("SONORE_SPLIT_POINT" + std::to_string(k++)).c_str()) == w;
      if (!same)
        for (int i = 0; i < readEnv("SONORE_SPLIT_POINTS") && i < 8; ++i)
          std::printf("       %d\n", readEnv(("SONORE_SPLIT_POINT" + std::to_string(i)).c_str()));
      return same;
    };
    moved->automate(0, 0.25, 0);
    const bool start = points({25});
    moved->automate(0, 0.5, 100);
    moved->automate(0, 0.75, 101);
    moved->automate(0, 0.75, 200); // no step, and no point before it
    check(ready && start && points({99025, 100050, 101075, 200075}), "a step is the old value on the sample before, and the new one");
    moved->setParameterValue(0, moved->fromNormalised(0, 0.1));
    moved->automate(0, 0.9, 50);
    check(points({10, 49010, 50090}), "with one set by hand it is one queue, from the start of the block");
    std::vector<sonore::host::ParamEdit> edits;
    moved->drainParameterEdits(edits);
    check(std::fabs(moved->toNormalised(0, moved->parameterValue(0)) - 0.9) < 1e-6, "and the plugin's own window hears where it went");
  }

  // Saved at once, audio stopped or not, and with a processor that is not
  // running at all: it is a part of its own here, and hears of nothing unless
  // it is told. And what waited when a session was loaded is not heard after.
  {
    std::vector<float> l(256, 0.0f), r(256, 0.0f);
    float* ch[2] = {l.data(), r.data()};
    sonore::AudioBlock<float> io(ch, 2, 256);
    std::vector<uint8_t> saved;
    auto running = sonore::host::loadPlugin(found.front());
    running->prepare(48000.0, 256, 2);
    running->process(io, nullptr);
    clearEnv("SONORE_SPLIT_P100");
    running->setParameterValue(0, 0.321);
    running->saveState(saved);
    check(readEnv("SONORE_SPLIT_P100") == 321, "saved straight after a block, the processor has the change");
    auto idle = sonore::host::loadPlugin(found.front());
    clearEnv("SONORE_SPLIT_P100");
    idle->setParameterValue(0, 0.654);
    const bool wrote = idle->saveState(saved);
    check(wrote && readEnv("SONORE_SPLIT_P100") == 654, "saved before it was ever prepared, the processor has it");
    idle->prepare(48000.0, 256, 2);
    idle->setParameterValue(0, 0.111);
    bool loaded = idle->loadState(saved.data(), saved.size());
    clearEnv("SONORE_SPLIT_P100"); // before the state it may have it, and does
    idle->process(io, nullptr);
    // The hidden one is moved by the controller as it is loaded.
    auto late = sonore::host::loadPlugin(found.front());
    clearEnv("SONORE_SPLIT_P200");
    loaded = late->loadState(saved.data(), saved.size()) && loaded;
    late->prepare(48000.0, 256, 2);
    late->process(io, nullptr);
    std::snprintf(line, sizeof(line), "nothing set before a session is loaded is heard after it, by the visible one "
                  "(0.%03d) or the hidden (0.%03d)", readEnv("SONORE_SPLIT_P100"), readEnv("SONORE_SPLIT_P200"));
    check(loaded && readEnv("SONORE_SPLIT_P100") == 0 && readEnv("SONORE_SPLIT_P200") == 0, line);
  }

  // ── A knob moved by a MIDI controller ────────────────────────────────────
  //
  // Which parameter a controller moves is the plugin's to say, on the UI
  // thread. The host asked it on the audio thread, message by message, and
  // told the processor alone what came of it.
  {
    clearEnv("SONORE_SPLIT_CC_ELSEWHERE");
    setEnv("SONORE_SPLIT_CC", "74");
    auto learned = sonore::host::loadPlugin(found.front());
    learned->prepare(48000.0, 256, 2);
    std::vector<float> l(256), r(256);
    float* ch[2] = {l.data(), r.data()};
    const auto play = [&](int cc, int value) {
      std::thread([&] {
        sonore::AudioBlock<float> io(ch, 2, 256);
        sonore::MidiBuffer midi;
        if (cc >= 0) midi.addEvent(sonore::MidiMessage::controlChange(0, cc, value), 10);
        learned->process(io, &midi);
      }).join();
    };
    std::vector<sonore::host::ParamEdit> edits;
    play(-1, 0);
    learned->drainParameterEdits(edits);
    edits.clear();
    play(74, 127);
    const int processor = readEnv("SONORE_SPLIT_P100");
    learned->drainParameterEdits(edits);
    bool said = false;
    for (const auto& e : edits)
      said = said || (e.kind == sonore::host::ParamEdit::Kind::kValue && e.index == 0 && e.value == 1.0);
    std::snprintf(line, sizeof(line), "a controller moves the processor (%d), the plugin's window (%.2f) and is told "
                  "to the caller (%s)", processor, learned->parameterValue(0), said ? "yes" : "no");
    check(processor == 1000 && learned->parameterValue(0) == 1.0 && said, line);
    // Another one is learned, while the song plays.
    setEnv("SONORE_SPLIT_CC", "75");
    setEnv("SONORE_SPLIT_RESTART", "32"); // kMidiCCAssignmentChanged
    play(-1, 0);
    clearEnv("SONORE_SPLIT_RESTART");
    learned->drainParameterEdits(edits);
    play(74, 32);
    const int old = readEnv("SONORE_SPLIT_P100");
    play(75, 0);
    learned->drainParameterEdits(edits);
    std::snprintf(line, sizeof(line), "another is learned: the old one moves nothing (%d), the new one does (%d, %.2f)",
                  old, readEnv("SONORE_SPLIT_P100"), learned->parameterValue(0));
    check(old == 1000 && readEnv("SONORE_SPLIT_P100") == 0 && learned->parameterValue(0) == 0.0, line);
    // And one comes with a session.
    std::vector<uint8_t> blob;
    learned->saveState(blob);
    setEnv("SONORE_SPLIT_CC", "76");
    learned->loadState(blob.data(), blob.size());
    play(76, 127);
    check(readEnv("SONORE_SPLIT_P100") == 1000, "and one that came with a session is heard");
    std::snprintf(line, sizeof(line), "the plugin is never asked on another thread (%d times)",
                  readEnv("SONORE_SPLIT_CC_ELSEWHERE"));
    check(readEnv("SONORE_SPLIT_CC_ELSEWHERE") == 0, line);
    learned.reset();
    clearEnv("SONORE_SPLIT_CC");
  }

  // A plugin that says its latency as it is switched on, or off. The host is
  // about to read it, and took it for a request: every prepare asked for the
  // next, and a graph restarted the plugin for as long as it was there.
  {
    float l[64] = {}, r[64] = {};
    float* ch[2] = {l, r};
    sonore::AudioBlock<float> io(ch, 2, 64);
    auto own = sonore::host::loadPlugin(found.front());
    setEnv("SONORE_SPLIT_AT_ACTIVE", std::to_string(Steinberg_Vst_RestartFlags_kLatencyChanged).c_str());
    own->prepare(48000.0, 64, 2);
    const bool on = own->takeRestartRequest();
    own->release();
    const bool off = own->takeRestartRequest();
    // Its buses are another matter: those were settled before it.
    setEnv("SONORE_SPLIT_AT_ACTIVE", std::to_string(Steinberg_Vst_RestartFlags_kIoChanged).c_str());
    own->prepare(48000.0, 64, 2);
    clearEnv("SONORE_SPLIT_AT_ACTIVE");
    const bool buses = own->takeRestartRequest();
    own->prepare(48000.0, 64, 2);
    setEnv("SONORE_SPLIT_RESTART", std::to_string(Steinberg_Vst_RestartFlags_kLatencyChanged).c_str());
    own->process(io, nullptr);
    clearEnv("SONORE_SPLIT_RESTART");
    const bool running = own->takeRestartRequest();
    setEnv("SONORE_SPLIT_AT_ACTIVE", std::to_string(Steinberg_Vst_RestartFlags_kLatencyChanged).c_str());
    clearEnv("SONORE_SPLIT_ACTIVATIONS");
    int polls = 0;
    {
      sonore::host::PluginGraph graph;
      const auto id = graph.addNode(sonore::host::loadPlugin(found.front()));
      graph.connect(sonore::host::PluginGraph::kInput, id);
      graph.connect(id, sonore::host::PluginGraph::kOutput);
      graph.prepare(48000.0, 64, 2);
      for (int i = 0; i < 20; ++i)
        if (graph.needsPrepare() && ++polls) graph.update();
    }
    std::snprintf(line, sizeof(line), "a latency said while the plugin is switched on or off asks for no restart "
                  "(%d of 20 polls of a graph did, %d activations)", polls, readEnv("SONORE_SPLIT_ACTIVATIONS"));
    check(!off && !on && polls == 0 && readEnv("SONORE_SPLIT_ACTIVATIONS") == 1, line);
    clearEnv("SONORE_SPLIT_AT_ACTIVE");
    check(buses && running, "...but other buses do, and a latency that moves while it runs");
  }

  // Play pressed just after a knob was moved: reset() on the audio thread, and
  // the main one inside the process() of no samples that delivers the knob.
  {
    float l[64] = {}, r[64] = {};
    float* ch[2] = {l, r};
    sonore::AudioBlock<float> io(ch, 2, 64);
    auto own = sonore::host::loadPlugin(found.front());
    own->prepare(48000.0, 64, 2);
    own->process(io, nullptr);
    own->setParameterValue(0, 0.25);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    setEnv("SONORE_SPLIT_SLOW_FLUSH", "80");
    setEnv("SONORE_SPLIT_OVERLAPS", "-1");
    std::atomic<bool> drains{false};
    std::thread audio([&] {
      while (!drains.load()) std::this_thread::yield();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      own->reset();
    });
    std::vector<sonore::host::ParamEdit> none;
    drains.store(true);
    own->drainParameterEdits(none);
    const int overlaps = readEnv("SONORE_SPLIT_OVERLAPS");
    audio.join();
    clearEnv("SONORE_SPLIT_SLOW_FLUSH");
    std::snprintf(line, sizeof(line), "a reset waits for a process() of the host's own on another thread "
                  "(setProcessing() called %d times inside it)", overlaps);
    check(overlaps == 0, line);
  }

  // ── The controller's own state ───────────────────────────────────────────
  //
  // A plugin keeps some state in its controller alone -- an editor's open
  // tab, a zoom -- and hands it over through IEditController::getState. The
  // host saved the component's state only, so a session reopened with the
  // sound restored and the editor back at its defaults.
  {
    setEnv("SONORE_SPLIT_TAB", "7");
    auto saved = sonore::host::loadPlugin(found.front());
    std::vector<uint8_t> blob;
    const bool wrote = saved && saved->saveState(blob);
    saved.reset();
    setEnv("SONORE_SPLIT_TAB", "0");
    setEnv("SONORE_SPLIT_RESTORED_TAB", "-1");
    auto reopened = sonore::host::loadPlugin(found.front());
    const bool read = reopened && reopened->loadState(blob.data(), blob.size());
    std::snprintf(line, sizeof(line), "the controller's own state is saved with the session and "
                  "given back to it (tab %d, 7 saved)", readEnv("SONORE_SPLIT_RESTORED_TAB"));
    check(wrote && read && readEnv("SONORE_SPLIT_RESTORED_TAB") == 7, line);
    // A session saved before -- the component's bytes and nothing else --
    // still loads, and leaves the controller's state alone.
    setEnv("SONORE_SPLIT_RESTORED_TAB", "-1");
    const uint8_t none = 0;
    check(reopened && reopened->loadState(&none, 0) && readEnv("SONORE_SPLIT_RESTORED_TAB") == -1,
          "...and a session saved with the component's state alone still loads");
    reopened.reset();
    clearEnv("SONORE_SPLIT_TAB");
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE VST3 SPLIT PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
