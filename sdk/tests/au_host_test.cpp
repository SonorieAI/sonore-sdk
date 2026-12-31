// SPDX-License-Identifier: Apache-2.0
// An Audio Unit as its host drives it, through Apple's own calls: the unit is
// registered in this process and opened by the AudioComponent API. What it is
// fed, what it plays and when, notes by their pitch, the host's song, what its
// parameters and buses are called, and a session saved and opened. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>
#include <sonore/transport.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

static int g_misplaced = 0;
/** Notes heard, from whichever thread they came. */
static std::atomic<int> g_pressed{0}, g_released{0};

struct SonoreDsp {
  alignas(64) float lanes[16] = {};
  SonoreDsp() {
    if ((uintptr_t) lanes % 64 != 0) ++g_misplaced;
  }
  sonore::ProcessSpec spec;
  sonore::TransportInfo song;
  float gainAtPrepare = -1.0f;
  int prepares = 0, note = -1, noteAt = -1, channel = -1, ended = -1;
  float velocity = 0.0f, tuned = 0.0f;
  bool offline = false, keyed = false;
  sonore::TrackInfo track;
  int late = 0, rings = 0, blocks = 0;
  bool loaded = false;

  float reading = 0.0f;
  float readout(int) const { return reading; }
  int latencySamples() const { return late; }
  int tailSamples() const { return rings; }
  bool consumeStateDirty() { return std::exchange(loaded, false); }
  std::vector<float> room; // as a delay line is: made again by every prepare()
  void prepare(const sonore::ProcessSpec& s) {
    spec = s;
    gainAtPrepare = s.params ? s.params[0] : -1.0f;
    ++prepares;
    room = std::vector<float>(4096 + (size_t) (prepares % 7) * 512, 0.0f);
  }
  void setTransport(const sonore::TransportInfo& t) { song = t; }
  void setTrackInfo(const sonore::TrackInfo& t) { track = t; }
  /** Never called: this is how a DSP that takes the context says it reads a key. */
  void process(sonore::AudioBlock<float>&, sonore::AudioBlock<float>&, const float*) {}
  /** Main out is main in times the gain. The other output is the key. */
  void process(sonore::ProcessContext& ctx, const float* p) {
    ++blocks;
    for (float& v : room) v += 1.0f;
    offline = ctx.offline;
    keyed = ctx.sidechainActive;
    for (const auto m : ctx.midi)
      if (m.getMessage().isNoteOn()) {
        ++g_pressed;
        note = m.getMessage().getNoteNumber();
        noteAt = m.samplePosition;
        channel = m.getMessage().getChannel() - 1;
        velocity = m.getMessage().getFloatVelocity();
        tuned = 0.0f;
      } else if (m.getMessage().isNoteOff()) {
        ++g_released;
        ended = m.getMessage().getNoteNumber() + 1000 * (m.getMessage().getChannel() - 1);
      }
    for (const auto& e : *ctx.expression)
      if (e.expression == sonore::kExprTuning && e.key == note && e.channel == channel) tuned = e.value;
    for (size_t c = 0; c < ctx.main.getNumChannels(); ++c)
      for (size_t i = 0; i < ctx.getNumSamples(); ++i) {
        ctx.auxOut(0).getChannelPointer(c)[i] = ctx.sidechain.getChannelPointer(c)[i];
        ctx.main.getChannelPointer(c)[i] *= p[0];
      }
  }
};

#define SONORE_NUM_PARAMS 6
static const char* const kShapes[] = {"Lowpass", "Bandpass", "Highpass"};
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "", 0.0f, 4.0f, 1.0f, 0},
    {"shape", "Shape", "", 0.0f, 2.0f, 0.0f, 3, nullptr, kShapes, 3},
    {"on", "On", "", 0.0f, 1.0f, 1.0f, 2},
    {"poles", "P\xF4les", "", 2.0f, 8.0f, 4.0f, 4},
    {"cutoff", "Cutoff", "Hz", 20.0f, 20000.0f, 1000.0f, 0},
    {"level", "Level", "dB", 0.0f, 60.0f, 3.0f, 0, nullptr, nullptr, 0, false, false, true},
};
static const sonore::AuxBusInfo kAuxOutputs[] = {{"Key", 2}};
static const float kSoft[SONORE_NUM_PARAMS] = {0.5f, 1.0f, 1.0f, 4.0f, 300.0f};
static const float kHard[SONORE_NUM_PARAMS] = {4.0f, 2.0f, 1.0f, 8.0f, 9000.0f};
static const sonore::Preset kPresets[] = {{"Soft", kSoft, SONORE_NUM_PARAMS},
                                          {"Hard", kHard, SONORE_NUM_PARAMS}};

static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.auhost";
  d.name = "AU Host";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.auxOutputs = kAuxOutputs;
  d.numAuxOutputs = 1;
  d.producesMidi = true; // an effect that takes the context is given notes if it makes them
  d.supportsMpe = true;
  d.presets = kPresets;
  d.numPresets = 2;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/au_wrapper.h>

static AudioComponentDescription component() {
  AudioComponentDescription d{};
  d.componentType = kAudioUnitType_MusicEffect;
  d.componentSubType = 'AuHo';
  d.componentManufacturer = 'SnrT';
  return d;
}

/** The text in a string the caller owns, and lets go of here. */
static std::string said(CFStringRef s) {
  if (!s) return "(nothing)";
  char text[256] = {};
  CFStringGetCString(s, text, sizeof(text), kCFStringEncodingUTF8);
  CFRelease(s);
  return text;
}

// ── The host ────────────────────────────────────────────────────────────────
static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

constexpr UInt32 kGlobal = kAudioUnitScope_Global, kIn = kAudioUnitScope_Input,
                 kOut = kAudioUnitScope_Output;

struct Host {
  AudioUnit unit = nullptr;

  Host() {
    static const AudioComponentDescription desc = component();
    static const AudioComponent made = AudioComponentRegister(
        &desc, CFSTR("Sonorie: AU Host"), 0x10000, (AudioComponentFactoryFunction) SonoreAUFactory);
    if (!made || AudioComponentInstanceNew(made, &unit) != noErr) std::printf("       (no unit)\n");
  }
  ~Host() { AudioComponentInstanceDispose(unit); }

