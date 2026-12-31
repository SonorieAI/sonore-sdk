// SPDX-License-Identifier: Apache-2.0
// The two Linux outputs, against stand-ins for the libraries they load.
//
// jack_test.cpp is the one with a real server. This is for what a real one
// cannot be asked for on demand: a cycle that grew while playing, a MIDI
// interface listed before the sound card, a device that does not take floats.
//
// Run with LD_LIBRARY_PATH at the stand-ins, which is what CTest does.
#include <sonore/audio_input.h>
#include <sonore/audio_alsa.h>
#include <sonore/audio_jack.h>
#include <sonore/midi_input.h>
#include <sonore/midi_output.h>

#include <thread>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

// A machine with a keyboard of two ports, the kernel's own clients, and a
// program that plays.
static const char* const kClients =
    "Client info\n  cur  clients : 5\n  peak clients : 5\n  max  clients : 192\n\n"
    "Client   0 : \"System\" [Kernel Legacy]\n"
    "  Port   0 : \"Timer\" (Rwe-) [Out]\n"
    "  Port   1 : \"Announce\" (R-e-) [Out]\n"
    "    Connecting To: 128:0\n"
    "Client  14 : \"Midi Through\" [Kernel Legacy]\n"
    "  Port   0 : \"Midi Through Port-0\" (RWe-) [In/Out]\n"
    "Client  20 : \"Keys \"49\"\" [Kernel Legacy]\n"
    "  Port   0 : \"Keys \"49\" MIDI 1\" (RWeX) [In/Out]\n"
    "    Connecting To: 130:0[real:0]\n"
    "  Port   1 : \"Keys \"49\" MIDI 2\" (R-e-) [Out]\n"
    "Client  24 : \"Synth\" [Kernel]\n" // as before Linux 6.5
    "  Port   0 : \"Synth MIDI 1\" (-We-)\n"
    "  Port   3 : \"Synth thru\" (R-e-)\n"
    "Client 128 : \"VMPK Output\" [User Legacy]\n"
    "  Port   0 : \"VMPK Output\" (R-e-) [Out]\n"
    "  Port   1 : \"private\" (r-e-) [Out]\n";

/** What arrives by the time `last` has: "status.d1.d2 " each, SysEx in hex. */
static std::string arrives(sonore::midiin::MessageQueue& queue, const char* last) {
  std::string got;
  for (int i = 0; i < 400 && got.find(last) == std::string::npos; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    sonore::MidiBuffer block;
    queue.drain(block);
    char text[16];
    for (const auto m : block) {
      std::snprintf(text, sizeof(text), "%02x.%d.%d ", (unsigned) m.getMessage().getRawStatus() & 0xff,
                    (int) m.getMessage().getRawData1(), (int) m.getMessage().getRawData2());
      got += text;
    }
    for (const auto* e = block.sysexBegin(); e != block.sysexEnd(); ++e) {
      got += "[";
      for (int b = 0; b < (int) e->length; ++b) {
        std::snprintf(text, sizeof(text), "%02x", (unsigned) block.sysexData(*e)[b]);
        got += text;
      }
      got += "] ";
    }
  }
  std::printf("     %s\n", got.c_str());
  return got;
}

