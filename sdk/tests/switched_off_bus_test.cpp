// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a bus the host has switched off, in CLAP and in VST3, in 32
// bits and in 64.
//
// Such a bus still arrives with its channel count, and often with its array
// of channels too, every entry of which is null. The wrappers looked at the
// array alone: a multi-output plugin had its aux channels handed on as null
// and wrote to them, the wrapper itself cleared a main output that was not
// there, and either took the host down at the first block. An input without
// buffers was skipped instead, and the DSP played whatever the host's output
// buffer still held.
//
// The probe below adds a constant to its main input and copies the sidechain
// to its aux output. It counts every promise of ProcessContext it finds
// broken: a channel that is null, a sidechain that is not a whole block.
#define SONORE_BUILD_VST3 1
#define SONORE_NUM_PARAMS 1

#include <cstdio>
#include <cstring>
#include <vector>

#include <sonore/dsp.h>

static int g_broken = 0, g_blocks = 0;
static size_t g_mainWidth = 0, g_auxWidth = 0;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  /** Never called: declaring it is what asks for a sidechain bus. */
  void process(sonore::AudioBlock<float>&, sonore::AudioBlock<float>&, const float*) { ++g_broken; }
  template <typename Sample>
  void process(sonore::ProcessContextT<Sample>& ctx, const float*) {
    ++g_blocks;
    const size_t n = ctx.getNumSamples();
    g_mainWidth = ctx.main.getNumChannels();
    g_auxWidth = ctx.aux[0].getNumChannels();
    if (ctx.sidechain.getNumChannels() != 2 || ctx.sidechain.getNumSamples() != n) ++g_broken;
    for (size_t c = 0; c < g_mainWidth; ++c) {
      Sample* row = ctx.main.getChannelPointer(c);
      if (!row) ++g_broken;
      else for (size_t i = 0; i < n; ++i) row[i] += (Sample) 0.25;
    }
    for (size_t c = 0; c < g_auxWidth; ++c) {
      Sample* row = ctx.aux[0].getChannelPointer(c);
      const Sample* key = ctx.sidechain.getChannelPointer(c);
      if (!row || !key) ++g_broken;
      else for (size_t i = 0; i < n; ++i) row[i] = key[i];
    }
  }
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"x", "X", "", 0.0f, 1.0f, 0.0f, 0}};
static const sonore::AuxBusInfo kAux[] = {{"Second", 2}};
static sonore::PluginDescriptor makeDesc() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.switchedoff";
  d.name = "Sonore Switched-off Bus Probe";
  d.vendor = "Sonorie";
  d.version = "1.0.0";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.auxOutputs = kAux;
  d.numAuxOutputs = 1;
  return d;
}
static const sonore::PluginDescriptor kDesc = makeDesc();

#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

constexpr uint32_t kFrames = 128;

/** The four buses of a block and which channels of them are there. */
template <typename Sample>
struct Buses {
  std::vector<Sample> store[4][2];
  Sample* rows[4][2];
  uint32_t channels[4] = {2, 2, 2, 2};
  enum { In, Key, Out, Aux };
  Buses() {
    // The inputs a level each, the outputs what a host left in them.
    const Sample level[4] = {(Sample) 0.5, (Sample) 0.125, (Sample) 77, (Sample) 77};
    for (int b = 0; b < 4; ++b)
      for (int c = 0; c < 2; ++c) {
        store[b][c].assign(kFrames, level[b]);
        rows[b][c] = store[b][c].data();
      }
  }
  Buses& off(int bus) { rows[bus][0] = rows[bus][1] = nullptr; return *this; }
  /** What every frame of channel `c` of `bus` holds; -1 when they differ. */
  double level(int bus, int c = 0) const {
    for (Sample s : store[bus][c]) if (s != store[bus][c][0]) return -1.0;
    return (double) store[bus][c][0];
  }
};

template <typename Sample>
static void playClap(Buses<Sample>& b) {
  static const clap_plugin_t* plugin = [] {
    static const clap_host_t host = {CLAP_VERSION_INIT, nullptr, "com.sonorie.test", "Sonorie", "", "1.0",
                                     [](const clap_host_t*, const char*) -> const void* { return nullptr; },
                                     [](const clap_host_t*) {}, [](const clap_host_t*) {}, [](const clap_host_t*) {}};
    clap_entry.init("");
    auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
    const clap_plugin_t* p = factory->create_plugin(factory, &host, kDesc.id);
    p->init(p);
    p->activate(p, 48000.0, 1, kFrames);
    p->start_processing(p);
    return p;
  }();
  clap_audio_buffer_t bus[4]{};
  for (int i = 0; i < 4; ++i) {
    bus[i].channel_count = b.channels[i];
    if constexpr (sizeof(Sample) == 4) bus[i].data32 = b.rows[i];
    else bus[i].data64 = b.rows[i];
  }
  clap_process_t block{};
  block.frames_count = kFrames;
  block.audio_inputs = &bus[0];
  block.audio_inputs_count = 2;
  block.audio_outputs = &bus[2];
  block.audio_outputs_count = 2;
  plugin->process(plugin, &block);
}

