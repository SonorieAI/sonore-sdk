// SPDX-License-Identifier: Apache-2.0
// What a DSP is told its channels ARE, in VST3.
//
// The host proposes an arrangement, a set of speakers; the DSP gets a role for
// each channel, in ProcessContext. Nothing looked at the second half. The width
// was right and the audio was right, so a plugin that treats every channel
// alike cannot show it, and every example does. This one writes down what it
// was handed.
#include <sonore/channel_matrix.h>
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <string>
#include <vector>

static std::vector<int> g_roles;
static bool g_keyInUse = false, g_keyThere = false;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  template <typename Context>
  void note(Context& ctx) {
    g_roles.clear();
    for (size_t c = 0; c < ctx.main.getNumChannels(); ++c)
      g_roles.push_back((int) ctx.roleOf(c));
    g_keyInUse = ctx.sidechainActive;
    g_keyThere = ctx.sidechain.getNumChannels() == 2 &&
                 ctx.sidechain.getNumSamples() == ctx.getNumSamples();
  }
  void process(sonore::ProcessContext& ctx, const float*) { note(ctx); }
  void process(sonore::ProcessContextT<double>& ctx, const float*) { note(ctx); }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
// Characters of three bytes. VST3 has 63 bytes for a name, and a letter in front
// of thirty of them puts the end of that inside one.
#define TEN_KANA "\xE3\x82\xB3\xE3\x83\xBC\xE3\x83\xA9\xE3\x82\xB9\xE3\x82\xB3\xE3\x83\xBC\xE3\x83\xA9\xE3\x82\xB9\xE3\x82\xB3\xE3\x83\xBC"
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.layouts", "L" TEN_KANA TEN_KANA TEN_KANA, "S" TEN_KANA TEN_KANA TEN_KANA, "1.0.0",
    "Writes down which speaker each channel is.", "https://sonorie.com",
    false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility", nullptr, nullptr,
    1, 8, // any width
};

#define SONORE_BUILD_VST3
#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