static void testMidiIn(void* alsa) {
  using sonore::midiin::Device;
  const auto feed = (void (*)(int, int, const uint8_t*, int)) dlsym(alsa, "fake_seq_feed");
  const auto connected = (const char* (*) ()) dlsym(alsa, "fake_seq_connected");
  const auto client = (const char* (*) ()) dlsym(alsa, "fake_seq_client");
  const auto held = (int (*)()) dlsym(alsa, "fake_seq_open");
  check(feed && connected && client && held, "there is a sequencer to stand in");
  if (!feed || !connected || !client || !held) return;
  static sonore::midiin::MessageQueue queue;
  Device in;
  const std::string file = "/tmp/sonore_clients_" + std::to_string(getpid());
  sonore::alsaseqdetail::clientsFile() = file;
  check(Device::listDevices().size() == 1 && in.open(&queue) && !*connected(),
        "with no keyboard there is this program's own port, and it opens");
  if (std::FILE* f = std::fopen(file.c_str(), "w")) {
    std::fputs(kClients, f);
    std::fclose(f);
  }
  const std::vector<std::string> names = Device::listDevices();
  for (const std::string& n : names) std::printf("       %s\n", n.c_str());
  check(names == std::vector<std::string>{"ALSA virtual rawmidi port", "Midi Through Port-0", "Keys \"49\" MIDI 1",
                                          "Keys \"49\" MIDI 2", "Synth thru", "VMPK Output"},
        "the keyboards plugged in are listed by name, and so is a program that plays");
  check(in.open(&queue) && std::strcmp(connected(), "20:0 20:1 24:3 ") == 0 && held() == 1,
        "with none chosen every keyboard plays, and no other program");
  check(std::string(client()).find("linux_audio") != std::string::npos, "in a patchbay it has the program's name");
  check(in.open(&queue, 3) && std::strcmp(connected(), "20:1 ") == 0 && in.deviceName() == names[3],
        "one that is chosen plays alone");
  check(in.open(&queue, 0) && !*connected() && in.deviceName() == names[0], "and the program's own port takes only what is connected to it");
  // A MIDI 2.0 keyboard, as the kernel's documentation shows one: port 0 is all
  // of it, and the ports after it are its groups.
  if (std::FILE* f = std::fopen(file.c_str(), "w")) {
    std::fputs("Client  20 : \"ProtoZOA\" [Kernel UMP MIDI1]\n"
               "  UMP Endpoint: ProtoZOA\n"
               "  UMP Block 0: ProtoZOA Main [Active]\n"
               "    Groups: 1-1\n"
               "  Port   0 : \"MIDI 2.0\" (RWeX) [In/Out]\n"
               "  Port   1 : \"ProtoZOA Main\" (RWeX) [In/Out]\n"
               "  Port   2 : \"ProtoZOA Ext IN\" (-We-) [Out]\n"
               "  Port   3 : \"ProtoZOA Ext OUT\" (R-e-) [In]\n"
               "Client  24 : \"Sender\" [Kernel UMP MIDI1]\n" // no port 0 to listen to: its group then
               "  Port   0 : \"MIDI 2.0\" (-We-) [Out]\n"
               "  Port   1 : \"Sender Main\" (R-e-) [In]\n",
               f);
    std::fclose(f);
  }
  check(in.open(&queue) && std::strcmp(connected(), "20:0 24:1 ") == 0,
        "a MIDI 2.0 keyboard is connected to once, not again for each of its groups");
  check(Device::listDevices().size() == 5 && in.open(&queue, 2) && std::strcmp(connected(), "20:1 ") == 0,
        "and any of its groups can still be chosen alone");
  if (std::FILE* f = std::fopen(file.c_str(), "w")) {
    std::fputs(kClients, f);
    std::fclose(f);
  }
  in.open(&queue);
  // Two quarter frames, a song select, a tune request, a program change, and a
  // note with a second on its running status -- which a system message ends.
  const uint8_t wire[] = {0xF1, 0x04, 0xF1, 0x15, 0xF3, 0x07, 0xF6, 0xC0, 0x05,
                          0x90, 60,   100,  64,   100,  0xF3, 0x01, 0x22, 0xF0, 0x7E, 0xF7, 0x33, 0x80, 60, 0};
  feed(20, 0, wire, sizeof(wire));
  check(arrives(queue, "80").find("f1.4.0 f1.21.0 f3.7.0 f6.0.0 c0.5.0 90.60.100 90.64.100 f3.1.0 80.60.0 ") == 0,
        "every message is the length it is, time code among them");
  // One keyboard's SysEx, and another's note in the middle of it.
  const uint8_t head[] = {0xF0, 0x7D, 1, 2}, note[] = {0x91, 61, 99}, tail[] = {3, 4, 0xF7}, end[] = {0x81, 61, 0};
  feed(20, 0, head, 4);
  feed(24, 3, note, 3);
  feed(20, 0, tail, 3);
  feed(24, 3, end, 3);
  const std::string both = arrives(queue, "81.61.0");
  check(both.find("91.61.99") != std::string::npos && both.find("[f07d01020304f7]") != std::string::npos,
        "a SysEx with another keyboard's note in the middle of it arrives, and so does the note");
  in.close();
  check(held() == 0, "closed, nothing is left open");
  std::remove(file.c_str());
}