  OSStatus initialize() { return AudioUnitInitialize(unit); }
  OSStatus uninitialize() { return AudioUnitUninitialize(unit); }
  OSStatus reset() { return AudioUnitReset(unit, kGlobal, 0); }

  template <typename T>
  OSStatus set(AudioUnitPropertyID id, const T& value, UInt32 scope = kGlobal, UInt32 el = 0,
               UInt32 size = sizeof(T)) {
    return AudioUnitSetProperty(unit, id, scope, el, &value, size);
  }
  template <typename T>
  T get(AudioUnitPropertyID id, UInt32 scope = kGlobal, UInt32 el = 0) {
    T value{};
    UInt32 size = sizeof(T);
    if (AudioUnitGetProperty(unit, id, scope, el, &value, &size) != noErr)
      std::printf("       (property %u was refused)\n", (unsigned) id);
    return value;
  }
  OSStatus format(UInt32 scope, UInt32 el, double rate, UInt32 channels) {
    AudioStreamBasicDescription f;
    sonore::au::fillStreamFormat(&f, rate, channels);
    return set(kAudioUnitProperty_StreamFormat, f, scope, el);
  }
  OSStatus input(UInt32 el, AURenderCallback proc) {
    return set(kAudioUnitProperty_SetRenderCallback, AURenderCallbackStruct{proc, nullptr}, kIn, el);
  }
  OSStatus gain(float v) { return AudioUnitSetParameter(unit, 0, kGlobal, 0, v, 0); }
  float gain() {
    AudioUnitParameterValue v = -1.0f;
    AudioUnitGetParameter(unit, 0, kGlobal, 0, &v);
    return v;
  }
  OSStatus schedule(const AudioUnitParameterEvent* events, UInt32 count) {
    return AudioUnitScheduleParameters(unit, events, count);
  }
  OSStatus midi(UInt32 status, UInt32 a, UInt32 b, UInt32 frame) {
    return MusicDeviceMIDIEvent(unit, status, a, b, frame);
  }
  sonore::au::Unit* inside() { return get<sonore::au::Unit*>(sonore::au::kSonorePropertyUnitPointer); }
  /** What Apple's dispatcher hands every method: the block the unit is in. */
  void* dispatch() { return (char*) inside() - offsetof(sonore::au::AudioComponentPlugInInstance, mInstanceStorage); }
  SonoreDsp& dsp() { return inside()->shared.dsp; }
};

/** Two channels of buffers, or two nulls. */
struct Buffers {
  float left[512], right[512];
  struct {
    AudioBufferList list;
    AudioBuffer second;
  } storage;
  explicit Buffers(bool ours = true) {
    for (int i = 0; i < 512; ++i) left[i] = right[i] = 99.0f;
    storage.list.mNumberBuffers = 2;
    at(0) = {1, ours ? (UInt32) sizeof(left) : 0, ours ? left : nullptr};
    at(1) = {1, ours ? (UInt32) sizeof(right) : 0, ours ? right : nullptr};
  }
  AudioBuffer& at(int c) {
    return *(AudioBuffer*) ((char*) &storage + offsetof(AudioBufferList, mBuffers) +
                            (size_t) c * sizeof(AudioBuffer));
  }
  /** Every sample of a channel is this. */
  bool all(int c, UInt32 frames, float want) {
    const auto* data = (const float*) at(c).mData;
    if (!data) return false;
    for (UInt32 i = 0; i < frames; ++i)
      if (data[i] != want) return false;
    return true;
  }
};

static OSStatus render(Host& host, Buffers& io, double when, UInt32 frames, UInt32 bus = 0) {
  AudioTimeStamp t{};
  t.mFlags = kAudioTimeStampSampleTimeValid;
  t.mSampleTime = when;
  AudioUnitRenderActionFlags flags = 0;
  return AudioUnitRender(host.unit, &flags, &t, bus, frames, &io.storage.list);
}

static AudioBuffer& buffer(AudioBufferList* list, UInt32 c) {
  return *(AudioBuffer*) ((char*) list + offsetof(AudioBufferList, mBuffers) +
                          c * sizeof(AudioBuffer));
}
static UInt32 g_askedFor = 0;
/** Fills what it is given: 0.25 on the left, 0.5 on the right. */
static OSStatus fills(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                      UInt32 frames, AudioBufferList* list) {
  g_askedFor = list->mNumberBuffers;
  for (UInt32 c = 0; c < list->mNumberBuffers; ++c)
    for (UInt32 i = 0; i < frames; ++i) ((float*) buffer(list, c).mData)[i] = 0.25f * (float) (c + 1);
  return noErr;
}
/** Points at buffers of its own, which it is allowed to. */
static float g_sourceBuffers[2][512];
static OSStatus lends(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32,
                      AudioBufferList* list) {
  for (UInt32 c = 0; c < list->mNumberBuffers; ++c) {
    for (float& v : g_sourceBuffers[c]) v = 0.125f * (float) (c + 1);
    buffer(list, c).mData = g_sourceBuffers[c];
  }
  return noErr;
}
static OSStatus fails(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                      UInt32 frames, AudioBufferList* list) {
  for (UInt32 i = 0; i < frames; ++i) ((float*) buffer(list, 0).mData)[i] = 7.0f;
  return -1;
}

// ── The host's song ─────────────────────────────────────────────────────────
static int g_asked = 0;
static OSStatus beatAndTempo(void* user, Float64* beat, Float64* tempo) {
  g_asked += user == &g_asked;
  *beat = 10.5;
  *tempo = 93.0;
  return noErr;
}
static OSStatus musicalTime(void*, UInt32* toNext, Float32* top, UInt32* bottom, Float64* bar) {
  *toNext = 100;
  *top = 6.0f;
  *bottom = 8;
  *bar = 9.0;
  return noErr;
}
static OSStatus transport(void*, Boolean* playing, Boolean* changed, Float64* sample,
                          Boolean* cycling, Float64* from, Float64* to) {
  *playing = 1;
  *changed = 0;
  *sample = 96000.0;
  *cycling = 1;
  *from = 0.0;
  *to = 16.0;
  return noErr;
}
static OSStatus transport2(void* user, Boolean* playing, Boolean* recording, Boolean* changed,
                           Float64* sample, Boolean* cycling, Float64* from, Float64* to) {
  *recording = 1;
  return transport(user, playing, changed, sample, cycling, from, to);
}
static OSStatus noAnswer(void*, Float64* beat, Float64* tempo) {
  *beat = *tempo = 1.0e9;
  return -1;
}

