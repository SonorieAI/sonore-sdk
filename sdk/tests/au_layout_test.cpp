// SPDX-License-Identifier: Apache-2.0
// What a DSP is told its channels ARE, in an Audio Unit: vst3_layout_test.cpp's
// question. Built twice, for the two kinds there are. The unit is opened in
// this process through Apple's own calls, given a layout as a host gives one,
// and run for a block; the DSP writes down what it was handed. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

static std::vector<int> g_roles;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    g_roles.clear();
    for (size_t c = 0; c < ctx.main.getNumChannels(); ++c) g_roles.push_back((int) ctx.roleOf(c));
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.aulayouts", "AU Layouts", "Sonorie", "1.0.0",
    "Writes down which speaker each channel is.", "https://sonorie.com",
    false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr, nullptr,
    1, 8, // any width
};

#include <sonore/clap_wrapper.h>
#if SONORE_BUILD_AUV3
#include <sonore/auv3_wrapper.h>
#else
#include <sonore/au_wrapper.h>
#include <sonore/host_au.h>
#endif

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

/** The last block's channels were these. */
static bool heard(std::initializer_list<int> want) {
  if (g_roles == std::vector<int>(want)) return true;
  std::printf("       (heard");
  for (const int r : g_roles) std::printf(" %d", r);
  std::printf(")\n");
  return false;
}

constexpr UInt32 kFrames = 64;
constexpr UInt32 k51A = (121u << 16) | 6;  // L R C LFE Ls Rs
constexpr UInt32 k51D = (124u << 16) | 6;  // C L R Ls Rs LFE, AAC's
constexpr UInt32 kFilm = (123u << 16) | 6; // L C R Ls Rs LFE, a mixing desk's
constexpr UInt32 k71C = (128u << 16) | 8;  // L R C LFE Ls Rs Rls Rrs
constexpr UInt32 k71A = (126u << 16) | 8;  // L R C LFE Ls Rs Lc Rc

/** A layout that lists its speakers, or stands for them with a tag. */
struct Layout {
  std::vector<UInt32> held;
  explicit Layout(UInt32 tag) : held(3, 0) { held[0] = tag; }
  explicit Layout(std::initializer_list<UInt32> labels) : held(3 + labels.size() * 5, 0) {
    held[2] = (UInt32) labels.size();
    size_t at = 3;
    for (const UInt32 label : labels) {
      held[at] = label;
      at += 5;
    }
  }
  const AudioChannelLayout* get() const { return reinterpret_cast<const AudioChannelLayout*>(held.data()); }
  UInt32 size() const { return (UInt32) (held.size() * sizeof(UInt32)); }
};

struct Block {
  float samples[8][kFrames] = {};
  AudioBufferList* list(UInt32 channels) {
    alignas(8) static unsigned char room[sizeof(AudioBufferList) + 7 * sizeof(AudioBuffer)];
    auto* l = reinterpret_cast<AudioBufferList*>(room);
    l->mNumberBuffers = channels;
    auto* b = reinterpret_cast<AudioBuffer*>(room + offsetof(AudioBufferList, mBuffers));
    for (UInt32 c = 0; c < channels; ++c) b[c] = {1, (UInt32) sizeof(samples[c]), samples[c]};
    return l;
  }
};

#if SONORE_BUILD_AUV3

using PullInvoke = int32_t (*)(void* block, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* ts,
                               uint32_t frames, long bus, AudioBufferList* in);
static int32_t silence(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, uint32_t frames, long,
                       AudioBufferList* in) {
  for (UInt32 c = 0; c < in->mNumberBuffers; ++c)
    std::memset((in->mBuffers + c)->mData, 0, frames * sizeof(float));
  return 0;
}

struct Host {
  id unit = nil;
  sonore::detail::BlockLiteral<int, PullInvoke> pull{};
  double at = 0.0;