static void testMidiOut(void* alsa) {
  const auto written = (int (*)(const uint8_t**)) dlsym(alsa, "fake_midi_written");
  const auto open = (int (*)()) dlsym(alsa, "fake_seq_open");
  if (!written || !open) return;
  sonore::midiout::Device out;
  {
    const std::string file = "/tmp/sonore_clients_" + std::to_string(getpid());
    if (std::FILE* f = std::fopen(file.c_str(), "w")) {
      std::fputs(kClients, f);
      std::fclose(f);
    }
    const auto connected = (const char* (*) ()) dlsym(alsa, "fake_seq_connected");
    const std::vector<std::string> names = sonore::midiout::Device::enumerate();
    check(names == std::vector<std::string>{"ALSA virtual port", "Midi Through Port-0", "Keys \"49\" MIDI 1",
                                            "Synth MIDI 1"},
          "what can be played to is listed by name");
    check(out.open(3) && connected && std::string(connected()) == "to 24:0", "and the synth that is chosen is the one played");
    check(!out.open(4) && !out.error().empty(), "a number past the last is refused");
    std::remove(file.c_str());
  }
  check(out.open(0) && out.open(0) && open() == 1, "a MIDI output opened twice is one port, not two");
  const auto waits = (int (*)()) dlsym(alsa, "fake_midi_waits");
  check(waits && waits() == 0, "nor does it wait for whoever listens, with the audio thread standing there");
  const uint8_t* bytes = nullptr;
  const int before = written(&bytes);
  out.send(sonore::MidiMessage::noteOn(3, 60, 100), 0.0);
  uint8_t dump[300] = {0xF0};
  for (int i = 1; i < 299; ++i) dump[i] = (uint8_t) (i & 0x7F);
  dump[299] = 0xF7;
  check(out.sendSysex(dump, sizeof(dump), 0.0) && written(&bytes) == before + 303 &&
            std::memcmp(bytes + before + 3, dump, sizeof(dump)) == 0,
        "SysEx goes out whole");
  check(!out.sendSysex(dump, 299, 0.0) && written(&bytes) == before + 303 && out.droppedEvents() == 0,
        "and one that is not whole does not");
  out.close();
  bool quiet = false;
  for (int i = before + 3; i + 2 < written(&bytes); i += 3)
    quiet = quiet || (bytes[i] == 0xB3 && bytes[i + 1] == 123);
  check(quiet && open() == 0, "and closed with a note on, it turns it off first");
  check(waits && waits() == 1, "which is worth waiting for");
}