static int g_notified = 0;
static void onProperty(void*, AudioUnit unit, AudioUnitPropertyID, AudioUnitScope,
                       AudioUnitElement) {
  g_notified += unit != nullptr;
}

// ── What only the main thread may say ───────────────────────────────────────
static std::vector<AudioUnitPropertyID> g_told;
static Host* g_closes = nullptr; // closed by the first listener that is told
static void runLoop() { CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false); }
static void told(void*, AudioUnit, AudioUnitPropertyID id, AudioUnitScope, AudioUnitElement) {
  g_told.push_back(id);
  if (g_closes) delete std::exchange(g_closes, nullptr);
}

/** Latency, tail and something to save: the audio thread finds out, the host is
 *  told on the main one. */
static void testNews() {
  std::printf("\n-- what the host has to be told --\n");
  using Ids = std::vector<AudioUnitPropertyID>;
  const Ids all = {kAudioUnitProperty_Latency, kAudioUnitProperty_TailTime,
                   kAudioUnitProperty_ClassInfo};
  const auto listen = [&](Host& host) {
    for (const auto id : all)
      AudioUnitAddPropertyListener(host.unit, id, told, nullptr);
  };
  const auto ready = [&](Host& host) {
    listen(host);
    return host.initialize() == noErr;
  };
  Buffers io;
  {
    Host host;
    // One for each property and each window it has: more than a few.
    for (int i = 0; i < 40; ++i)
      AudioUnitAddPropertyListener(host.unit, kAudioUnitProperty_StreamFormat, told, nullptr);
    check(ready(host) && render(host, io, 0, 64) == noErr, "it plays");
    runLoop();
    check(g_told.empty(), "and has nothing to say");
    host.dsp().late = 441;
    host.dsp().rings = 9;
    host.dsp().loaded = true;
    render(host, io, 64, 64);
    check(g_told.empty(), "nothing is said on the audio thread");
    runLoop();
    check(g_told == all, "a new latency, a new tail and a loaded file are told to the host");
    render(host, io, 128, 64);
    runLoop();
    check(g_told == all, "once");
    host.dsp().late = 0;
    render(host, io, 192, 64);
  }
  g_told.clear();
  runLoop();
  check(g_told.empty(), "and nothing once it has been closed");
  g_closes = new Host;
  Host& host = *g_closes;
  if (ready(host)) {
    host.dsp().late = 1;
    host.dsp().loaded = true;
    render(host, io, 0, 64);
  }
  runLoop();
  check(g_told == Ids{kAudioUnitProperty_Latency} && !g_closes,
        "a host may close it on being told");
  g_told.clear();

  Host other;
  static std::vector<AudioUnitScope> scopes;
  scopes.clear();
  const auto where = [](void*, AudioUnit, AudioUnitPropertyID, AudioUnitScope scope, AudioUnitElement) {
    scopes.push_back(scope);
  };
  AudioUnitAddPropertyListener(other.unit, kAudioUnitProperty_StreamFormat, where, nullptr);
  AudioUnitAddPropertyListener(other.unit, kAudioUnitProperty_SampleRate, where, nullptr);
  other.format(kIn, 0, 48000, 2);
  other.format(kOut, 0, 48000, 2);
  const Float64 rate = 96000.0;
  AudioUnitSetProperty(other.unit, kAudioUnitProperty_SampleRate, kOut, 0, &rate, sizeof(rate));
  check(scopes == std::vector<AudioUnitScope>{kIn, kOut, kOut}, "a listener is told which side changed");
}

// ── More than one thread ───────────────────────────────────────────────────
//
// A host renders on one thread and does everything else on others, at the same
// time. Small ones hand the keyboard's notes on from the thread CoreMIDI calls
// them on.
static std::atomic<int> g_mismatched{0}, g_watched{0};
static int g_sourceA = 0, g_sourceB = 0;
template <int* Mine>
static OSStatus source(void* user, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                       UInt32 frames, AudioBufferList* list) {
  if (user != Mine) ++g_mismatched;
  for (UInt32 c = 0; c < list->mNumberBuffers; ++c)
    for (UInt32 i = 0; i < frames; ++i) ((float*) buffer(list, c).mData)[i] = 0.25f;
  return noErr;
}
template <int* Mine>
static OSStatus watcher(void* user, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32,
                        UInt32, AudioBufferList*) {
  ++g_watched;
  if (user != Mine) ++g_mismatched;
  return noErr;
}
template <int* Mine>
static OSStatus song(void* user, Float64* beat, Float64* tempo) {
  if (user != Mine) ++g_mismatched;
  *beat = 1.0;
  *tempo = 120.0;
  return noErr;
}

