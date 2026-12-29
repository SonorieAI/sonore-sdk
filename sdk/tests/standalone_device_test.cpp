// SPDX-License-Identifier: Apache-2.0
// The standalone on a machine whose sound card comes and goes.
//
// Run with LD_LIBRARY_PATH at the stand-ins in linux_audio_fakes.cpp, which is
// what CTest does: a real card cannot be unplugged by a test.
#define SONORE_BUILD_STANDALONE 1
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static std::atomic<int> g_blocks{0}, g_notes{0}, g_letGo{0};

/** What came in, as much later as it says. */
struct SonoreDsp {
  static constexpr size_t kAhead = 480;
  std::vector<float> held[2];
  size_t at = 0;
  void prepare(const sonore::ProcessSpec&) {
    for (auto& h : held) h.assign(kAhead, 0.0f);
    at = 0;
  }
  int latencySamples() const { return (int) kAhead; }
  void process(sonore::ProcessContext& ctx, const float*) {
    for (size_t i = 0; i < ctx.main.getNumSamples(); ++i, at = (at + 1) % kAhead)
      for (size_t c = 0; c < ctx.main.getNumChannels() && c < 2; ++c)
        std::swap(ctx.main.getChannelPointer(c)[i], held[c][at]);
    for (const auto m : ctx.midi) {
      g_notes += m.getMessage().isNoteOn();
      g_letGo += m.getMessage().isController() && m.getMessage().getControllerNumber() == 123;
    }
    ++g_blocks;
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.device", "Device", "Sonorie", "1.0.0", "Counts its blocks.",
    "https://sonorie.com", false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr,
    nullptr, 2, 2,
};

#include <sonore/clap_wrapper.h>
#define main standaloneMain
#include <sonore/standalone.h>
#undef main

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static bool plays() {
  const int from = g_blocks;
  for (int i = 0; i < 1000 && g_blocks < from + 10; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  return g_blocks >= from + 10;
}

static void write(const std::string& path, const std::string& text) {
  if (std::FILE* f = std::fopen(path.c_str(), "w")) {
    std::fputs(text.c_str(), f);
    std::fclose(f);
  }
}

/** Sound cards, first to last, as the kernel lists them. */
static void cards(const std::string& folder, const std::vector<std::string>& names) {
  std::string pcm, list;
  for (size_t i = 0; i < names.size(); ++i) {
    const std::string n = std::to_string(i);
    pcm += "0" + n + "-00: " + names[i] + " : " + names[i] + " : playback 1 : capture 1\n";
    list += " " + n + " [" + names[i] + "]: USB-Audio - " + names[i] + "\n";
    ::mkdir((folder + "/card" + n).c_str(), 0755);
    write(folder + "/card" + n + "/id", names[i] + "\n");
  }
  write(folder + "/pcm", pcm);
  write(folder + "/cards", list);
}

/** The program run with these arguments: its exit code. */
static int runs(std::vector<std::string> args) {
  args.insert(args.begin(), "standalone");
  std::vector<char*> argv;
  for (std::string& a : args) argv.push_back(&a[0]);
  argv.push_back(nullptr);
  return standaloneMain((int) args.size(), argv.data());
}

/** The program run with these arguments in a process of its own, and sent
 *  `signal` once it plays: its exit code, or -1 when it did not end itself. */
static int endedBy(int signal, std::vector<std::string> args) {
  int said[2];
  if (pipe(said) != 0) return -1;
  const pid_t child = fork();
  if (child == 0) {
    dup2(said[1], 1);
    close(said[0]);
    close(said[1]);
    for (const int s : {SIGINT, SIGTERM, SIGHUP}) ::signal(s, SIG_DFL); // whoever runs the tests may ignore one
    args.insert(args.begin(), "standalone");
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(&a[0]);
    argv.push_back(nullptr);
    execv("/proc/self/exe", argv.data());
    _exit(127);
  }
  close(said[1]);
  std::string text;
  char c = 0;
  while (read(said[0], &c, 1) == 1) {
    text += c;
    if (c == '\n' && text.find("Audio output") != std::string::npos) {
      kill(child, signal);
      if (signal == SIGHUP) { // a terminal that closes, and then its shell
        usleep(3000);
        kill(child, signal);
      }
      text.clear();
    }
  }
  close(said[0]);
  int status = 0;
  waitpid(child, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/** A program that has been asked to end and does not: whether a second Ctrl+C
 *  is what ends it. */
static bool secondEndsIt() {
  int said[2];
  if (pipe(said) != 0) return false;
  const pid_t child = fork();
  if (child == 0) {
    ::signal(SIGINT, SIG_DFL);
    sonore::standalone::endAsked = false;
    sonore::standalone::endWhenAsked();
    bool ok = ::write(said[1], "1", 1) == 1;
    while (!sonore::standalone::endAsked) usleep(1000);
    ok = ok && ::write(said[1], "2", 1) == 1;
    for (;;) usleep(1000);
  }
  char c = 0;
  const bool ready = read(said[0], &c, 1) == 1 && c == '1';
  kill(child, SIGINT);
  const bool lived = read(said[0], &c, 1) == 1 && c == '2';
  kill(child, SIGINT);
  int status = 0;
  waitpid(child, &status, 0);
  close(said[0]);
  close(said[1]);
  return ready && lived && WIFSIGNALED(status) && WTERMSIG(status) == SIGINT;
}

static void (*handlerOf(int signal))(int) {
  struct sigaction now {};
  ::sigaction(signal, nullptr, &now);
  return now.sa_handler;
}

static std::string marked(const std::vector<std::string>& list, int index) {
  return index >= 0 && index < (int) list.size() ? list[(size_t) index] : std::string();
}

int main(int argc, char** argv) {
  using namespace sonore::standalone;
  if (argc > 1) { // endedBy()
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    return standaloneMain(argc, argv);
  }
  std::printf("-- the standalone and its sound card --\n");
  // The devices somebody chose here last time are not this test's business.
  char home[] = "/tmp/sonore_device_XXXXXX";
  if (!mkdtemp(home)) return 1;
  setenv("XDG_CONFIG_HOME", home, 1);
  setenv("HOME", home, 1);

  void* jack = dlopen("libjack.so.0", RTLD_LAZY);
  void* alsa = dlopen("libasound.so.2", RTLD_LAZY);
  const auto noServer = jack ? (void (*)(int)) dlsym(jack, "fake_jack_absent") : nullptr;
  const auto unplug = alsa ? (void (*)(int)) dlsym(alsa, "fake_alsa_unplug") : nullptr;
  if (!noServer || !unplug) {
    std::printf("  FAIL the stand-ins were not the libraries that loaded\n");
    return 1;
  }
  noServer(1);
  unplug(1);

  App app;
  PlatformAudio audio;
  check(!startLiveAudio(app, audio, -1), "with nothing plugged in, nothing plays");
  DeviceHub hub{app, audio};
  hub.begin(/*asked=*/false, /*input=*/0);
  int found = 0;
  for (int poll = 0; poll < 200; ++poll) found += hub.serviceNoOutput();
  check(found == 0 && !hub.open, "nor however long it looks");

  unplug(0);
  int polls = 0;
  while (polls < 200 && !hub.serviceNoOutput()) ++polls;
  check(hub.open && polls <= 10 && plays(), "the headphones go in, and it plays through them");
  check(!hub.name.empty() && hub.sampleRate() > 0.0, "and says through what");
  check(app.inputOpen && hub.inputIndex == 0, "with the input it was started with");
  check(!hub.serviceNoOutput(), "and is content");

  unplug(1);
  for (int i = 0; i < 1000 && hub.open; ++i) {
    hub.serviceDeviceLost();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  check(!hub.open && !hub.serviceNoOutput(), "the last output pulled out leaves silence");
  unplug(0);
  for (polls = 0; polls < 200 && !hub.serviceNoOutput(); ++polls) {
  }
  check(hub.open && polls <= 10 && plays(), "and plays again when it is back");

  unplug(1);
  check(!hub.select("system", 0, std::string()), "a device somebody picks may refuse");
  unplug(0);
  for (found = 0, polls = 0; polls < 200; ++polls) found += hub.serviceNoOutput();
  check(found == 0 && !hub.open, "and nothing else is played through in its place");

  // The keyboard goes in after the program has started, and out again.
  {
    const std::string file = std::string(home) + "/clients";
    sonore::alsaseqdetail::clientsFile() = file;
    const auto connected = (const char* (*) ()) dlsym(alsa, "fake_seq_connected");
    const auto feed = (void (*)(int, int, const uint8_t*, int)) dlsym(alsa, "fake_seq_feed");
    const auto plug = [&](const char* clients) {
      if (std::FILE* f = std::fopen(file.c_str(), "w")) {
        std::fputs(clients, f);
        std::fclose(f);
      }
    };
    startMidi(app);
    check(app.midiOpen && connected && !*connected() && !followMidi(app), "with no keyboard, it waits for one");
    plug("Client  20 : \"Keys\" [Kernel Legacy]\n  Port   0 : \"Keys MIDI 1\" (RWeX) [In/Out]\n");
    check(followMidi(app) && app.midiOpen && std::string(connected()) == "20:0 ", "plugged in, it plays");
    const uint8_t note[] = {0x90, 60, 100};
    if (feed) feed(20, 0, note, 3);
    plug("");
    check(followMidi(app) && app.midiOpen && !*connected() && app.midiReleaseAll.load(),
          "pulled out, what it held is released, and the next one is waited for");

    // Another program's port comes and goes while a chord is held.
    {
      const std::string one = "Client  20 : \"Keys\" [Kernel Legacy]\n  Port   0 : \"Keys MIDI 1\" (RWeX) [In/Out]\n";
      const std::string two = "Client  24 : \"Pads\" [Kernel Legacy]\n  Port   0 : \"Pads MIDI 1\" (RWeX) [In/Out]\n";
      const std::string other = "Client 129 : \"Browser\" [User Legacy]\n  Port   0 : \"Browser out\" (R-e-) [Out]\n";
      plug(one.c_str());
      startMidi(app);
      app.midiReleaseAll = false;
      plug((one + other).c_str());
      followMidi(app);
      const bool came = app.midiReleaseAll.load();
      plug(one.c_str());
      followMidi(app);
      check(!came && !app.midiReleaseAll.load() && app.midiOpen && std::string(connected()) == "20:0 ",
            "another program that opens a port, and closes it, cuts nothing");
      check(!followMidi(app), "and is seen once");
      plug((one + two + other).c_str());
      check(followMidi(app) && std::string(connected()) == "20:0 24:0 ", "a second keyboard plays too");
      app.midiReleaseAll = false;
      plug((two + other).c_str());
      check(followMidi(app) && std::string(connected()) == "24:0 " && app.midiReleaseAll.load(),
            "and one that is pulled out lets go of what it held");
    }

    // In and out again faster than anybody looks: the list is as it was.
    const auto leave = (void (*)(int, int)) dlsym(alsa, "fake_seq_exit");
    const char* const keys = "Client  20 : \"Keys\" [Kernel Legacy]\n  Port   0 : \"Keys MIDI 1\" (RWeX) [In/Out]\n";
    const auto wait = [] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); };
    plug(keys);
    for (const int chosen : {-1, 1}) {
      startMidi(app, chosen);
      check(std::string(connected()) == "20:0 " && !followMidi(app), chosen < 0 ? "every keyboard" : "one that was chosen");
      app.midiReleaseAll = false;
      leave(21, 0);
      wait();
      check(!followMidi(app) && app.midiOpen, "goes on when another one is pulled out");
      leave(20, 0);
      for (int i = 0; i < 100 && !*connected(); ++i) { // what is told of it is another thread
        followMidi(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      check(app.midiOpen && std::string(connected()) == "20:0 " && app.midiReleaseAll.load(),
            "pulled out and in again between two looks, it lets go and plays on");
      check(!followMidi(app), "once");
    }

    // Played while there is no output, and then there is one.
    dropUnplayedEvents(&app.instance, hub);
    for (int i = 0; i < 40; ++i) feed(20, 0, note, 3);
    wait();
    dropUnplayedEvents(&app.instance, hub);
    g_notes = g_letGo = 0;
    check(!hub.open && hub.select("system", 1, std::string()) && plays() && g_notes == 0,
          "what was played into silence is not played all at once when there is sound");
    check(g_letGo == 16, "and nothing of it is left holding");
    feed(20, 0, note, 3);
    for (int i = 0; i < 500 && g_notes == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    check(g_notes == 1, "the next note is played");
    stopMidi(app);
  }

  // The bar and the page mark what plays, by its place in the list there is.
  {
    const std::string folder = std::string(home) + "/asound";
    ::mkdir(folder.c_str(), 0755);
    alsadetail::cardsFolder() = folder;
    cards(folder, {"Laptop", "Scarlett"});
    hub.changedSinceLastPush();
    const auto playing = [&] {
      const auto d = shellDevices(hub);
      return marked(d.outputs, d.output);
    };
    const auto recording = [&] {
      const auto d = shellDevices(hub);
      return marked(d.inputs, d.input);
    };
    check(hub.select("system", 0, std::string()) && playing() == "ALSA: default",
          "with no JACK server, what plays instead of it is what is marked");
    const auto place = [](const std::vector<std::string>& list) {
      for (size_t i = 0; i < list.size(); ++i)
        if (list[i].find("Scarlett") != std::string::npos) return (int) i;
      return -1;
    };
    const int out = place(PlatformAudio::listDevices()), in = place(PlatformAudioInput::listDevices());
    check(out > 0 && in > 0 && hub.select("system", out, std::string()) && hub.select("input", in, std::string()),
          "an interface is chosen, to play and to record");
    hub.changedSinceLastPush();
    const std::string wasOut = playing(), wasIn = recording();
    cards(folder, {"HDMI", "Laptop", "Scarlett"});
    check(hub.changedSinceLastPush() && playing() == wasOut && recording() == wasIn &&
              wasOut.find("Scarlett") != std::string::npos && wasIn.find("Scarlett") != std::string::npos,
          "and is still what is marked when another card has come ahead of it");
    check(!hub.changedSinceLastPush(), "which is said once");
    cards(folder, {"Scarlett"});
    check(hub.changedSinceLastPush() && playing() == wasOut && recording() == wasIn, "or two have gone");

    // Pulled out, and back: the default is what plays, and then it again. Its
    // number came back without its name, and named its neighbour next.
    const auto numbered = [&] {
      const std::vector<std::string> list = PlatformAudio::listDevices();
      return hub.index >= 0 && (size_t) hub.index < list.size() ? list[(size_t) hub.index] : std::string();
    };
    cards(folder, {"Laptop"});
    hub.reopenOutput();
    check(hub.open && hub.index < 0 && hub.entry.empty(), "pulled out, the default plays");
    cards(folder, {"Laptop", "Scarlett"});
    hub.reopenOutput();
    hub.changedSinceLastPush();
    check(hub.open && numbered() == wasOut, "back again, it does");
    cards(folder, {"HDMI", "Laptop", "Scarlett"});
    check(hub.changedSinceLastPush() && numbered() == wasOut, "and it is still that one when another card comes ahead of it");
  }

#if defined(SONORE_HAS_WEBVIEW_BACKEND)
  // Picked from the list the window was given, after a card in it has gone and
  // before the list says so.
  {
    const std::string folder = alsadetail::cardsFolder();
    Instance* inst = &app.instance;
    installDeviceBridge(inst, hub);
    const auto place = [](const std::vector<std::string>& list) {
      for (size_t i = 0; i < list.size(); ++i)
        if (list[i].find("Scarlett") != std::string::npos) return (int) i;
      return -1;
    };
    // The page is told of all four; then one goes, and the Scarlett is clicked.
    const auto clicked = [&](const char* backend, const std::vector<std::string>& left) {
      cards(folder, {"HDMI", "Webcam", "Scarlett", "Vocoder"});
      hub.select("system", 0, std::string());
      hub.select("input", -1, std::string());
      pushDevices(inst, hub);
      sonore::BridgeMessage m;
      m.kind = sonore::BridgeMessage::Kind::SelectDevice;
      m.backend = backend;
      m.index = place(m.backend == "input" ? PlatformAudioInput::listDevices() : PlatformAudio::listDevices());
      cards(folder, left);
      inst->webview.onMessage(m);
    };
    const auto isScarlett = [&](const std::string& name) { return place({name}) == 0; };
    clicked("input", {"HDMI", "Scarlett", "Vocoder"});
    check(app.inputOpen && isScarlett(app.audioInput.deviceName()), "the input that was picked is what opens");
    clicked("system", {"HDMI", "Scarlett", "Vocoder"});
    check(hub.open && isScarlett(hub.name), "and the output");
    clicked("input", {"HDMI", "Webcam", "Vocoder"});
    check(!app.inputOpen, "an input that has gone opens no other");
    clicked("system", {"HDMI", "Webcam", "Vocoder"});
    check(hub.open && hub.index == 0 && plays(), "nor does an output, and what was playing goes on");
    inst->webview.onMessage = nullptr;
  }
#endif

  // The plugin's own notes, on a synth, when the output they were timed by goes.
  {
    struct Synth : public sonore::midiout::Sink {
      void send(const sonore::MidiMessage& m, double seconds) override {
        pedals += m.isController() && m.getControllerNumber() == 64 && m.getControllerValue() == 0;
        ends += pedals > ends && m.isController() && m.getControllerNumber() == 123;
        when = seconds;
      }
      bool close() override { return true; }
      const std::string& error() const override { return none; }
      std::string none;
      int pedals = 0, ends = 0;
      double when = 0.0;
    } synth;
    const auto refuse = (void (*)(int)) dlsym(alsa, "fake_alsa_refuse");
    hub.select("system", 0, std::string());
    app.midiSink = &synth;
    check(hub.select("system", 1, std::string()) && plays() && synth.pedals == 0 && synth.ends == 0,
          "a switch that works cuts nothing the plugin is holding on a synth");
    refuse(1);
    check(!hub.select("system", 0, std::string()) && synth.ends == 16, "one that is refused lets go of it");
    check(synth.when > 0.0 && synth.when == (double) app.framesElapsed / app.sampleRate, "at the time it is");
    refuse(0);
    check(hub.select("system", 0, std::string()) && plays() && synth.ends == 16, "and playing again sends no more");
    unplug(1);
    for (int i = 0; i < 1000 && hub.open; ++i) {
      hub.serviceDeviceLost();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(!hub.open && synth.ends == 32, "the last output pulled out lets go of it too");
    unplug(0);
    app.midiSink = nullptr;
  }

  // The last output goes, and the next one that comes runs at another rate.
  {
    hub.select("system", 0, std::string());
    hub.select("input", 0, std::string());
    check(app.inputOpen && app.audioInput.sampleRate() == 48000.0, "the input is at the output's rate");
    unplug(1);
    for (int i = 0; i < 1000 && hub.open; ++i) {
      hub.serviceDeviceLost();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    unplug(0);
    ((void (*)(int)) dlsym(jack, "fake_jack_rate"))(44100);
    noServer(0);
    for (polls = 0; polls < 200 && !hub.serviceNoOutput(); ++polls) {
    }
    check(hub.open && hub.sampleRate() == 44100.0 && app.inputOpen && app.audioInput.sampleRate() == 44100.0,
          "and still is when an output has been waited for, at another rate");
    noServer(1);
    hub.select("input", -1, std::string());
  }

  hub.stopAll();
  if (!app.inputOpen) startLiveInput(app, 0, 48000.0);
  const std::string take = std::string(home) + "/take.wav";
  const uint64_t frames = captureLive(app, 0.25, take.c_str());
  sonore::WavData heard;
  const bool read = sonore::readWav(take.c_str(), &heard);
  float quietest = 1.0f;
  if (read)
    for (size_t i = 0; i < heard.samples.size(); ++i) quietest = std::min(quietest, std::fabs(heard.samples[i]));
  check(frames == 12000 && read && heard.samples.size() == 24000, "a recording is as long as was asked");
  check(quietest > 0.2f, "and is the performance from end to end, not the plugin's wait before it");
  app.inputOpen = false;
  app.audioInput.stop();

  // Ctrl+C, `kill`, the terminal closed: the recording was lost with the
  // process, being written last.
  {
    check(handlerOf(SIGTERM) != &signalAsksToEnd && handlerOf(SIGINT) != &signalAsksToEnd,
          "nothing but the program's own loop asks for the signals");
    for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
      const std::string file = std::string(home) + "/ended" + std::to_string(signal) + ".mid";
      sonore::MidiFileData made;
      const int code = endedBy(signal, {"--play", "60", "--midi-out-file", file});
      std::printf("       %s: exit code %d\n", strsignal(signal), code);
      check(code == 0 && sonore::readMidiFile(file.c_str(), &made), "asked to end while it plays, it writes the MIDI file");
    }
    check(secondEndsIt(), "a second Ctrl+C ends a program that is stuck");
    const auto own = [](int) {};
    ::signal(SIGHUP, SIG_IGN);
    ::signal(SIGTERM, own);
    endWhenAsked();
    check(handlerOf(SIGHUP) == SIG_IGN && handlerOf(SIGTERM) == own,
          "a signal that nohup ignores, or the plugin handles, is left alone");
    ::signal(SIGHUP, SIG_DFL);
    ::signal(SIGTERM, SIG_DFL);
  }

  // A MIDI file that was asked for and could not be written: said, and the
  // program ended as if all had gone well.
  {
    const std::string good = std::string(home) + "/played.mid", bad = std::string(home) + "/no-such-folder/played.mid";
    sonore::MidiFileData made;
    check(runs({"--play", "0.05", "--midi-out-file", good}) == 0 && sonore::readMidiFile(good.c_str(), &made),
          "--play writes the MIDI file and ends with 0");
    check(runs({"--play", "0.05", "--midi-out-file", bad}) == 1, "and with 1 when it could not");
    check(runs({"--capture", take, "--seconds", "0.05", "--input-device", "0", "--midi-out-file", good}) == 0 &&
              runs({"--capture", take, "--seconds", "0.05", "--input-device", "0", "--midi-out-file", bad}) == 1,
          "and so does --capture");
    check(runs({"--render", take, "0.05", "--midi-out-file", good}) == 0 &&
              runs({"--render", take, "0.05", "--midi-out-file", bad}) == 1,
          "as --render does");
    check(runs({"--verify", "--midi-out-file", good}) == 0 && runs({"--verify", "--midi-out-file", bad}) == 1,
          "and --verify");
  }
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
