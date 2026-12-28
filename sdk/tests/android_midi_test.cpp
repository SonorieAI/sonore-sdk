// SPDX-License-Identifier: Apache-2.0
// Android's MIDI input, with stand-ins for Java and for libamidi: a keyboard
// pulled out with a key down, and an input closed while its reader is reading.
//
// Linux only. Everything the header includes comes first, as the Linux it is;
// then this says Android, and midi_input.h is the backend a phone runs.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <sys/types.h>

#include <sonore/audio.h>
#include <sonore/core_midi_packets.h>
#include <sonore/path_io.h>
#include <sonore/sysex.h>

// ── libamidi ─────────────────────────────────────────────────────────────────
// Its handles are never followed, so any address does.
static int g_thing = 0;
static std::atomic<bool> g_note{false}, g_slow{false}, g_reading{false};

static int32_t deviceFromJava(void*, void*, void** device) {
  *device = &g_thing;
  return 0;
}
static int32_t deviceRelease(const void*) { return 0; }
static ssize_t numOutputPorts(const void*) { return 1; }
static int32_t outputPortOpen(const void*, int32_t, void** port) {
  *port = &g_thing;
  return 0;
}
static void outputPortClose(const void*) {}
static ssize_t receive(const void*, int32_t* opcode, uint8_t* bytes, size_t, size_t* got, int64_t* when) {
  if (!g_note.exchange(false)) return 0;
  if (g_slow) {
    g_reading = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }
  const uint8_t on[3] = {0x90, 60, 100};
  std::memcpy(bytes, on, 3);
  *opcode = 1;
  *got = 3;
  *when = 0;
  return 1;
}
static void* fakeOpen(const char*, int) { return &g_thing; }
static void* fakeSymbol(void*, const char* name) {
  const std::string n = name;
  if (n == "AMidiDevice_fromJava") return (void*) &deviceFromJava;
  if (n == "AMidiDevice_release") return (void*) &deviceRelease;
  if (n == "AMidiDevice_getNumOutputPorts") return (void*) &numOutputPorts;
  if (n == "AMidiOutputPort_open") return (void*) &outputPortOpen;
  if (n == "AMidiOutputPort_receive") return (void*) &receive;
  if (n == "AMidiOutputPort_close") return (void*) &outputPortClose;
  return nullptr;
}

#define __ANDROID__ 1
#define dlopen fakeOpen
#define dlsym fakeSymbol
#include <sonore/midi_input.h>
#undef dlopen
#undef dlsym

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

/** Everything that has come, as "status.d1.d2 " each. */
static std::string all(sonore::midiin::MessageQueue& queue) {
  sonore::MidiBuffer block;
  queue.drain(block);
  std::string got;
  char text[24];
  for (const auto m : block) {
    std::snprintf(text, sizeof(text), "%02x.%d.%d ", (unsigned) m.getMessage().getRawStatus() & 0xff,
                  (int) m.getMessage().getRawData1(), (int) m.getMessage().getRawData2());
    got += text;
  }
  return got;
}
/** The same, once there is anything. */
static std::string arrives(sonore::midiin::MessageQueue& queue) {
  std::string got;
  for (int i = 0; i < 1000 && got.empty(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    got = all(queue);
  }
  return got;
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("-- android midi --\n");
  using namespace sonore;
  JNIEnv java;
  JavaVM vm;
  vm.env = &java;
  ANativeActivity activity;
  activity.vm = &vm;
  activity.env = &java;
  activity.clazz = JNIEnv::some();
  android::currentActivity() = &activity;

  midiin::MessageQueue first, second;
  midiin::Device one, two;
  check(one.open(&first) && java.natives.size() == 2, "the input opens, and Java has what it calls");
  if (java.natives.size() != 2) return 1;
  const auto opened = (void (*)(JNIEnv*, jclass, jobject, jstring, jint)) java.natives[0].fnPtr;
  const auto removed = (void (*)(JNIEnv*, jclass, jint)) java.natives[1].fnPtr;
  const auto plug = [&](int id) { opened(&java, nullptr, JNIEnv::some(), java.NewStringUTF("Keys"), id); };

  // Pulled out with a key down and the pedal, for all anybody knows.
  plug(7);
  g_note = true;
  check(arrives(first) == "90.60.100 ", "a keyboard plugged in plays");
  removed(&java, nullptr, 9);
  check(all(first).empty(), "another one pulled out changes nothing");
  removed(&java, nullptr, 7);
  std::string released;
  for (int channel = 0; channel < 16; ++channel) {
    char text[32];
    std::snprintf(text, sizeof(text), "%02x.64.0 %02x.123.0 ", 0xB0 | channel, 0xB0 | channel);
    released += text;
  }
  check(all(first) == released, "pulled out with a key down, what it held is let go of");

  // Closed while the reader is in the middle of reading: what close() says is
  // that nothing reaches the queue afterwards, and its owner frees it.
  plug(8);
  g_slow = true;
  g_note = true;
  while (!g_reading) std::this_thread::yield();
  one.close();
  all(first);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  check(all(first).empty(), "closed while a note is being read, nothing reaches the queue afterwards");
  g_slow = false;

  // One input opened after another, and the first one closed.
  check(one.open(&first) && two.open(&second), "a second input opens");
  one.close();
  g_note = true;
  check(arrives(second) == "90.60.100 " && all(first).empty(), "and still plays when the first one closes");
  two.close();

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  // Without the statics' destructors: the reader runs for as long as the
  // process does, as it does on a phone.
  std::fflush(stdout);
  std::_Exit(g_failures ? 1 : 0);
}