static void testThreads() {
  std::printf("\n-- on more than one thread --\n");
  Host host;
  host.format(kIn, 0, 48000, 2);
  host.format(kOut, 0, 48000, 2);
  host.initialize();
  host.input(0, fills);
  g_pressed = g_released = 0;
  std::atomic<bool> stop{false};
  std::atomic<int> rendered{0}, wrong{0};
  std::thread audio([&] {
    Buffers io;
    double at = 0.0;
    while (!stop) {
      if (render(host, io, at, 64) != noErr) ++wrong;
      at += 64.0;
      ++rendered; // and the next at once, as in a bounce
    }
  });
  const auto blocks = [&](int n) {
    for (const int until = rendered + n; rendered < until;) std::this_thread::yield();
  };

  constexpr int kNotes = 20000;
  std::thread keys([&] {
    for (int i = 0; i < kNotes; ++i) {
      const UInt32 note = (UInt32) (i % 128);
      host.midi(0x90u, note, 100u, 0u);
      host.midi(0x80u, note, 0u, 0u);
      if (i % 50 == 49) blocks(2); // no more in a block than a block has room for
    }
  });
  // Meanwhile the graph is changed under it, and back.
  for (int i = 0; i < 4000; ++i) {
    const bool a = i % 2 == 0;
    host.set(kAudioUnitProperty_SetRenderCallback,
             a ? AURenderCallbackStruct{source<&g_sourceA>, &g_sourceA}
               : AURenderCallbackStruct{source<&g_sourceB>, &g_sourceB},
             kIn, 0);
    HostCallbackInfo info{};
    info.hostUserData = a ? &g_sourceA : &g_sourceB;
    info.beatAndTempoProc = a ? song<&g_sourceA> : song<&g_sourceB>;
    host.set(kAudioUnitProperty_HostCallbacks, info);
    AudioUnitAddRenderNotify(host.unit, watcher<&g_sourceA>, &g_sourceA);
    AudioUnitAddRenderNotify(host.unit, watcher<&g_sourceB>, &g_sourceB);
    host.gain(a ? 1.0f : 2.0f);
    host.set(kAudioUnitProperty_BypassEffect, (UInt32) (i % 8 == 0));
    host.set(kAudioUnitProperty_OfflineRender, (UInt32) a);
    AudioUnitRemoveRenderNotify(host.unit, watcher<&g_sourceA>, &g_sourceA);
    if (i % 16 == 0) blocks(1);
    AudioUnitRemoveRenderNotify(host.unit, watcher<&g_sourceB>, &g_sourceB);
  }
  keys.join();
  blocks(3);
  check(g_pressed == kNotes && g_released == kNotes, "every note from another thread is heard, and let go");
  if (g_pressed != kNotes || g_released != kNotes)
    std::printf("       (%d pressed and %d released, of %d)\n", (int) g_pressed, (int) g_released, kNotes);
  check(g_mismatched == 0 && g_watched > 0, "whoever is called is called with its own data");

  int refused = 0;
  for (int i = 0; i < 500; ++i) {
    if (host.reset() != noErr) ++refused;
    if (i % 4 == 0) blocks(1);
  }
  check(wrong == 0 && refused == 0, "and a reset waits for the block that is running, and no longer");
  stop = true;
  audio.join();
}