  Host() {
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Effect;
    desc.componentSubType = 'La3t';
    desc.componentManufacturer = 'Sonr';
    Class made = SonoreAUv3RegisterInProcess(&desc, "Sonorie: AUv3 Layouts", 0x10000);
    id error = nil;
    unit = auv3::send<id>(auv3::send<id>((id) made, "alloc"), "initWithComponentDescription:options:error:", desc,
                          (uint32_t) 0, &error);
    sonore::detail::makeGlobalBlock(pull, &silence, 0);
  }
  ~Host() { auv3::release(unit); }
  bool format(const char* buses, const Layout& layout) {
    id held = auv3::send<id>(auv3::send<id>(auv3::classNamed("AVAudioChannelLayout"), "alloc"), "initWithLayout:",
                             layout.get());
    id f = auv3::send<id>(auv3::send<id>(auv3::classNamed("AVAudioFormat"), "alloc"),
                          "initStandardFormatWithSampleRate:channelLayout:", 48000.0, held);
    id bus = auv3::busAt(auv3::send<id>(unit, buses), 0);
    id error = nil;
    const BOOL ok = f && bus && auv3::send<BOOL>(bus, "setFormat:error:", f, &error);
    if (bus) auv3::send<void>(bus, "setEnabled:", (BOOL) YES);
    auv3::release(f);
    auv3::release(held);
    return ok;
  }
  /** Both sides at this layout, and a block through it. */
  bool play(const Layout& layout, UInt32 channels) {
    auv3::send<void>(unit, "deallocateRenderResources");
    return format("inputBusses", layout) && format("outputBusses", layout) && block(channels);
  }
  bool block(UInt32 channels) {
    id error = nil;
    auv3::send<void>(unit, "setMaximumFramesToRender:", kFrames);
    if (!auv3::send<BOOL>(unit, "allocateRenderResourcesAndReturnError:", &error)) return false;
    void* renders = auv3::send<void*>(unit, "renderBlock");
    AudioTimeStamp t{};
    t.mFlags = kAudioTimeStampSampleTimeValid;
    t.mSampleTime = at;
    at += kFrames;
    AudioUnitRenderActionFlags flags = 0;
    Block io;
    g_roles.clear();
    return auv3::callBlock<int32_t>(renders, &flags, (const AudioTimeStamp*) &t, kFrames, (long) 0,
                                    io.list(channels), (void*) &pull) == noErr;
  }
};

static void testKind() {
  std::printf("── an AUv3 ──\n");
  Host host;
  check(host.unit != nil, "the unit is made");
  check(host.block(2) && heard({0, 1}), "stereo, as it is made");
}

#else

static OSStatus silence(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames,
                        AudioBufferList* io) {
  for (UInt32 c = 0; c < io->mNumberBuffers; ++c)
    std::memset((io->mBuffers + c)->mData, 0, frames * sizeof(float));
  return noErr;
}

constexpr UInt32 kIn = kAudioUnitScope_Input, kOut = kAudioUnitScope_Output;

struct Host {
  AudioUnit unit = nullptr;
  double at = 0.0;

  Host() {
    AudioComponentDescription desc{};
    desc.componentType = kAudioUnitType_Effect;
    desc.componentSubType = 'La2t';
    desc.componentManufacturer = 'Sonr';
    static const AudioComponent made = AudioComponentRegister(
        &desc, CFSTR("Sonorie: AU Layouts"), 0x10000, (AudioComponentFactoryFunction) SonoreAUFactory);
    AudioComponentInstanceNew(made, &unit);
    const AURenderCallbackStruct in{&silence, nullptr};
    AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kIn, 0, &in, sizeof(in));
  }
  ~Host() { AudioComponentInstanceDispose(unit); }
  bool width(UInt32 channels) {
    AudioStreamBasicDescription f;
    au::fillStreamFormat(&f, 48000.0, channels);
    return AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kIn, 0, &f, sizeof(f)) == noErr &&
           AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kOut, 0, &f, sizeof(f)) == noErr;
  }
  OSStatus set(UInt32 scope, const Layout& l) {
    return AudioUnitSetProperty(unit, kAudioUnitProperty_AudioChannelLayout, scope, 0, l.get(), l.size());
  }
  /** The layout it says it has: the whole of it, by the size it gave. */
  std::vector<UInt32> says(UInt32 scope) {
    UInt32 size = 0;
    Boolean writable = 0;
    if (AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_AudioChannelLayout, scope, 0, &size, &writable) != noErr)
      return {};
    std::vector<UInt32> held(size / sizeof(UInt32), 0);
    if (AudioUnitGetProperty(unit, kAudioUnitProperty_AudioChannelLayout, scope, 0, held.data(), &size) != noErr)
      return {};
    held.resize(size / sizeof(UInt32));
    return held;
  }
  bool play(const Layout& layout, UInt32 channels) {
    AudioUnitUninitialize(unit);
    return width(channels) && set(kIn, layout) == noErr && set(kOut, layout) == noErr && block(channels);
  }
  bool block(UInt32 channels) {
    if (AudioUnitInitialize(unit) != noErr) return false;
    AudioTimeStamp t{};
    t.mFlags = kAudioTimeStampSampleTimeValid;
    t.mSampleTime = at;
    at += kFrames;
    AudioUnitRenderActionFlags flags = 0;
    Block io;
    g_roles.clear();
    return AudioUnitRender(unit, &flags, &t, 0, kFrames, io.list(channels)) == noErr;
  }
};

