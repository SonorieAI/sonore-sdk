// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a real Audio Unit, made by the system, and used as hosts do:
// rendered on one thread, played on another, and changed on a third.
//
// au_host_test does the same on Linux against a shim, where ThreadSanitizer
// reads all of it. This is the one with Apple's framework in between. Built
// with -fsanitize=thread, and a plugin built so too, it finds the same.
//
//   mac_threads_test <folder of plugins>
#include <AudioToolbox/AudioToolbox.h>
#include <dlfcn.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static std::atomic<int> g_watched{0}, g_mismatched{0};
template <int Which>
static int g_tag = Which;

template <int Which>
static OSStatus tone(void* user, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                     UInt32 frames, AudioBufferList* list) {
  if (user != &g_tag<Which>) ++g_mismatched;
  for (UInt32 c = 0; c < list->mNumberBuffers; ++c)
    for (UInt32 i = 0; i < frames; ++i)
      ((float*) list->mBuffers[c].mData)[i] = 0.2f * std::sin((float) i * 0.1f);
  return noErr;
}
template <int Which>
static OSStatus watcher(void* user, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                        UInt32, AudioBufferList*) {
  if (user != &g_tag<Which>) ++g_mismatched;
  ++g_watched;
  return noErr;
}

static void testUnit(const std::string& folder, const std::string& name, OSType type,
                     OSType subtype) {
  std::printf("\n-- %s --\n", name.c_str());
  const bool synth = type == kAudioUnitType_MusicDevice;
  const std::string binary = folder + "/" + name + ".component/Contents/MacOS/" + name;
  void* lib = dlopen(binary.c_str(), RTLD_NOW | RTLD_LOCAL);
  auto factory = lib ? (AudioComponentFactoryFunction) dlsym(lib, "SonoreAUFactory") : nullptr;
  check(factory != nullptr, "it loads");
  if (!factory) return;
  AudioComponentDescription desc{type, subtype, 'SnTs', 0, 0};
  AudioComponent component = AudioComponentRegister(&desc, CFSTR("Sonore: threads"), 1, factory);
  AudioUnit unit = nullptr;
  const bool made = component && AudioComponentInstanceNew(component, &unit) == noErr && unit &&
                    AudioUnitInitialize(unit) == noErr;
  check(made, "the system makes one, and it initialises");
  if (!made) return;

  constexpr UInt32 kFrames = 256;
  std::atomic<bool> stop{false};
  std::atomic<int> blocks{0}, errors{0}, broken{0};
  std::atomic<float> peak{0.0f};
  std::thread audio([&] {
    float left[kFrames], right[kFrames];
    struct {
      AudioBufferList list;
      AudioBuffer second;
    } io;
    double at = 0.0;
    while (!stop) {
      io.list.mNumberBuffers = 2;
      io.list.mBuffers[0] = {1, (UInt32) sizeof(left), left};
      (&io.list.mBuffers[0])[1] = {1, (UInt32) sizeof(right), right};
      AudioTimeStamp when{};
      when.mSampleTime = at;
      when.mFlags = kAudioTimeStampSampleTimeValid;
      at += kFrames;
      AudioUnitRenderActionFlags flags = 0;
      if (AudioUnitRender(unit, &flags, &when, 0, kFrames, &io.list) != noErr) ++errors;
      float loudest = 0.0f;
      for (float v : left) {
        if (!std::isfinite(v)) ++broken;
        loudest = std::fmax(loudest, std::fabs(v));
      }
      peak = loudest;
      ++blocks;
    }
  });
  const auto wait = [&](int n) {
    for (const int until = blocks + n; blocks < until;) std::this_thread::yield();
  };

  std::thread keys([&] {
    for (int i = 0; synth && i < 10000; ++i) {
      MusicDeviceMIDIEvent(unit, 0x90, (UInt32) (i % 128), 100, 0);
      MusicDeviceMIDIEvent(unit, 0x80, (UInt32) (i % 128), 0, 0);
      if (i % 50 == 49) wait(2);
    }
  });
  const auto change = [&](int i) {
    AURenderCallbackStruct input{i % 2 ? tone<1> : tone<2>, i % 2 ? &g_tag<1> : &g_tag<2>};
    if (!synth)
      AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0,
                           &input, sizeof(input));
    AudioUnitAddRenderNotify(unit, watcher<1>, &g_tag<1>);
    AudioUnitAddRenderNotify(unit, watcher<2>, &g_tag<2>);
    AudioUnitSetParameter(unit, 0, kAudioUnitScope_Global, 0, i % 2 ? 1.0f : 0.0f, 0);
    Float64 latency = 0.0;
    UInt32 size = sizeof(latency);
    AudioUnitGetProperty(unit, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &latency, &size);
    AudioUnitRemoveRenderNotify(unit, watcher<1>, &g_tag<1>);
    if (i % 10 == 0) wait(1);
    AudioUnitRemoveRenderNotify(unit, watcher<2>, &g_tag<2>);
    CFPropertyListRef state = nullptr;
    size = sizeof(state);
    if (i % 20 == 0 && AudioUnitGetProperty(unit, kAudioUnitProperty_ClassInfo,
                                            kAudioUnitScope_Global, 0, &state, &size) == noErr) {
      AudioUnitSetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &state,
                           sizeof(state));
      CFRelease(state);
    }
  };
  for (int i = 0; i < 2000; ++i) change(i);
  keys.join();
  wait(1000); // five seconds of the song: past any release
  if (synth) check(peak < 1.0e-4f, "ten thousand notes from another thread, and none still sounding");
  else check(peak > 0.01f, "it is heard through every change of its input");
  check(g_mismatched == 0 && g_watched > 0, "whoever is called is called with its own data");

  int refused = 0;
  for (int i = 0; i < 300; ++i) {
    if (AudioUnitReset(unit, kAudioUnitScope_Global, 0) != noErr) ++refused;
    if (i % 4 == 0) wait(1);
  }
  check(refused == 0, "a reset gets its turn between two blocks, though there is no gap");
  check(errors == 0 && broken == 0, "and nothing that was rendered is broken");
  stop = true;
  audio.join();
  AudioUnitUninitialize(unit);
  AudioComponentInstanceDispose(unit);
}

int main(int argc, char** argv) {
  std::printf("── an Audio Unit on three threads ──\n");
  if (argc < 2) return 2;
  testUnit(argv[1], "SonoreSynthAU", kAudioUnitType_MusicDevice, 'Tst3');
  testUnit(argv[1], "SonoreSaturatorAU", kAudioUnitType_Effect, 'Tst4');
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