template <typename Sample>
static void playVst3(Buses<Sample>& b) {
  static Steinberg_Vst_IAudioProcessor* processor = [] {
    auto* plugin = sonore::vst3::createPlugin();
    auto* component = reinterpret_cast<Steinberg_Vst_IComponent*>(&plugin->component);
    component->lpVtbl->initialize(component, nullptr);
    Steinberg_Vst_IAudioProcessor* p = nullptr;
    component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid, (void**) &p);
    Steinberg_Vst_ProcessSetup setup{};
    setup.maxSamplesPerBlock = (Steinberg_int32) kFrames;
    setup.sampleRate = 48000.0;
    p->lpVtbl->setupProcessing(p, &setup);
    component->lpVtbl->setActive(component, 1);
    p->lpVtbl->setProcessing(p, 1);
    return p;
  }();
  Steinberg_Vst_AudioBusBuffers bus[4]{};
  for (int i = 0; i < 4; ++i) {
    bus[i].numChannels = (Steinberg_int32) b.channels[i];
    if constexpr (sizeof(Sample) == 4) bus[i].Steinberg_Vst_AudioBusBuffers_channelBuffers32 = b.rows[i];
    else bus[i].Steinberg_Vst_AudioBusBuffers_channelBuffers64 = b.rows[i];
  }
  Steinberg_Vst_ProcessData data{};
  data.symbolicSampleSize = sizeof(Sample) == 4 ? Steinberg_Vst_SymbolicSampleSizes_kSample32
                                                : Steinberg_Vst_SymbolicSampleSizes_kSample64;
  data.numSamples = (Steinberg_int32) kFrames;
  data.numInputs = data.numOutputs = 2;
  data.inputs = &bus[0];
  data.outputs = &bus[2];
  processor->lpVtbl->process(processor, &data);
}

template <typename Sample>
static void grade(const char* format, void (*play)(Buses<Sample>&)) {
  using B = Buses<Sample>;
  const std::string in = std::string(format) + (sizeof(Sample) == 4 ? ", 32 bits: " : ", 64 bits: ");
  g_broken = g_blocks = 0;
  {
    B b;
    play(b);
    check(b.level(B::Out) == 0.75 && b.level(B::Aux) == 0.125 && g_mainWidth == 2 && g_auxWidth == 2,
          in + "with every bus on, each is heard");
  }
  {
    B b;
    play(b.off(B::Aux));
    check(b.level(B::Out) == 0.75 && g_auxWidth == 0, in + "an aux output switched off is zero wide");
  }
  {
    B b;
    b.rows[B::Aux][1] = nullptr;
    play(b);
    check(g_auxWidth == 0 && b.level(B::Aux) == 0.0, in + "...and one with half its channels too, the other half silent");
  }
  {
    B b;
    play(b.off(B::Key));
    check(b.level(B::Out) == 0.75 && b.level(B::Aux) == 0.0, in + "a sidechain switched off is silence");
  }
  {
    B b;
    b.rows[B::Key][1] = nullptr;
    play(b);
    check(b.level(B::Aux, 0) == 0.125 && b.level(B::Aux, 1) == 0.0, in + "...and so is the half of one that is missing");
  }
  {
    B b;
    play(b.off(B::In));
    check(b.level(B::Out) == 0.25, in + "a main input switched off is silence, not what the output held");
  }
  {
    B b;
    play(b.off(B::Out));
    check(b.level(B::Aux) == 0.125 && g_mainWidth == 2, in + "with the main output switched off, the aux one plays on");
  }
  {
    B b;
    b.channels[B::Out] = 0;
    play(b.off(B::Out));
    check(b.level(B::Aux) == 0.125 && g_mainWidth == 2, in + "...also when it says it has no channels");
  }
  {
    B b;
    b.rows[B::Out][1] = nullptr;
    play(b);
    check(b.level(B::Out) == 0.75, in + "and half a main output plays in the half that is there");
  }
  check(g_broken == 0 && g_blocks == 9, in + "the DSP was given every block, and never a channel that is not there");
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── buses the host has switched off ──\n");
  grade<float>("CLAP", playClap<float>);
  grade<double>("CLAP", playClap<double>);
  grade<float>("VST3", playVst3<float>);
  grade<double>("VST3", playVst3<double>);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE SWITCHED-OFF BUSES PASSED\n");
  return g_failures == 0 ? 0 : 1;
}
