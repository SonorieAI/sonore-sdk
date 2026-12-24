// SPDX-License-Identifier: Apache-2.0
// MIDI in and out through a Mac's own MIDI system, with no keyboard.
//
// CoreMIDI lets a program be a device: this one makes two sources and a
// destination, which are as real to everything else on the machine as a
// keyboard is, and plays through them. What arrives has been through the MIDI
// server, on its thread and cut into its packets.
#include <cstdio>

#if !defined(__APPLE__)
int main() {
  std::printf("── CoreMIDI ──\n  ---- SKIPPED: not a Mac ----\n");
  return 0;
}
#else

#include <sonore/midi_input.h>
#include <sonore/midi_output.h>

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <unistd.h>

#include <functional>
#include <mutex>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

static bool wait(const std::function<bool()>& done) {
  for (int i = 0; i < 200; ++i) {
    if (done()) return true;
    usleep(10000);
  }
  return done();
}

/** Each of these as a packet, all in one delivery. */
static void play(MIDIEndpointRef source, const std::vector<Bytes>& packets) {
  std::vector<uint8_t> storage(8192);
  auto* list = (MIDIPacketList*) storage.data();
  MIDIPacket* at = MIDIPacketListInit(list);
  for (const Bytes& p : packets)
    if (at) at = MIDIPacketListAdd(list, storage.size(), at, 0, p.size(), p.data());
  MIDIReceived(source, list);
}

/** Everything that has come in, as bytes. */
struct Heard {
  sonore::midiin::MessageQueue queue;
  std::vector<Bytes> messages, sysex;
  void drain() {
    static sonore::MidiBuffer buffer;
    buffer.clear();
    queue.drain(buffer);
    for (const auto e : buffer)
      messages.push_back({(uint8_t) e.message.getRawStatus(), (uint8_t) e.message.getRawData1(),
                          (uint8_t) e.message.getRawData2()});
    for (const auto* e = buffer.sysexBegin(); e != buffer.sysexEnd(); ++e)
      sysex.push_back(Bytes(buffer.sysexData(*e), buffer.sysexData(*e) + e->length));
  }
  bool gets(size_t wantMessages, size_t wantSysex) {
    return wait([&] {
      drain();
      return messages.size() >= wantMessages && sysex.size() >= wantSysex;
    });
  }
  void forget() {
    usleep(50000);
    drain();
    messages.clear();
    sysex.clear();
  }
};

