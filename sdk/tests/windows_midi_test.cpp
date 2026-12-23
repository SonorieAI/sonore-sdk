// SPDX-License-Identifier: Apache-2.0
// The Windows MIDI ports, and what the standalone does when one is pulled out.
// And what an ASIO driver is called.
//
// Against the winmm.dll beside this program, which is fake_winmm.cpp: a real
// keyboard cannot be unplugged by a test. No sound device is opened.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <memory>

#include "fake_winmm.h"

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) { ctx.main.clear(); }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.windowsmidi", "Keys", "Sonorie", "1.0.0", "Is played.",
    "https://sonorie.com", true, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr,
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

static FakeWinmm* g_fake = nullptr;
static void (*g_short)(uint32_t) = nullptr;
static void (*g_long)(int, const uint8_t*, size_t) = nullptr;
static int (*g_lent)() = nullptr;

static void plugIn(std::vector<const wchar_t*> names) {
  g_fake->numInputs = (int) names.size();
  for (size_t i = 0; i < names.size(); ++i) g_fake->inputs[i] = names[i];
}

static int sysexIn(sonore::midiin::MessageQueue& queue) {
  sonore::MidiBuffer block;
  queue.drain(block);
  return block.getNumSysex();
}

static void ports() {
  std::printf("-- the ports --\n");
  static sonore::midiin::MessageQueue queue;
  sonore::midiin::Device in;
  plugIn({});
  check(!in.open(&queue) && !in.error().empty(), "with nothing plugged in there is a reason");
  plugIn({L"Clavier \u00e9tude", L"\u9375\u76e4"});
  check(in.open(&queue, 1) && in.deviceName() == "\xe9\x8d\xb5\xe7\x9b\xa4" &&
            g_fake->openedInput == 1,
        "the one that is chosen opens, with its name as it is written");

  g_short(0x00643C90);
  sonore::MidiBuffer block;
  queue.drain(block);
  int notes = 0;
  for (const auto m : block)
    notes += m.getMessage().isNoteOn() && m.getMessage().getNoteNumber() == 60;
  check(notes == 1, "a key that is pressed is a note");

  const uint8_t whole[] = {0xF0, 0x7E, 0x01, 0xF7};
  for (int i = 0; i < 4; ++i) g_long(0, whole, sizeof(whole));
  check(sysexIn(queue) == 4 && g_lent() == 2, "every buffer goes back to the driver");
  g_long(0, whole, 2);
  g_long(0, whole + 2, 2);
  check(sysexIn(queue) == 1, "a message in two buffers is one message");
  for (int i = 0; i < 5; ++i) g_long(1, whole, 2);
  check(g_lent() == 2, "and so does one with a message in it that broke off");
  g_long(0, whole, sizeof(whole));
  check(sysexIn(queue) == 1, "so the next one arrives, and is itself");
  in.close();
  check(!g_fake->inputOpen, "closed, the port is free");

  sonore::midiout::Device out;
  check(out.open(0), "an output opens");
  out.send(sonore::MidiMessage::noteOn(2, 60, 100), 0.0);
  check(g_fake->lastShort == 0x00643C92, "a note goes out as it is");
  out.close();
  check(g_fake->outputResets == 1, "and what was sounding is let go of");
}

/** Whether a block has everything let go in it. */
static bool lettingGo(sonore::standalone::App& app) {
  float left[64], right[64];
  sonore::standalone::processBlock(app, left, right, 64);
  int channels = 0;
  for (const auto m : app.instance.midi)
    channels += m.getMessage().isController() && m.getMessage().getControllerNumber() == 123;
  return channels == 16;
}