static void testKind() {
  std::printf("── an Audio Unit ──\n");
  Host host;
  check(host.unit != nullptr, "the unit is made");
  check(host.block(2) && heard({0, 1}), "stereo, as it is made");
  AudioUnitUninitialize(host.unit);

  UInt32 size = 0;
  Boolean writable = 0;
  check(AudioUnitGetPropertyInfo(host.unit, kAudioUnitProperty_SupportedChannelLayoutTags, kOut, 0, &size,
                                 &writable) == noErr && size == 8 * sizeof(UInt32) && !writable,
        "it lists a layout for each width");
  std::vector<UInt32> tags(8, 0);
  AudioUnitGetProperty(host.unit, kAudioUnitProperty_SupportedChannelLayoutTags, kOut, 0, tags.data(), &size);
  bool each = true;
  for (UInt32 n = 1; n <= 8; ++n) each = each && (tags[n - 1] & 0xffffu) == n;
  check(each && tags[5] == k51A && tags[7] == k71C, "and they are those");
  check(AudioUnitGetPropertyInfo(host.unit, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Global, 0, &size,
                                 &writable) != noErr,
        "a layout is a bus's and not the unit's");

  host.width(6);
  check(host.says(kOut) == Layout(k51A).held && host.says(kIn) == Layout(k51A).held,
        "six channels are 5.1 before anybody says");
  check(host.set(kOut, Layout(kFilm)) == noErr && host.says(kOut) == Layout(kFilm).held &&
            host.says(kIn) == Layout(kFilm).held,
        "the host says otherwise, and is told so when it asks");
  check(host.set(kOut, Layout(k71C)) != noErr && host.says(kOut) == Layout(kFilm).held,
        "one of another width is refused");
  check(host.set(kOut, Layout({1, 2, 3, 4, 5, 5})) != noErr && host.set(kOut, Layout({1, 2, 3, 4, 5, 200})) != noErr,
        "and one with a speaker twice, or one nobody has a name for");
  {
    const Layout cut({1, 2, 3, 4, 5, 6});
    check(AudioUnitSetProperty(host.unit, kAudioUnitProperty_AudioChannelLayout, kOut, 0, cut.get(), 60) != noErr &&
              AudioUnitSetProperty(host.unit, kAudioUnitProperty_AudioChannelLayout, kOut, 0, cut.get(), 8) != noErr,
          "and one that is not all there");
  }
  check(host.block(6) && host.set(kOut, Layout(kFilm)) == noErr && host.set(kOut, Layout(k51A)) != noErr,
        "while it runs, only the one it has");
  AudioUnitUninitialize(host.unit);
  host.width(6);
  check(host.says(kOut) == Layout(kFilm).held, "the same width again keeps it");
  host.width(8);
  check(host.says(kOut) == Layout(k71C).held, "and another does not");
  host.width(2);
  constexpr UInt32 kHeadphones = (102u << 16) | 2;
  check(host.set(kOut, Layout(kHeadphones)) == noErr && host.block(2) && heard({0, 1}),
        "headphones are left and right");

  std::printf("-- in this SDK's own host --\n");
  host::PluginDescription d;
  d.format = "AudioUnit";
  d.id = "aufx:La2t:Sonr";
  std::string error;
  const auto hosted = host::loadAudioUnit(d, &error);
  check(hosted != nullptr, "it is opened");
  if (!hosted) {
    std::printf("       (%s)\n", error.c_str());
    return;
  }
  const auto hears = [&](uint32_t channels, std::initializer_list<int> want) {
    if (!hosted->prepare(48000.0, kFrames, channels)) return false;
    Block io;
    float* at[8];
    for (int c = 0; c < 8; ++c) at[c] = io.samples[c];
    AudioBlock<float> block(at, channels, kFrames);
    g_roles.clear();
    hosted->process(block, nullptr);
    return heard(want);
  };
  check(hears(2, {0, 1}) && hears(6, {0, 1, 2, 3, 4, 5}) && hears(7, {0, 1, 2, 3, 4, 5, 8}),
        "stereo, 5.1 and 6.1");
  check(hears(8, {0, 1, 2, 3, 4, 5, 9, 10}), "and 7.1 with the back before the sides, as a WAV has it");
}

#endif

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
#if SONORE_BUILD_AUV3
  id pool = auv3::send<id>(auv3::send<id>(auv3::classNamed("NSAutoreleasePool"), "alloc"), "init");
#endif
  testKind();
  std::printf("-- what the DSP is told --\n");
  {
    Host host;
    check(host.play(Layout(k51A), 6) && heard({0, 1, 2, 3, 4, 5}), "5.1, as a WAV has it");
    check(host.play(Layout(k51D), 6) && heard({2, 0, 1, 4, 5, 3}), "5.1 with the centre first");
    check(host.play(Layout(kFilm), 6) && heard({0, 2, 1, 4, 5, 3}), "5.1 as a mixing desk has it");
    check(host.play(Layout(k71C), 8) && heard({0, 1, 2, 3, 9, 10, 4, 5}),
          "7.1: the pair at the sides, and then the pair behind");
    check(host.play(Layout(k71A), 8) && heard({0, 1, 2, 3, 4, 5, 6, 7}), "7.1 with five in front");
    check(host.play(Layout({1, 2, 5, 6, 3, 4}), 6) && heard({0, 1, 4, 5, 2, 3}), "one that lists its speakers");
    check(host.play(Layout((108u << 16) | 4), 4) && heard({0, 1, 4, 5}), "quadraphonic");
    check(host.play(Layout((100u << 16) | 1), 1) && heard({2}), "and mono");
  }
#if SONORE_BUILD_AUV3
  auv3::send<void>(pool, "drain");
#endif
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