static std::mutex g_lock;
static Bytes g_sent;
static void received(const MIDIPacketList* list, void*, void*) {
  const std::lock_guard<std::mutex> hold(g_lock);
  const MIDIPacket* p = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; ++i) {
    g_sent.insert(g_sent.end(), p->data, p->data + p->length);
    p = MIDIPacketNext(p);
  }
}
static Bytes sent() {
  const std::lock_guard<std::mutex> hold(g_lock);
  return g_sent;
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── CoreMIDI ──\n");
  MIDIClientRef client = 0;
  MIDIEndpointRef keyboard = 0, other = 0, synth = 0;
  // A name in Japanese, of 180 bytes.
  std::string longName;
  for (int i = 0; i < 60; ++i) longName += "\xe9\x9f\xb3";
  CFStringRef longText = CFStringCreateWithCString(nullptr, longName.c_str(), kCFStringEncodingUTF8);
  if (MIDIClientCreate(CFSTR("Sonore test"), nullptr, nullptr, &client) != noErr ||
      MIDISourceCreate(client, CFSTR("Sonore test keyboard"), &keyboard) != noErr ||
      MIDISourceCreate(client, CFSTR("Sonore test pads"), &other) != noErr ||
      MIDIDestinationCreate(client, longText, received, nullptr, &synth) != noErr) {
    std::printf("  ---- SKIPPED: no MIDI server here ----\n");
    return 0;
  }

  const std::vector<std::string> ins = sonore::midiin::Device::listDevices();
  int at = -1;
  for (size_t i = 0; i < ins.size(); ++i)
    if (ins[i] == "Sonore test keyboard") at = (int) i;
  check(at >= 0, "a source is listed by its name");
  const std::vector<std::string> outs = sonore::midiout::Device::enumerate();
  int to = -1;
  for (size_t i = 0; i < outs.size(); ++i)
    if (outs[i] == longName) to = (int) i;
  check(to >= 0, "and a destination, however long that is");
  if (to < 0) to = (int) outs.size() - 1;

  Heard heard;
  {
    sonore::midiin::Device in;
    check(in.open(&heard.queue, at) && in.deviceName() == "Sonore test keyboard", "it opens");
    play(keyboard, {{0x90, 60, 100}, {0x80, 60, 0, 0xB0, 1, 64, 0xC0, 5}});
    check(heard.gets(4, 0) && heard.messages[0] == Bytes{0x90, 60, 100} &&
              heard.messages[1] == Bytes{0x80, 60, 0} && heard.messages[2] == Bytes{0xB0, 1, 64} &&
              heard.messages[3][0] == 0xC0 && heard.messages[3][1] == 5,
          "notes arrive, and several in a packet are several");
    heard.forget();
    play(other, {{0x90, 40, 100}});
    play(keyboard, {{0x90, 61, 100}});
    check(heard.gets(1, 0) && heard.messages.size() == 1 && heard.messages[0][1] == 61,
          "from the one that was chosen and no other");
    heard.forget();

    Bytes dump{0xF0, 0x7D};
    for (int i = 0; i < 300; ++i) dump.push_back((uint8_t) (i & 0x7f));
    dump.push_back(0xF7);
    // Each on its own. In one delivery the system ends the dump at the clock and
    // starts nothing with what is left, before anybody here has seen it.
    play(keyboard, {Bytes(dump.begin(), dump.begin() + 100)});
    play(keyboard, {{0xF8}});
    play(keyboard, {Bytes(dump.begin() + 100, dump.end())});
    play(keyboard, {{0x90, 62, 100}});
    check(heard.gets(2, 1) && heard.sysex[0] == dump, "a dump in pieces is whole again");
    check(heard.messages.size() == 2 && heard.messages[0][0] == 0xF8 && heard.messages[1][1] == 62,
          "with the clock out of the middle of it, and the note after it");
    heard.forget();
    play(keyboard, {{0xF7}, {0x90, 63, 100}});
    check(heard.gets(1, 0) && heard.messages.size() == 1 && heard.messages[0][1] == 63,
          "the end of a dump nobody heard begin is nothing");
    heard.forget();
  }
  play(keyboard, {{0x90, 64, 100}});
  usleep(100000);
  heard.drain();
  check(heard.messages.empty(), "closed, it hears nothing");
  {
    sonore::midiin::Device in;
    check(in.open(&heard.queue), "with none chosen it listens to them all");
    const Bytes dump{0xF0, 0x7D, 1, 2, 3, 4, 0xF7};
    play(keyboard, {Bytes(dump.begin(), dump.begin() + 3)});
    play(other, {{0x90, 65, 100}});
    play(keyboard, {Bytes(dump.begin() + 3, dump.end())});
    check(heard.gets(1, 1) && heard.sysex[0] == dump && heard.messages[0][1] == 65,
          "and a note on one does not cut off a dump from another");
  }

  {
    sonore::midiout::Device out;
    check(out.open(to), "the output opens");
    out.send(sonore::MidiMessage::noteOn(0, 60, 100), 0.0);
    check(wait([] { return sent().size() >= 3; }) && sent() == Bytes{0x90, 60, 100},
          "and a note goes out of it");
    { const std::lock_guard<std::mutex> hold(g_lock); g_sent.clear(); }
    Bytes dump{0xF0, 0x7D};
    for (int i = 0; i < 400; ++i) dump.push_back((uint8_t) (i & 0x7f));
    dump.push_back(0xF7);
    check(out.sendSysex(dump.data(), dump.size(), 0.0) &&
              wait([&] { return sent().size() >= dump.size(); }) && sent() == dump,
          "a dump longer than a packet says it is goes out whole");
    check(!out.sendSysex(dump.data(), dump.size() - 1, 0.0) && out.droppedEvents() == 0,
          "and one without its end does not");
    { const std::lock_guard<std::mutex> hold(g_lock); g_sent.clear(); }
    out.send(sonore::MidiMessage::noteOn(0, 72, 100), 0.0);
  }
  // Whatever was held is let go of, and the port is not gone before it is.
  check(wait([] {
          const Bytes all = sent();
          for (size_t i = 0; i + 2 < all.size(); ++i)
            if (all[i] == 0xB0 && all[i + 1] == 123) return true;
          return false;
        }),
        "closing it silences what was playing");
  MIDIClientDispose(client);
  CFRelease(longText);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE COREMIDI TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
#endif
