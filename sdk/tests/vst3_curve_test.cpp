// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: automation in VST3 is a drawing, and a plugin that asks for it
// by the sample (PluginDescriptor::automationGranularity) plays what is drawn.
//
// A host sends the points and VST3 joins them with straight lines, the first
// one to where the parameter was. REAPER sends a fade as `0=0.1000 511=0.1169`
// and nothing between, and the wrapper went by the points: a fade was one step
// a block, 85 ms apart in a bounce of 4096 frames.
//
// The wrapper compiled into the test, driven through the C API, with a DSP
// that writes down the value each frame was played with.
#define SONORE_BUILD_VST3 1
#define SONORE_NUM_PARAMS 3

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

#include <sonore/dsp.h>

static std::vector<float> g_played[SONORE_NUM_PARAMS]; // by parameter, frame by frame
static size_t g_calls = 0, g_shortest = 0;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& io, const float* params) {
    for (int p = 0; p < SONORE_NUM_PARAMS; ++p) g_played[p].insert(g_played[p].end(), io.getNumSamples(), params[p]);
    g_shortest = g_calls++ == 0 ? io.getNumSamples() : (std::min)(g_shortest, io.getNumSamples());
  }
};

#include <sonore/plugin.h>

static constexpr int kFrames = 16;
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"x", "X", "", 0.0f, 1.0f, 0.1f, 0}, {"y", "Y", "", 0.0f, 1.0f, 0.5f, 0},
    {"choice", "Choice", "", 0.0f, 5.0f, 0.0f, 6}};
static sonore::PluginDescriptor makeDesc() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.vst3curve";
  d.name = "Sonore VST3 Curve Probe";
  d.vendor = "Sonorie";
  d.version = "1.0.0";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.automationGranularity = kFrames;
  return d;
}
static const sonore::PluginDescriptor kDesc = makeDesc();

#include <sonore/clap_wrapper.h>
#include <sonore/vst3_wrapper.h>

static int g_checks = 0;
static int g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

