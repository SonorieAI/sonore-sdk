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

#include <sys/stat.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static void testMidiIn(void* alsa) {
  const auto feed = (void (*)(const uint8_t*, int)) dlsym(alsa, "fake_midi_feed");
  check(feed != nullptr, "there is a MIDI port to stand in");
  if (!feed) return;
  static sonore::midiin::MessageQueue queue;
  sonore::midiin::Device in;
  check(in.open(&queue), "a MIDI input opens");
  // Two quarter frames, a song select, a tune request, a program change, and a
  // note with a second on its running status -- which a system message ends.
  const uint8_t wire[] = {0xF1, 0x04, 0xF1, 0x15, 0xF3, 0x07, 0xF6, 0xC0, 0x05,
                          0x90, 60,   100,  64,   100,  0xF3, 0x01, 0x22, 0xF0, 0x7E, 0xF7, 0x33, 0x80, 60, 0};
  feed(wire, sizeof(wire));
  std::string got;
  for (int i = 0; i < 400 && got.find("80") == std::string::npos; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    sonore::MidiBuffer block;
    queue.drain(block);
    for (const auto m : block) {
      char text[16];
      std::snprintf(text, sizeof(text), "%02x.%d.%d ", (unsigned) m.getMessage().getRawStatus() & 0xff,
                    (int) m.getMessage().getRawData1(), (int) m.getMessage().getRawData2());
      got += text;
    }
  }
  in.close();
  std::printf("     %s\n", got.c_str());
  check(got == "f1.4.0 f1.21.0 f3.7.0 f6.0.0 c0.5.0 90.60.100 90.64.100 f3.1.0 80.60.0 ",
        "every message is the length it is, time code among them");
}

static void testMidiOut(void* alsa) {
  const auto written = (int (*)(const uint8_t**)) dlsym(alsa, "fake_midi_written");
  const auto open = (int (*)()) dlsym(alsa, "fake_midi_open");
  if (!written || !open) return;
  sonore::midiout::Device out;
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