int main() {
  using namespace sonore::standalone;
  std::printf("-- linux audio --\n");
  void* jackLib = dlopen("libjack.so.0", RTLD_LAZY);
  void* alsaLib = dlopen("libasound.so.2", RTLD_LAZY);
  const auto cycle = jackLib ? (const float* (*) (uint32_t, int)) dlsym(jackLib, "fake_jack_cycle") : nullptr;
  const auto connections = jackLib ? (int (*)()) dlsym(jackLib, "fake_jack_connections") : nullptr;
  const auto opened = alsaLib ? (const char* (*) ()) dlsym(alsaLib, "fake_alsa_opened") : nullptr;
  const auto refuse = alsaLib ? (void (*)(int)) dlsym(alsaLib, "fake_alsa_refuse") : nullptr;
  if (!cycle || !connections || !opened || !refuse) {
    std::printf("  the stand-ins were not the libraries that loaded\n");
    return 1;
  }

  {
    JackOutput jack;
    uint32_t next = 0;
    const bool ok = jack.open([&](float* out, uint32_t frames, uint32_t channels) {
      for (uint32_t i = 0; i < frames; ++i, ++next)
        for (uint32_t c = 0; c < channels; ++c) out[i * channels + c] = (float) (next + 1) * (c ? -1.0f : 1.0f);
    });
    check(ok && jack.run(), "a client opens and runs");
    check(connections() == 2, "and is connected to the sound card, not to the MIDI interface listed before it");
    uint32_t from = 0;
    bool whole = true;
    for (const uint32_t frames : {64u, 256u, 1024u, 3000u, 64u}) {
      const float* left = cycle(frames, 0);
      const float* right = cycle(frames, 1);
      for (uint32_t i = 0; i < frames; ++i)
        whole = whole && left[i] == (float) (from + i + 1) && right[i] == -(float) (from + i + 1);
      from += frames;
    }
    check(whole && next == from, "a cycle that grew while it was playing is filled to its end");
    jack.stop();
  }

  // The cards, as a machine with a graphics card, a board and an interface
  // describes them.
  {
    char folder[] = "/tmp/sonore_cards_XXXXXX";
    if (!mkdtemp(folder)) return 1;
    const std::string root = folder;
    alsadetail::cardsFolder() = root;
    check(AlsaOutput::listDevices().size() == 6, "a machine whose kernel lists no card has the names every machine has");
    const auto write = [&](const std::string& name, const char* text) {
      if (std::FILE* f = std::fopen((root + name).c_str(), "w")) {
        std::fputs(text, f);
        std::fclose(f);
      }
    };
    for (const char* card : {"/card0", "/card1", "/card2", "/card3"}) mkdir((root + card).c_str(), 0700);
    write("/card0/id", "NVidia\n");
    write("/card1/id", "PCH\n");
    write("/card2/id", "USB\n");
    write("/cards", " 0 [NVidia         ]: HDA-Intel - HDA NVidia\n"
                    "                      HDA NVidia at 0xf7080000 irq 17\n"
                    " 1 [PCH            ]: HDA-Intel - HDA Intel PCH\n"
                    "                      HDA Intel PCH at 0xf7210000 irq 31\n"
                    " 2 [USB            ]: USB-Audio - Scarlett 2i2 USB\n"
                    "                      Focusrite Scarlett 2i2 USB at usb-0000:00:14.0-3, high speed\n");
    write("/pcm", "00-03: HDMI 0 : HDMI 0 : playback 1\n"
                  "00-07: HDMI 1 : HDMI 1 : playback 1\n"
                  "01-00: ALC257 Analog : ALC257 Analog : playback 1 : capture 1\n"
                  "02-00: USB Audio : USB Audio : playback 1 : capture 1\n"
                  "03-00: Loopback PCM\n"
                  "nonsense\n");
    const std::vector<std::string> out = AlsaOutput::listDevices(), in = AlsaInput::listDevices();
    for (size_t i = 6; i < out.size(); ++i) std::printf("       out %d  %s\n", (int) i, out[i].c_str());
    for (size_t i = 6; i < in.size(); ++i) std::printf("       in  %d  %s\n", (int) i, in[i].c_str());
    check(out.size() == 10 && out[2] == "plughw:0,0" && out[6] == "HDA NVidia, HDMI 0 (plughw:CARD=NVidia,DEV=3)" &&
              out[7] == "HDA NVidia, HDMI 1 (plughw:CARD=NVidia,DEV=7)" &&
              out[8] == "HDA Intel PCH (plughw:CARD=PCH,DEV=0)" && out[9] == "Scarlett 2i2 USB (plughw:CARD=USB,DEV=0)",
          "every output of every card is listed by name, after the names every machine has");
    check(in.size() == 8 && in[7] == "Scarlett 2i2 USB (plughw:CARD=USB,DEV=0)", "and every input");
    AlsaOutput alsa;
    alsa.setDeviceIndex(9);
    check(alsa.open([](float*, uint32_t, uint32_t) {}) && std::string(opened()) == "plughw:CARD=USB,DEV=0" &&
              alsa.deviceName() == out[9],
          "the third card opens");
    alsa.stop();
    AlsaInput microphone;
    check(microphone.open(7, 48000.0) && std::string(opened()) == "plughw:CARD=USB,DEV=0" &&
              microphone.deviceName() == in[7],
          "and records");
    for (const char* name : {"/card0/id", "/card1/id", "/card2/id", "/cards", "/pcm", "/card0", "/card1", "/card2", "/card3", ""})
      std::remove((root + name).c_str());
  }

  // Which of listDevices() is asked for, and what ends up open.
  const auto open = [&](int index) {
    AlsaOutput alsa;
    alsa.setDeviceIndex(index);
    const bool ok = alsa.open([](float*, uint32_t, uint32_t) {});
    alsa.stop();
    return ok ? std::string(opened()) + " as " + alsa.deviceName() : std::string("nothing");
  };
  check(open(0) == "default as default", "the default device opens");
  check(open(2) == "plughw:0,0 as plughw:0,0", "a card that takes no floats is opened through what converts them");
  check(open(3) == "default as default", "a card that is not there falls back to the default");
  check(open(4) == "default as default", "and so does a device that opens and then refuses");
  // And to record from, in the same list.
  const auto record = [&](int index) {
    AlsaInput alsa;
    const bool ok = alsa.open(index, 44100.0);
    return ok ? std::string(opened()) + " as " + alsa.deviceName() : std::string("nothing");
  };
  check(record(0) == "default as default", "the default device records");
  check(record(2) == "plughw:0,0 as plughw:0,0", "a card that has no floats is recorded through what converts them");
  check(record(3) == "default as default", "one that is not there falls back to the default");
  check(record(4) == "default as default", "and so does one that opens and then refuses");
  {
    AlsaInput alsa;
    check(alsa.open(2, 48000.0) && alsa.run(), "a recording runs");
    float left[64] = {}, right[64] = {};
    for (int i = 0; i < 500 && left[63] == 0.0f; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      alsa.read(left, right, 64);
    }
    alsa.stop();
    check(left[63] == 0.25f && right[63] == -0.25f, "and what it hears arrives, each side on its own");
  }
  {
    AlsaInput alsa;
    alsa.open(0, 48000.0);
    alsa.run();
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // for many times that much
    std::vector<float> left(8192), right(8192);
    alsa.read(left.data(), right.data(), 8192);
    alsa.stop();
    check(left[8191] == 0.25f && alsa.starvedFrames() == 0,
          "an output with a block of 8192 gets all of it from the microphone");
  }
  refuse(1);
  check(open(4) == "nothing", "with nothing that works, it says so");
  check(record(4) == "nothing", "of recording as well");

  testMidiIn(alsaLib);
  testMidiOut(alsaLib);

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