namespace {
using Points = std::vector<std::pair<int, double>>;

Steinberg_tresult SMTG_STDMETHODCALLTYPE noInterface(void*, const Steinberg_TUID, void** obj) {
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
Steinberg_uint32 SMTG_STDMETHODCALLTYPE oneRef(void*) { return 1; }

struct Queue {
  Steinberg_Vst_IParamValueQueueVtbl* lpVtbl;
  Steinberg_Vst_ParamID id;
  Points points;
};
Steinberg_Vst_ParamID SMTG_STDMETHODCALLTYPE queueId(void* self) { return static_cast<Queue*>(self)->id; }
Steinberg_int32 SMTG_STDMETHODCALLTYPE queueCount(void* self) {
  return (Steinberg_int32) static_cast<Queue*>(self)->points.size();
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE queueGet(void* self, Steinberg_int32 i, Steinberg_int32* offset,
                                                  Steinberg_Vst_ParamValue* value) {
  const Points& points = static_cast<Queue*>(self)->points;
  if (i < 0 || i >= (Steinberg_int32) points.size()) return Steinberg_kInvalidArgument;
  *offset = points[(size_t) i].first;
  *value = points[(size_t) i].second;
  return Steinberg_kResultOk;
}
Steinberg_tresult SMTG_STDMETHODCALLTYPE queueAdd(void*, Steinberg_int32, Steinberg_Vst_ParamValue,
                                                  Steinberg_int32*) {
  return Steinberg_kResultFalse;
}
Steinberg_Vst_IParamValueQueueVtbl kQueueVtbl = {noInterface, oneRef,   oneRef,  queueId,
                                                 queueCount,  queueGet, queueAdd};
std::vector<Queue> g_queues;
Steinberg_int32 SMTG_STDMETHODCALLTYPE changesCount(void*) { return (Steinberg_int32) g_queues.size(); }
Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE changesGet(void*, Steinberg_int32 i) {
  return reinterpret_cast<Steinberg_Vst_IParamValueQueue*>(&g_queues[(size_t) i]);
}
Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE changesAdd(void*, const Steinberg_Vst_ParamID*,
                                                                  Steinberg_int32*) {
  return nullptr;
}
Steinberg_Vst_IParameterChangesVtbl kChangesVtbl = {noInterface,  oneRef,     oneRef,
                                                    changesCount, changesGet, changesAdd};
struct Changes {
  Steinberg_Vst_IParameterChangesVtbl* lpVtbl = &kChangesVtbl;
} g_changes;

Steinberg_Vst_IAudioProcessor* g_processor = nullptr;

/** One block, and what each frame of it was played with. */
const std::vector<float>& run(int frames, const Points& x, const Points& y = {}, const Points& choice = {}) {
  static std::vector<float> l(4096), r(4096);
  float* ch[2] = {l.data(), r.data()};
  Steinberg_Vst_AudioBusBuffers bus{};
  bus.numChannels = 2;
  bus.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = ch;
  g_queues.clear();
  if (!x.empty()) g_queues.push_back({&kQueueVtbl, 0, x});
  if (!y.empty()) g_queues.push_back({&kQueueVtbl, 1, y});
  if (!choice.empty()) g_queues.push_back({&kQueueVtbl, 2, choice});
  Steinberg_Vst_ProcessData data{};
  data.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  data.numSamples = frames;
  data.numInputs = data.numOutputs = 1;
  data.inputs = data.outputs = &bus;
  data.inputParameterChanges = reinterpret_cast<Steinberg_Vst_IParameterChanges*>(&g_changes);
  for (auto& p : g_played) p.clear();
  g_calls = g_shortest = 0;
  g_processor->lpVtbl->process(g_processor, &data);
  return g_played[0];
}

/** Whether each frame was played with what is drawn there, or with what is
 *  drawn up to kFrames - 1 later: early by that much and never late. */
template <typename Drawn>
bool follows(const std::vector<float>& played, Drawn drawn) {
  for (size_t i = 0; i < played.size(); ++i) {
    double low = drawn((int) i), high = low;
    for (int k = 1; k < kFrames && i + (size_t) k < played.size(); ++k) {
      low = (std::min)(low, (double) drawn((int) i + k));
      high = (std::max)(high, (double) drawn((int) i + k));
    }
    if (played[i] < low - 1e-5 || played[i] > high + 1e-5) {
      std::printf("       frame %d is %g, and not %g to %g\n", (int) i, played[i], low, high);
      return false;
    }
  }
  return !played.empty();
}
double line(int i, int x0, double y0, int x1, double y1) { return y0 + (y1 - y0) * (i - x0) / (double) (x1 - x0); }
} // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("── VST3 automation, as it is drawn ──\n");
  sonore::vst3::Plugin* plugin = sonore::vst3::createPlugin();
  auto* component = reinterpret_cast<Steinberg_Vst_IComponent*>(&plugin->component);
  void* processor = nullptr;
  check(component->lpVtbl->queryInterface(component, Steinberg_Vst_IAudioProcessor_iid, &processor) ==
            Steinberg_kResultOk && processor,
        "it is made, and processes");
  if (!processor) return 1;
  g_processor = static_cast<Steinberg_Vst_IAudioProcessor*>(processor);
  component->lpVtbl->initialize(component, nullptr);
  Steinberg_Vst_ProcessSetup setup{};
  setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  setup.maxSamplesPerBlock = 4096;
  setup.sampleRate = 48000.0;
  g_processor->lpVtbl->setupProcessing(g_processor, &setup);
  component->lpVtbl->setActive(component, 1);
  run(512, {{0, 0.1}});

  check(follows(run(512, {{0, 0.1}, {511, 0.4}}), [](int i) { return line(i, 0, 0.1, 511, 0.4); }),
        "a fade sent as its two ends is played along the line between them");
  check(g_calls <= 512 / kFrames && g_shortest >= (size_t) kFrames, "in pieces no shorter than it asked for");
  check(follows(run(512, {{511, 0.7}}), [](int i) { return line(i, 0, 0.4, 511, 0.7); }),
        "one that goes on, sent as its end alone, starts where the last block left it");
  check(follows(run(512, {{0, 0.7}, {80, 0.8}, {511, 0.2}}),
                [](int i) { return i < 80 ? line(i, 0, 0.7, 80, 0.8) : line(i, 80, 0.8, 511, 0.2); }),
        "and turns where it turns");
  run(512, {{0, 0.2}, {511, 0.2}});
  check(g_calls == 1, "a flat lane is one block");
  // REAPER's own way with a step: no point on the frame before it.
  const std::vector<float> step = run(512, {{0, 0.2}, {80, 0.9}, {511, 0.9}});
  check(std::fabs(step[79] - 0.2f) < 1e-5f && std::fabs(step[80] - 0.9f) < 1e-5f &&
            std::fabs(step[0] - 0.2f) < 1e-5f && g_calls == 2,
        "a step is a step, on its frame, from a host that names the old value at 0");
  const std::vector<float> exact = run(512, {{99, 0.9}, {100, 0.3}});
  check(std::fabs(exact[99] - 0.9f) < 1e-5f && std::fabs(exact[100] - 0.3f) < 1e-5f && g_calls == 2,
        "and from one that names it on the frame before");
  const std::vector<float> alone = run(512, {{200, 0.6}});
  check(std::fabs(alone[199] - 0.3f) < 1e-5f && std::fabs(alone[200] - 0.6f) < 1e-5f, "or not at all");
  run(512, {{0, 0.6}, {511, 0.1}}, {{0, 0.5}, {300, 1.0}, {511, 1.0}});
  const std::vector<float> other = g_played[1];
  check(follows(g_played[0], [](int i) { return line(i, 0, 0.6, 511, 0.1); }) &&
            follows(other, [](int i) { return i < 300 ? 0.5 : 1.0; }),
        "a fade and a step of another parameter are each their own");
  run(512, {});
  check(g_calls == 1 && std::fabs(g_played[0][0] - 0.1f) < 1e-5f && std::fabs(g_played[1][0] - 1.0f) < 1e-5f,
        "and both stay where they arrived");

  // A host's number for a choice is not the one the choice reads back as.
  run(512, {}, {}, {{0, 0.31}});
  const float chosen = g_played[2][0];
  run(512, {}, {}, {{99, 0.31}, {100, 0.8}});
  check(g_calls == 2 && g_played[2][99] == chosen && g_played[2][100] == 4.0f && chosen != 4.0f,
        "a choice said again where it stands has not moved");

  // One second of the same fade, in blocks of 64 and in blocks of 4096.
  const auto bounce = [&](int frames) {
    std::vector<float> all;
    for (int at = 0; at < 49152; at += frames) {
      const std::vector<float> got = run(frames, {{0, at / 49152.0}, {frames - 1, (at + frames - 1) / 49152.0}});
      all.insert(all.end(), got.begin(), got.end());
    }
    return all;
  };
  run(512, {{0, 0.0}});
  const std::vector<float> live = bounce(64);
  run(512, {{0, 0.0}});
  const std::vector<float> bounced = bounce(4096);
  double apart = 0.0;
  for (size_t i = 0; i < live.size() && i < bounced.size(); ++i)
    apart = (std::max)(apart, (double) std::fabs(live[i] - bounced[i]));
  std::printf("  ---- 64 frames and 4096: at most %.5f apart ----\n", apart);
  check(live.size() == bounced.size() && apart <= (double) kFrames / 49152.0 + 1e-5,
        "a fade is the same at 64 frames as at 4096");

  component->lpVtbl->setActive(component, 0);
  component->lpVtbl->terminate(component);
  g_processor->lpVtbl->release(g_processor);
  component->lpVtbl->release(component);
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