/** Notes sent and never rendered, at a stop: they are not for the next start. */
static void testStopped() {
  std::printf("\n-- stopped with a note waiting --\n");
  Host host;
  Buffers io;
  const unsigned char dump[] = {0xF0, 1, 2, 0xF7};
  host.initialize();
  g_pressed = 0;
  host.midi(0x90u, 60u, 100u, 0u);
  MusicDeviceSysEx(host.unit, dump, sizeof(dump));
  check(host.reset() == noErr && render(host, io, 0, 64) == noErr && g_pressed == 0,
        "a note sent before a reset does not start after it");
  host.midi(0x90u, 61u, 100u, 0u);
  check(host.uninitialize() == noErr && host.initialize() == noErr && render(host, io, 64, 64) == noErr &&
            g_pressed == 0,
        "nor one sent before the unit was uninitialised");
  host.uninitialize();
  host.midi(0x90u, 62u, 100u, 0u);
  check(host.initialize() == noErr && render(host, io, 128, 64) == noErr && g_pressed == 1 && host.dsp().note == 62,
        "one sent before it is initialised does");
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  testNews();
  testThreads();
  testStopped();
  std::printf("── a unit, from its factory to its close ──\n");
  {
    Host many[16]; // one is often in the right place by luck
    check(many[0].unit != nullptr && g_misplaced == 0, "a DSP is aligned as it asked to be");
  }
  {
    Host host;
    Buffers io;
    check(render(host, io, 0, 64) == kAudioUnitErr_Uninitialized, "not before it is initialised");
    host.gain(3.0f);
    check(host.format(kIn, 0, 48000, 2) == noErr && host.format(kOut, 0, 48000, 2) == noErr &&
              host.set(kAudioUnitProperty_MaximumFramesPerSlice, (UInt32) 256) == noErr &&
              host.initialize() == noErr,
          "it takes a format and a block size and initialises");
    check(host.dsp().gainAtPrepare == 3.0f, "and prepare() is handed the settings it already has");
    check(host.dsp().spec.sampleRate == 48000 && host.dsp().spec.maximumBlockSize == 256 &&
              host.dsp().spec.numChannels == 2 && !host.dsp().spec.offline,
          "and the DSP was prepared for them");

    std::printf("\n-- audio --\n");
    host.input(0, fills);
    host.gain(2.0f);
    check(render(host, io, 0, 256) == noErr && io.all(0, 256, 0.5f) && io.all(1, 256, 1.0f),
          "it pulls its input and turns it up");
    check(host.inside()->shared.load.blocks() == 1,
          "it knows how hard it is working");
    check(render(host, io, 256, 100) == noErr && io.at(0).mDataByteSize == 400 &&
              io.at(1).mDataByteSize == 400,
          "a short block says how much of the buffer it is");
    {
      Buffers brief;
      brief.at(1).mDataByteSize = 400;
      check(render(host, brief, 356, 101) == kAudio_ParamError && brief.right[0] == 99.0f,
            "a buffer too small for the block is refused, and not written past the end of");
      brief.at(0).mDataByteSize = 400;
      check(render(host, brief, 356, 100) == noErr, "and one that just holds it is not");
    }
    Buffers mine;
    host.input(0, lends);
    check(render(host, mine, 512, 256) == noErr && mine.all(0, 256, 0.25f) &&
              mine.all(1, 256, 0.5f),
          "a source that lends its own buffers is heard");
    check(mine.at(0).mData == mine.left && mine.at(1).mData == mine.right,
          "and the host's still are the host's");
    Buffers none(false);
    check(render(host, none, 768, 256) == noErr && none.all(0, 256, 0.25f) && none.all(1, 256, 0.5f),
          "a host with no buffers is given ours");
    host.input(0, nullptr);
    check(render(host, io, 1024, 64) == noErr && io.all(0, 64, 0.0f) && io.all(1, 64, 0.0f),
          "no input is silence, not what the buffer held");

    // Automation in a list, over a knob that was let go of a moment before.
    host.input(0, fills);
    sonore::UiEventQueue::Event knob;
    knob.value = 3.0f;
    auto* const unit = host.inside();
    unit->shared.uiEvents.push(knob);
    AudioUnitParameterEvent list[3]{};
    list[0].scope = list[1].scope = kGlobal;
    list[0].eventType = kParameterEvent_Immediate;
    list[0].eventValues.immediate.value = 0.5f;
    list[1].eventType = kParameterEvent_Ramped;
    list[1].eventValues.ramp.startValue = 0.5f;
    list[1].eventValues.ramp.endValue = 2.0f;
    list[2] = list[0];
    list[2].scope = kIn;
    check(host.schedule(list, 3) == noErr &&
              render(host, io, 1100, 64) == noErr && io.all(0, 64, 0.5f) && io.all(1, 64, 1.0f),
          "scheduled automation has the last word, and only over what it names");
    // A fade of four blocks, sent with each of them, as a host does.
    bool faded = true;
    for (int b = 0; b < 4; ++b) {
      list[1].eventValues.ramp.startBufferOffset = -64 * b;
      list[1].eventValues.ramp.durationInFrames = 256;
      list[1].eventValues.ramp.startValue = 0.0f;
      host.schedule(&list[1], 1);
      faded = faded && render(host, io, 1200 + 64 * b, 64) == noErr &&
              io.all(0, 64, 0.25f * 0.5f * (float) (b + 1));
    }
    check(faded, "a ramp over four blocks takes four blocks");
    list[1] = list[0];
    list[0].eventValues.immediate.bufferOffset = 40;
    list[0].eventValues.immediate.value = 2.0f;
    host.schedule(list, 2);
    check(render(host, io, 1500, 64) == noErr && io.all(0, 64, 0.5f),
          "and of two in one block the later one stays, whichever is listed first");
    host.input(0, nullptr);

    std::printf("\n-- the key, and the second output --\n");
    render(host, io, 2000, 64);
    check(!host.dsp().keyed, "nobody has wired a key");
    check(host.input(1, fills) == noErr && render(host, io, 2064, 64) == noErr &&
              host.dsp().keyed && g_askedFor == 2,
          "a key is asked for in stereo");
    Buffers aux;
    check(render(host, aux, 2064, 64, 1) == noErr && aux.all(0, 64, 0.25f) && aux.all(1, 64, 0.5f),
          "and is what the second output carries");
    Buffers auxNone(false);
    check(render(host, auxNone, 2064, 64, 1) == noErr && auxNone.all(0, 64, 0.25f) &&
              auxNone.all(1, 64, 0.5f),
          "which also has a buffer for a host that brings none");
    host.input(0, fills);
    for (const bool lent : {false, true}) {
      Buffers late(!lent);
      const int before = host.dsp().blocks;
      const double at = lent ? 2128 : 9999;
      check(render(host, aux, at, 64, 1) == noErr && aux.all(0, 64, 0.25f) && aux.all(1, 64, 0.5f),
            lent ? "and again" : "a host may come for that one first");
      check(render(host, late, at, 64) == noErr && late.all(0, 64, 0.5f) && late.all(1, 64, 1.0f) &&
                host.dsp().blocks == before + 1,
            "and for the main one after, which is the same block");
    }
    host.input(0, nullptr);
    host.input(1, fails);
    render(host, io, 2160, 64);
    check(render(host, aux, 2160, 64, 1) == noErr && aux.all(0, 64, 0.0f) && aux.all(1, 64, 0.0f),
          "a key that fails is silence, not half a block");
    check(host.input(2, fills) == kAudioUnitErr_InvalidElement,
          "an input it does not have is refused");
    check(render(host, io, 2192, 64) == noErr && io.all(0, 64, 0.0f),
          "and does not become the main one");

    std::printf("\n-- while it is running --\n");
    check(host.set(kAudioUnitProperty_SampleRate, (Float64) HUGE_VAL) ==
                  kAudioUnitErr_InvalidPropertyValue &&
              host.set(kAudioUnitProperty_MaximumFramesPerSlice, (UInt32) UINT32_MAX) != noErr,
          "a rate and a block that nothing could be ready for are refused");
    check(host.set(kAudioUnitProperty_MaximumFramesPerSlice, (UInt32) 512) ==
                  kAudioUnitErr_Initialized &&
              render(host, io, 3000, 512) == kAudioUnitErr_TooManyFramesToProcess,
          "a longer block than it has room for is refused, and so is asking to allow one");
    check(host.set(kAudioUnitProperty_SampleRate, (Float64) 96000) ==
                  kAudioUnitErr_PropertyNotWritable &&
              host.format(kOut, 0, 96000, 2) == kAudioUnitErr_PropertyNotWritable &&
              host.get<Float64>(kAudioUnitProperty_SampleRate) == 48000,
          "another sample rate too");
    check(host.format(kOut, 0, 48000, 2) == noErr && host.format(kIn, 1, 48000, 2) == noErr &&
              host.set(kAudioUnitProperty_MaximumFramesPerSlice, (UInt32) 256) == noErr,
          "the ones it already has are not a change");
    host.uninitialize();
    {
      const auto refused = [&](void (*spoil)(AudioStreamBasicDescription&), UInt32 channels = 2) {
        AudioStreamBasicDescription f;
        sonore::au::fillStreamFormat(&f, 48000, channels);
        spoil(f);
        return host.set(kAudioUnitProperty_StreamFormat, f, kOut) == kAudioUnitErr_FormatNotSupported;
      };
      using Format = AudioStreamBasicDescription;
      check(refused([](Format& f) { f.mBitsPerChannel = 64, f.mBytesPerFrame = f.mBytesPerPacket = 8; }) &&
                refused([](Format& f) { f.mFormatFlags |= kAudioFormatFlagIsBigEndian; }) &&
                refused([](Format& f) {
                  f.mFormatFlags &= ~kAudioFormatFlagIsNonInterleaved;
                  f.mBytesPerFrame = f.mBytesPerPacket = 8;
                }) &&
                host.format(kOut, 0, 48000, 2) == noErr,
            "a format it would misread is refused");
    }
    check(host.format(kIn, 1, 48000, 1) == noErr &&
              host.get<AudioStreamBasicDescription>(kAudioUnitProperty_StreamFormat, kIn, 1)
                      .mChannelsPerFrame == 1 &&
              host.get<AudioStreamBasicDescription>(kAudioUnitProperty_StreamFormat, kIn, 0)
                      .mChannelsPerFrame == 2 &&
              host.initialize() == noErr,
          "stopped, the key can be made mono, and the main input stays as it was");
    host.input(1, fills);
    render(host, io, 4000, 64);
    check(g_askedFor == 1 && render(host, aux, 4000, 64, 1) == noErr && aux.all(0, 64, 0.25f) &&
              aux.all(1, 64, 0.25f),
          "one channel is asked for, and the DSP has it on both sides");
    check(host.format(kIn, 1, 48000, 6) != noErr, "six is not a key");

    std::printf("\n-- notes --\n");
    host.midi(0x90u, 64u, 100u, 17u);
    render(host, io, 5000, 64);
    check(host.dsp().note == 64 && host.dsp().noteAt == 17, "a note arrives on its sample");
    host.midi(0x90u, 65u, 100u, 900u);
    render(host, io, 5064, 64);
    check(host.dsp().note == 65 && host.dsp().noteAt == 63, "one past the end, on the last there is");
    host.midi(0x90u, 66u, 100u, 5u);
    check(render(host, io, 5128, 0) == noErr && host.dsp().note == 65, "no samples play nothing");
    render(host, io, 5128, 64);
    check(host.dsp().note == 66 && host.dsp().noteAt == 5, "and lose nothing");

    // The other way to play one, by its pitch. The dispatcher has it for an
    // instrument only, which this is not, so it is called by name.
    const auto start = [&](UInt32 group, float pitch, float velocity, NoteInstanceID* id) {
      MusicDeviceNoteParams p{};
      p.argCount = 2;
      p.mPitch = pitch;
      p.mVelocity = velocity;
      return sonore::au::startNote(host.dispatch(), 0xFFFFFFFFu, group, id, 7, &p);
    };
    NoteInstanceID one = 0, other = 0;
    check(start(3, 59.75f, 200.0f, &one) == noErr, "a note may be started by its pitch");
    render(host, io, 5200, 64);
    check(host.dsp().note == 60 && host.dsp().channel == 3 && host.dsp().noteAt == 7,
          "it is the nearest key, on the channel its group is");
    check(host.dsp().tuned == -0.25f, "tuned the rest of the way");
    check(host.dsp().velocity == 1.0f, "and too loud is as loud as there is");
    start(3, 0.0f, 100.0f, &one);
    start(4, 0.0f, 100.0f, &other);
    check(one != 0 && other != 0 && one != other, "every note has an id, the lowest too");
    render(host, io, 5264, 64);
    check(host.dsp().note == 0 && host.dsp().tuned == 0.0f, "a bend is spent with its block");
    sonore::au::stopNote(host.dispatch(), 4, other, 0);
    render(host, io, 5328, 64);
    check(host.dsp().ended == 4000, "and it is stopped where it was started");
    check(start(0, NAN, 100.0f, &one) != noErr && start(0, 128.0f, 100.0f, &one) != noErr &&
              start(0, -1.0f, 100.0f, &one) != noErr,
          "a pitch that is none is refused");
  }

  std::printf("\n── a block that fails ──\n");
  {
    static std::vector<AudioUnitRenderActionFlags> told;
    told.clear();
    Host host;
    const AURenderCallback watch = [](void*, AudioUnitRenderActionFlags* flags, const AudioTimeStamp*, UInt32,
                                      UInt32, AudioBufferList*) -> OSStatus {
      told.push_back(*flags);
      return noErr;
    };
    const AURenderCallback breaks = [](void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32,
                                       AudioBufferList*) -> OSStatus { return -50; };
    host.format(kIn, 0, 48000, 2);
    host.format(kOut, 0, 48000, 2);
    host.input(0, fills);
    host.initialize();
    AudioUnitAddRenderNotify(host.unit, watch, nullptr);
    Buffers io;
    check(render(host, io, 0, 64) == noErr && told.size() == 2 && told[0] == kAudioUnitRenderAction_PreRender &&
              told[1] == kAudioUnitRenderAction_PostRender,
          "whoever watches is told that a block begins and that it has ended");
    told.clear();
    host.input(0, breaks);
    check(render(host, io, 64, 64) == -50, "an input that cannot be had fails the block");
    check(told.size() == 2 &&
              told[1] == (kAudioUnitRenderAction_PostRender | kAudioUnitRenderAction_PostRenderError),
          "and they are told that too");
  }

  std::printf("\n── where the song is ──\n");
  {
    Host host;
    Buffers io;
    host.format(kIn, 0, 48000, 2);
    host.format(kOut, 0, 48000, 2);
    host.initialize();
    render(host, io, 0, 64);
    const sonore::TransportInfo& song = host.dsp().song;
    check(!song.hasTempo && !song.hasBeats && !song.hasSeconds && !song.isPlaying,
          "a host that says nothing is not made to have said something");

    AudioUnitAddPropertyListener(host.unit, kAudioUnitProperty_HostCallbacks, onProperty, &g_asked);
    const HostCallbackInfo all{&g_asked, beatAndTempo, musicalTime, transport, transport2};
    check(host.set(kAudioUnitProperty_HostCallbacks, all) == noErr && g_notified == 1,
          "it takes the host's callbacks, and says so");
    render(host, io, 64, 64);
    check(song.hasTempo && song.tempo == 93.0 && song.hasBeats && song.positionBeats == 10.5 &&
              g_asked == 1,
          "the tempo and the beat");
    check(song.timeSigNumerator == 6 && song.timeSigDenominator == 8 && song.barStartBeats == 9.0 &&
              std::fabs(song.barPhase() - 0.5) < 1e-9,
          "six eight, half way through the bar");
    check(song.isPlaying && song.isRecording && song.isLooping && song.hasSeconds &&
              song.positionSeconds == 2.0,
          "playing, recording, looping, two seconds in");

    // A host from before the last one was added sends a shorter structure.
    host.set(kAudioUnitProperty_HostCallbacks, HostCallbackInfo{}, kGlobal, 0, 0);
    host.set(kAudioUnitProperty_HostCallbacks, all, kGlobal, 0,
             (UInt32) offsetof(HostCallbackInfo, transportStateProc2));
    check(!host.get<HostCallbackInfo>(kAudioUnitProperty_HostCallbacks).transportStateProc2,
          "an older host's structure is taken for as long as it is");
    render(host, io, 128, 64);
    check(song.isPlaying && !song.isRecording && song.positionSeconds == 2.0,
          "and its older question asked");

    HostCallbackInfo shy{};
    shy.beatAndTempoProc = noAnswer;
    host.set(kAudioUnitProperty_HostCallbacks, shy);
    render(host, io, 192, 64);
    check(!song.hasTempo && !song.hasBeats && !song.isPlaying,
          "what a host declines to answer is not read");

    g_notified = 0;
    AudioUnitRemovePropertyListenerWithUserData(host.unit, kAudioUnitProperty_HostCallbacks, onProperty, &g_asked);
    host.set(kAudioUnitProperty_HostCallbacks, all);
    check(g_notified == 0, "a listener that is removed hears no more");
  }

  std::printf("\n── a bounce ──\n");
  {
    Host host;
    Buffers io;
    host.initialize();
    check(host.set(kAudioUnitProperty_OfflineRender, (UInt32) 1) == noErr &&
              host.get<UInt32>(kAudioUnitProperty_OfflineRender) == 1,
          "it is told");
    const int prepares = host.dsp().prepares;
    render(host, io, 0, 64);
    check(host.dsp().offline && host.dsp().prepares == prepares,
          "the next block knows, and nothing was prepared under it");
    host.reset();
    check(host.dsp().spec.offline, "and prepare() does from the next reset");
  }

  std::printf("\n── a value the plugin owns ──\n");
  {
    Host host;
    Buffers io;
    const auto level = [&] {
      Float32 value = -1.0f;
      return AudioUnitGetParameter(host.unit, 5, kGlobal, 0, &value) == noErr ? value : -1.0f;
    };
    auto info = host.get<AudioUnitParameterInfo>(kAudioUnitProperty_ParameterInfo, kGlobal, 5);
    CFRelease(info.cfNameString);
    check((info.flags & kAudioUnitParameterFlag_MeterReadOnly) && !(info.flags & kAudioUnitParameterFlag_IsWritable),
          "it is a meter to the host, and not writable");
    // An input with no source is refused, and a block that is refused reads
    // nothing.
    AURenderCallbackStruct source{&fills, nullptr};
    check(host.set(kAudioUnitProperty_SetRenderCallback, source, kAudioUnitScope_Input) == noErr &&
              AudioUnitInitialize(host.unit) == noErr && level() == 3.0f,
          "at its default until a block has run");
    host.dsp().reading = 12.0f;
    render(host, io, 0, 64);
    check(level() == 12.0f, "it is what the DSP says after a block");
    CFPropertyListRef one = host.get<CFPropertyListRef>(kAudioUnitProperty_ClassInfo);
    AudioUnitSetParameter(host.unit, 5, kGlobal, 0, 40.0f, 0);
    check(level() == 12.0f, "a host that writes to it changes nothing");
    host.dsp().reading = std::nanf("");
    render(host, io, 64, 64);
    check(level() == 3.0f, "a NaN is not a reading");
    CFPropertyListRef two = host.get<CFPropertyListRef>(kAudioUnitProperty_ClassInfo);
    check(one && two && CFEqual(one, two), "and none of it is in the session");
    CFRelease(one);
    CFRelease(two);
  }

  std::printf("\n── what things are called ──\n");
  {
    {
      Host host;
      auto latin = host.get<AudioUnitParameterInfo>(kAudioUnitProperty_ParameterInfo, kGlobal, 3);
      check(latin.cfNameString && said(latin.cfNameString) == "P\xC3\xB4les",
            "a name saved in another encoding is still a name: the host releases one");
      const auto unitOfParam = [&](UInt32 id) {
        auto info = host.get<AudioUnitParameterInfo>(kAudioUnitProperty_ParameterInfo, kGlobal, id);
        CFRelease(info.cfNameString);
        return info.flags & kAudioUnitParameterFlag_ValuesHaveStrings ? info.unit : ~0u;
      };
      check(unitOfParam(1) == kAudioUnitParameterUnit_Indexed &&
                unitOfParam(2) == kAudioUnitParameterUnit_Boolean &&
                unitOfParam(3) == kAudioUnitParameterUnit_Generic &&
                unitOfParam(4) == kAudioUnitParameterUnit_Generic,
            "a choice, a switch and a two-four-six-eight are what they are, and a frequency's Hz is in its text alone");

      auto names = host.get<CFArrayRef>(kAudioUnitProperty_ParameterValueStrings, kGlobal, 1);
      const auto choice = [&](CFIndex i) {
        return said((CFStringRef) CFRetain(CFArrayGetValueAtIndex(names, i)));
      };
      check(names && CFArrayGetCount(names) == 3 && choice(0) == "Lowpass" && choice(1) == "Bandpass" &&
                choice(2) == "Highpass",
            "the choices by name, in order");
      CFRelease(names);
      UInt32 size = 0;
      Boolean writable = 0;
      const auto info = [&](AudioUnitPropertyID id, UInt32 scope, UInt32 el) {
        return AudioUnitGetPropertyInfo(host.unit, id, scope, el, &size, &writable);
      };
      check(info(kAudioUnitProperty_ParameterValueStrings, kGlobal, 0) != noErr &&
                info(kAudioUnitProperty_ParameterValueStrings, kGlobal, 3) != noErr &&
                info(kAudioUnitProperty_ParameterValueStrings, kGlobal, 99) != noErr,
            "and no list for what has none");

      UInt32 mpe = 99;
      size = sizeof(mpe);
      check(AudioUnitGetProperty(host.unit, kAudioUnitProperty_SupportsMPE, kGlobal, 0, &mpe, &size) == noErr &&
                mpe == 1 && info(kAudioUnitProperty_SupportsMPE, kGlobal, 0) == noErr &&
                size == sizeof(UInt32) && !writable &&
                info(kAudioUnitProperty_SupportsMPE, kAudioUnitScope_Input, 0) != noErr,
            "a host asking whether it plays MPE is told yes");

      const auto reads = [&](UInt32 id, const float* value) {
        AudioUnitParameterStringFromValue ask{id, value, nullptr};
        size = sizeof(ask);
        AudioUnitGetProperty(host.unit, kAudioUnitProperty_ParameterStringFromValue, kGlobal, 0, &ask, &size);
        return said(ask.outString);
      };
      const float band = 1.0f, high = 2300.0f;
      check(reads(1, &band) == "Bandpass" && reads(4, &high) == "2.30 kHz" &&
                reads(4, nullptr) == "1.00 kHz" && reads(99, &band) == "(nothing)",
            "a value reads as it does in the other formats, the current one if none is given");
      const auto typed = [&](UInt32 id, const char* text) {
        CFStringRef s = CFStringCreateWithCString(nullptr, text, kCFStringEncodingUTF8);
        AudioUnitParameterValueFromString ask{id, s, -1.0f};
        size = sizeof(ask);
        const OSStatus r = AudioUnitGetProperty(host.unit, kAudioUnitProperty_ParameterValueFromString, kGlobal, 0, &ask, &size);
        CFRelease(s);
        return r == noErr ? ask.outValue : -1.0f;
      };
      check(typed(1, "highpass") == 2.0f && typed(4, "2.3 kHz") == 2300.0f &&
                typed(4, "loud") == -1.0f,
            "and typed back in is the same value, or refused");

      const auto bus = [&](UInt32 scope, UInt32 el) {
        return said(host.get<CFStringRef>(kAudioUnitProperty_ElementName, scope, el));
      };
      check(bus(kIn, 0) == "Input" && bus(kIn, 1) == "Sidechain" && bus(kOut, 0) == "Output" &&
                bus(kOut, 1) == "Key",
            "every bus has its name");
      check(info(kAudioUnitProperty_ElementName, kIn, 2) != noErr &&
                info(kAudioUnitProperty_ElementName, kGlobal, 0) != noErr,
            "and one that is not there has none");

      CFStringRef track = CFStringCreateWithCString(nullptr, "Gitarr \xC3\xA5", kCFStringEncodingUTF8);
      host.set(kAudioUnitProperty_ContextName, track);
      CFRelease(track); // the unit has the words, not the string
      check(host.dsp().track.hasName && host.dsp().track.name == "Gitarr \xC3\xA5" &&
                said(host.get<CFStringRef>(kAudioUnitProperty_ContextName)) == "Gitarr \xC3\xA5",
            "it knows which track it is on");
      host.set(kAudioUnitProperty_ContextName, CFStringRef(nullptr));
      check(!host.dsp().track.hasName, "until it is on none");
    }
  }

  std::printf("\n── a session ──\n");
  {
    CFPropertyListRef saved = nullptr;
    {
      Host host;
      host.gain(3.0f);
      saved = host.get<CFPropertyListRef>(kAudioUnitProperty_ClassInfo);
    }
    {
      Host host;
      check(host.set(kAudioUnitProperty_ClassInfo, saved) == noErr, "it opens what it saved");
      check(host.gain() == 3.0f, "with the value it had");
    }
    CFRelease(saved);
  }
  {
    const auto isCalled = [](Host& host, SInt32 number, const char* name) {
      const auto preset = host.get<AUPreset>(kAudioUnitProperty_PresentPreset);
      const bool same = preset.presetNumber == number && preset.presetName &&
                        said((CFStringRef) CFRetain(preset.presetName)) == name;
      if (preset.presetName) CFRelease(preset.presetName);
      return same;
    };
    const auto gainOf = [](Host& host) { return host.gain(); };
    CFPropertyListRef saved = nullptr;
    {
      Host host;
      auto* unit = host.inside();
      AUPreset wanted{};
      wanted.presetNumber = 1; // and no name
      check(host.set(kAudioUnitProperty_PresentPreset, wanted) == noErr && isCalled(host, 1, "Hard") &&
                gainOf(host) == 4.0f && unit->shared.presets.selection().factoryIndex == 1,
            "a preset is chosen by its number, and its own interface knows which");
      wanted.presetNumber = 2;
      check(host.set(kAudioUnitProperty_PresentPreset, wanted) == kAudioUnitErr_InvalidPropertyValue &&
                isCalled(host, 1, "Hard"),
            "one that does not exist is not");
      saved = host.get<CFPropertyListRef>(kAudioUnitProperty_ClassInfo);
    }
    {
      Host host;
      check(host.set(kAudioUnitProperty_ClassInfo, saved) == noErr && isCalled(host, -1, "Hard") &&
                gainOf(host) == 4.0f,
            "a session has the name it was saved with");
      host.gain(2.0f);
      CFMutableDictionaryRef cut = CFDictionaryCreateMutableCopy(nullptr, 0, (CFDictionaryRef) saved);
      CFRelease(saved);
      saved = cut;
      const auto whole = (CFDataRef) CFDictionaryGetValue(cut, CFSTR("SonoreState"));
      CFDataRef half = CFDataCreate(nullptr, CFDataGetBytePtr(whole), 20);
      CFDictionarySetValue(cut, CFSTR("SonoreState"), half);
      CFRelease(half);
      check(host.set(kAudioUnitProperty_ClassInfo, saved) == kAudioUnitErr_InvalidPropertyValue &&
                gainOf(host) == 2.0f,
            "half of one is refused");
    }
    CFRelease(saved);
  }

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE AU HOST TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