static void unplugged() {
  using namespace sonore::standalone;
  std::printf("-- a keyboard that comes and goes --\n");
  std::unique_ptr<App> app(new App);
  prepare(*app, 48000.0, 64);
  plugIn({L"Pads", L"Keys"});
  check(openMidi(*app, 1) && app->midiListed == "Keys", "the keyboard is playing");
  check(!followMidi(*app) && app->midiOpen, "and stays as it is while it is there");
  g_short(0x00643C90);
  plugIn({L"Pads"});
  check(followMidi(*app) && !app->midiOpen, "pulled out, it is noticed");
  check(lettingGo(*app), "and the note it was holding ends");
  check(!followMidi(*app) && !app->midiOpen, "the other one is not taken for it");
  plugIn({L"Keys", L"Pads"});
  check(followMidi(*app) && app->midiOpen && g_fake->openedInput == 0 &&
            app->midiListed == "Keys",
        "plugged in again it plays again, wherever it is in the list");
  stopMidi(*app);

  plugIn({});
  startMidi(*app);
  check(!app->midiOpen && !followMidi(*app), "started with none, it waits");
  plugIn({L"New"});
  check(followMidi(*app) && app->midiOpen, "and plays the first that is plugged in");
  stopMidi(*app);
  check(!followMidi(*app) && !app->midiOpen, "and one that is turned off stays off");

  plugIn({L"Twin", L"Twin"});
  check(openMidi(*app, 0) && !followMidi(*app), "two of one make");
  plugIn({L"Twin"});
  check(followMidi(*app) && !app->midiOpen && lettingGo(*app),
        "one of them pulled out is one of them gone");
  check(followMidi(*app) && app->midiOpen, "and the one that is left, by the same name, plays");
  plugIn({L"First", L"Twin"});
  check(followMidi(*app) && app->midiOpen && app->midiIndex == 1 && !lettingGo(*app),
        "another plugged in before it moves it down the list and stops nothing");
  stopMidi(*app);
}

/** The registry is where the drivers are listed, and this process is shown one
 *  of its own, in a file: nothing is written into the machine's. */
static void driverNames() {
  std::printf("-- what a driver is called --\n");
  wchar_t folder[MAX_PATH], file[MAX_PATH];
  GetTempPathW(MAX_PATH, folder);
  GetTempFileNameW(folder, L"snr", 0, file);
  DeleteFileW(file); // a hive is made, and not found empty
  HKEY own = nullptr, drivers = nullptr, one = nullptr;
  const bool ready = RegLoadAppKeyW(file, &own, KEY_ALL_ACCESS, 0, 0) == ERROR_SUCCESS &&
                     RegCreateKeyExW(own, L"SOFTWARE\\ASIO", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                                     &drivers, nullptr) == ERROR_SUCCESS &&
                     RegCreateKeyExW(drivers, L"\u97f3 Caf\u00e9", 0, nullptr, 0, KEY_ALL_ACCESS,
                                     nullptr, &one, nullptr) == ERROR_SUCCESS &&
                     RegSetValueExA(one, "CLSID", 0, REG_SZ, (const BYTE*) "{0}", 4) == ERROR_SUCCESS &&
                     RegOverridePredefKey(HKEY_LOCAL_MACHINE, own) == ERROR_SUCCESS;
  check(ready, "there is a driver to be listed");
  if (ready) {
    const auto list = sonore::asio::listDrivers();
    RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    check(list.size() == 1 && list[0].name == "\xe9\x9f\xb3 Caf\xc3\xa9" && list[0].clsid == "{0}",
          "and its name is the one it has");
  }
  if (one) RegCloseKey(one);
  if (drivers) RegCloseKey(drivers);
  if (own) RegCloseKey(own);
  for (const wchar_t* tail : {L"", L".LOG1", L".LOG2"}) DeleteFileW((std::wstring(file) + tail).c_str());
}

int main() {
  // Before anything that asks for it, and by the path: it has to be ours.
  HMODULE lib = LoadLibraryA("winmm.dll");
  auto fake = lib ? (FakeWinmm * (*) ()) GetProcAddress(lib, "fakeWinmm") : nullptr;
  if (!fake) {
    std::printf("the stand-in for winmm.dll is not beside this program\n");
    return 1;
  }
  g_fake = fake();
  g_short = (void (*)(uint32_t)) GetProcAddress(lib, "fakeShort");
  g_long = (void (*)(int, const uint8_t*, size_t)) GetProcAddress(lib, "fakeLong");
  g_lent = (int (*)()) GetProcAddress(lib, "fakeLent");
  ports();
  unplugged();
  driverNames();
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