int main() {
  using namespace sonore;
  std::printf("── what a DSP is told its channels are ──\n");

  Steinberg_IPluginFactory* factory = GetPluginFactory();
  Steinberg_PClassInfo info{};
  factory->lpVtbl->getClassInfo(factory, 0, &info);
  Steinberg_Vst_IComponent* component = nullptr;
  factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                  (Steinberg_FIDString) Steinberg_Vst_IComponent_iid,
                                  (void**) &component);
  Steinberg_Vst_IAudioProcessor* processor = nullptr;
  if (component) {
    component->lpVtbl->initialize(component, nullptr);
    component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid,
                                      (void**) &processor);
  }
  check(processor != nullptr, "the plugin is created");
  if (!processor) return 1;

  {
    Steinberg_PFactoryInfo maker{};
    Steinberg_PClassInfo2 more{};
    Steinberg_IPluginFactory2* second = nullptr;
    factory->lpVtbl->getFactoryInfo(factory, &maker);
    factory->lpVtbl->queryInterface(factory, Steinberg_IPluginFactory2_iid, (void**) &second);
    if (second) second->lpVtbl->getClassInfo2(second, 0, &more);
    const std::string kana = TEN_KANA TEN_KANA, name = "L" + kana, vendor = "S" + kana;
    check(name == info.name && name == more.name && vendor == maker.vendor && vendor == more.vendor,
          "a name too long for the factory ends on a whole character");
    if (second) second->lpVtbl->release(second);
  }

  // One block in the arrangement given, at either precision, and what it heard.
  std::vector<float> narrow(64);
  std::vector<double> wide(64);
  const auto rolesFor = [&](Steinberg_Vst_SpeakerArrangement arrangement, bool doubles) {
    g_roles.clear();
    component->lpVtbl->setActive(component, 0);
    Steinberg_Vst_SpeakerArrangement in[2] = {arrangement, Steinberg_Vst_SpeakerArr_kStereo};
    if (processor->lpVtbl->setBusArrangements(processor, in, 1, &arrangement, 1) !=
        Steinberg_kResultOk)
      return std::vector<int>();
    Steinberg_Vst_ProcessSetup setup{};
    setup.symbolicSampleSize = doubles ? Steinberg_Vst_SymbolicSampleSizes_kSample64
                                       : Steinberg_Vst_SymbolicSampleSizes_kSample32;
    setup.maxSamplesPerBlock = 64;
    setup.sampleRate = 48000.0;
    processor->lpVtbl->setupProcessing(processor, &setup);
    component->lpVtbl->setActive(component, 1);
    float* f[8];
    double* d[8];
    for (int c = 0; c < 8; ++c) f[c] = narrow.data(), d[c] = wide.data();
    Steinberg_Vst_AudioBusBuffers bus{};
    bus.numChannels = (Steinberg_int32) vst3::speakerCount(arrangement);
    if (doubles) bus.Steinberg_Vst_AudioBusBuffers_channelBuffers64 = d;
    else bus.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = f;
    Steinberg_Vst_ProcessData data{};
    data.symbolicSampleSize = setup.symbolicSampleSize;
    data.numSamples = 64;
    Steinberg_Vst_AudioBusBuffers inputs[2] = {bus, {}}; // nothing in the sidechain
    data.numInputs = 1;
    data.numOutputs = 1;
    data.inputs = inputs;
    data.outputs = &bus;
    processor->lpVtbl->process(processor, &data);
    return g_roles;
  };
  const auto both = [&](Steinberg_Vst_SpeakerArrangement arrangement,
                        const std::vector<int>& expected) {
    return rolesFor(arrangement, false) == expected && rolesFor(arrangement, true) == expected;
  };

  check(both(Steinberg_Vst_SpeakerArr_kMono, {kChannelFC}),
        "a mono track is a centre, not a speaker above the right shoulder");
  check(both(Steinberg_Vst_kSpeakerC, {kChannelFC}), "and so is a centre speaker by itself");
  check(both(Steinberg_Vst_SpeakerArr_kStereo, {kChannelFL, kChannelFR}), "stereo is a pair");
  check(both(Steinberg_Vst_SpeakerArr_k51, {kChannelFL, kChannelFR, kChannelFC, kChannelLFE,
                                            kChannelBL, kChannelBR}),
        "5.1 has its LFE fourth");
  check(both(Steinberg_Vst_SpeakerArr_k71Music,
             {kChannelFL, kChannelFR, kChannelFC, kChannelLFE, kChannelBL, kChannelBR,
              kChannelSL, kChannelSR}),
        "7.1 has sides");
  check(both(Steinberg_Vst_SpeakerArr_k71CineFullFront,
             {kChannelFL, kChannelFR, kChannelFC, kChannelLFE, kChannelBL, kChannelBR,
              kChannelFLC, kChannelFRC}),
        "and the other 7.1 has fronts instead");
  check(both(Steinberg_Vst_SpeakerArr_k51_2_TS,
             {kChannelFL, kChannelFR, kChannelFC, kChannelLFE, kChannelBL, kChannelBR,
              kChannelTSL, kChannelTSR}),
        "the two at the sides overhead are where VST3 puts them");
  check(both(Steinberg_Vst_SpeakerArr_kAmbi1stOrderACN,
             {kChannelUnknown, kChannelUnknown, kChannelUnknown, kChannelUnknown}),
        "ambisonics is no speaker at all");

  // What it was for. The SDK's own matrix, spreading a mono track to a pair.
  {
    const std::vector<int> mono = rolesFor(Steinberg_Vst_SpeakerArr_kMono, false);
    const uint8_t from[1] = {(uint8_t) (mono.empty() ? 255 : mono[0])};
    const uint8_t to[2] = {kChannelFL, kChannelFR};
    ChannelMatrix matrix;
    matrix.buildFromRoles(from, 1, to, 2);
    check(matrix.routeGain(0, 0) > 0.5f && matrix.routeGain(0, 1) > 0.5f,
          "so a mono track spread to stereo comes out of both sides");

    const std::vector<int> tall = rolesFor(Steinberg_Vst_SpeakerArr_k51_2_TS, false);
    uint8_t eight[8] = {};
    for (size_t i = 0; i < tall.size() && i < 8; ++i) eight[i] = (uint8_t) tall[i];
    matrix.buildFromRoles(eight, 8, to, 2);
    check(matrix.routeGain(6, 0) > 0.5f && matrix.routeGain(6, 1) == 0.0f &&
              matrix.routeGain(7, 1) > 0.5f && matrix.routeGain(7, 0) == 0.0f,
          "and the overhead pair folds down a side each");

    const uint8_t field[4] = {kChannelUnknown, kChannelUnknown, kChannelUnknown, kChannelUnknown};
    matrix.buildFromRoles(field, 4, field, 4);
    bool straight = true;
    for (size_t o = 0; o < 4; ++o)
      for (size_t i = 0; i < 4; ++i)
        straight = straight && matrix.routeGain(i, o) == (o == i ? 1.0f : 0.0f);
    check(straight, "channels with no name go straight through to their own places");
    matrix.buildFromRoles(field, 4, to, 2);
    check(matrix.routeGain(0, 0) == 0.0f && matrix.routeGain(3, 1) == 0.0f,
          "and are not guessed at when there is no such place");
  }

  // And what a host is told before it has said anything.
  Steinberg_Vst_IComponent* fresh = nullptr;
  factory->lpVtbl->createInstance(factory, (Steinberg_FIDString) info.cid,
                                  (Steinberg_FIDString) Steinberg_Vst_IComponent_iid,
                                  (void**) &fresh);
  check(vst3::defaultArrangementFor(1) == Steinberg_Vst_SpeakerArr_kMono &&
            vst3::defaultArrangementFor(2) == Steinberg_Vst_SpeakerArr_kStereo &&
            vst3::defaultArrangementFor(6) == Steinberg_Vst_SpeakerArr_k51,
        "a mono bus is offered as mono");
  if (fresh) fresh->lpVtbl->release(fresh);

  component->lpVtbl->setActive(component, 0);
  component->lpVtbl->terminate(component);
  processor->lpVtbl->release(processor);
  component->lpVtbl->release(component);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE VST3 LAYOUT TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
