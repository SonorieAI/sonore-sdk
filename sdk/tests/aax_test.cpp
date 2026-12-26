// SPDX-License-Identifier: Apache-2.0
// The AAX wrapper's data model, driven as Pro Tools drives it: through Avid's
// own library, with a host here that holds each edit back until the test hands
// it over, because Pro Tools answers an edit when it gets to it. Built only
// where SONORE_AAX_SDK_ROOT points at Avid's SDK, which is not in this
// repository. What Pro Tools itself does with a plugin is not tested here.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>& block, const float* params) {
    for (size_t c = 0; c < block.getNumChannels(); ++c)
      for (size_t i = 0; i < block.getNumSamples(); ++i) block.getChannelPointer(c)[i] *= params[0];
  }
};

#define SONORE_NUM_PARAMS 3
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "", 0.0f, 1.0f, 1.0f, 0},
    {"freq", "Frequency", "Hz", 20.0f, 20000.0f, 1000.0f, 0},
    {"mode", "Mode", "", 0.0f, 3.0f, 0.0f, 4},
};
static const float kQuiet[SONORE_NUM_PARAMS] = {0.25f, 400.0f, 2.0f};
static const sonore::Preset kPresetTable[] = {{"Quiet", kQuiet, SONORE_NUM_PARAMS}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.aax";
  d.name = "AAX Test";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.presets = kPresetTable;
  d.numPresets = 1;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/aax_wrapper.h>

#include <AAX_IACFAutomationDelegate.h>
#include <AAX_IACFController.h>
#include <AAX_UIDs.h>

namespace {
int g_failures = 0, g_checks = 0;
void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  ++g_checks;
  if (!ok) ++g_failures;
}
bool near2(double a, double b) { return std::fabs(a - b) < 1e-3 * (1.0 + std::fabs(b)); }

struct Edit {
  std::string id;
  double value;
};

/** Pro Tools' half: takes the edits, and the calls a plugin makes at start. */
class Controller : public AAX_IACFController_V2 {
public:
  int32_t latency = -1;
  ACFMETHOD(QueryInterface)(const acfIID& iid, void** out) ACF_OVERRIDE;
  ACFMETHOD_(acfUInt32, AddRef)(void) ACF_OVERRIDE { return 2; }
  ACFMETHOD_(acfUInt32, Release)(void) ACF_OVERRIDE { return 1; }
  AAX_Result GetEffectID(AAX_IString*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetSampleRate(AAX_CSampleRate* rate) const override { *rate = 48000.0f; return AAX_SUCCESS; }
  AAX_Result GetInputStemFormat(AAX_EStemFormat* f) const override { *f = AAX_eStemFormat_Stereo; return AAX_SUCCESS; }
  AAX_Result GetOutputStemFormat(AAX_EStemFormat* f) const override { *f = AAX_eStemFormat_Stereo; return AAX_SUCCESS; }
  AAX_Result GetSignalLatency(int32_t* s) const override { *s = latency; return AAX_SUCCESS; }
  AAX_Result GetCycleCount(AAX_EProperty, AAX_CPropertyValue*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetTODLocation(AAX_CTimeOfDay*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result SetSignalLatency(int32_t s) override { latency = s; return AAX_SUCCESS; }
  AAX_Result SetCycleCount(AAX_EProperty*, AAX_CPropertyValue*, int32_t) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result PostPacket(AAX_CFieldIndex, const void*, uint32_t) override { return AAX_SUCCESS; }
  AAX_Result GetCurrentMeterValue(AAX_CTypeID, float*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetMeterPeakValue(AAX_CTypeID, float*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result ClearMeterPeakValue(AAX_CTypeID) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetMeterClipped(AAX_CTypeID, AAX_CBoolean*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result ClearMeterClipped(AAX_CTypeID) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetMeterCount(uint32_t* n) const override { *n = 0; return AAX_SUCCESS; }
  AAX_Result GetNextMIDIPacket(AAX_CFieldIndex*, AAX_CMidiPacket*) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result SendNotification(AAX_CTypeID, const void*, uint32_t) override { return AAX_SUCCESS; }
  AAX_Result GetHybridSignalLatency(int32_t*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetCurrentAutomationTimestamp(AAX_CTransportCounter*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetHostName(AAX_IString* name) const override { name->Set("Pro Tools"); return AAX_SUCCESS; }
};

class Automation : public AAX_IACFAutomationDelegate {
public:
  mutable std::vector<Edit> waiting; // posted and not handed back yet
  ACFMETHOD(QueryInterface)(const acfIID&, void** out) ACF_OVERRIDE { *out = nullptr; return ACF_E_NOINTERFACE; }
  ACFMETHOD_(acfUInt32, AddRef)(void) ACF_OVERRIDE { return 2; }
  ACFMETHOD_(acfUInt32, Release)(void) ACF_OVERRIDE { return 1; }
  AAX_Result RegisterParameter(AAX_CParamID) override { return AAX_SUCCESS; }
  AAX_Result UnregisterParameter(AAX_CParamID) override { return AAX_SUCCESS; }
  AAX_Result PostSetValueRequest(AAX_CParamID id, double v) const override {
    waiting.push_back({id, v});
    return AAX_SUCCESS;
  }
  AAX_Result PostCurrentValue(AAX_CParamID, double) const override { return AAX_SUCCESS; }
  AAX_Result PostTouchRequest(AAX_CParamID) override { return AAX_SUCCESS; }
  AAX_Result PostReleaseRequest(AAX_CParamID) override { return AAX_SUCCESS; }
  AAX_Result GetTouchState(AAX_CParamID, AAX_CBoolean* t) override { *t = false; return AAX_SUCCESS; }
};
Automation g_automation;
bool same(const acfIID& a, const acfIID& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

ACFMETHODIMP Controller::QueryInterface(const acfIID& iid, void** out) {
  *out = nullptr;
  if (same(iid, IID_IAAXAutomationDelegateV1)) *out = static_cast<AAX_IACFAutomationDelegate*>(&g_automation);
  else if (same(iid, IID_IAAXControllerV1)) *out = static_cast<AAX_IACFController*>(this);
  else if (same(iid, IID_IAAXControllerV2)) *out = static_cast<AAX_IACFController_V2*>(this);
  return *out ? ACF_OK : ACF_E_NOINTERFACE;
}

using sonore::aax::Effect;

/** The host hands back the oldest edit it holds. */
void handBackOne(Effect& e) {
  if (g_automation.waiting.empty()) return;
  const Edit edit = g_automation.waiting.front();
  g_automation.waiting.erase(g_automation.waiting.begin());
  e.UpdateParameterNormalizedValue(edit.id.c_str(), edit.value, AAX_eUpdateSource_Unspecified);
}
void handBackAll(Effect& e) {
  for (int i = 0; i < 100 && !g_automation.waiting.empty(); ++i) handBackOne(e);
}
/** A knob in the plugin's own window, as both editors turn it. */
void turn(Effect& e, int index, float plain) {
  e.shared.params[index] = plain;
  e.editByUser(index, plain);
}
/** What Pro Tools shows for it. */
double shownBy(Effect& e, int index) {
  double v = -1.0;
  e.GetParameterNormalizedValue(sonore::aax::paramId(index), &v);
  return sonore::toPlainValue(kDesc.params[index], v);
}
} // namespace

int main() {
  Controller controller;
  Effect e;
  check(e.Initialize(&controller) == AAX_SUCCESS, "the data model starts");
  int32_t count = 0;
  e.GetNumberOfParameters(&count);
  check(count == SONORE_NUM_PARAMS + 1, "every parameter and the master bypass are there");
  check(controller.latency == 0, "the latency is told");
  check(e.shared.hostInfo.name == "Pro Tools", "the host's name is read");

  std::printf("an edit in the plugin's window\n");
  turn(e, 1, 5000.0f);
  check(g_automation.waiting.size() == 1, "the host is told once");
  handBackAll(e);
  check(near2(e.shared.params[1], 5000.0) && near2(shownBy(e, 1), 5000.0), "and has it");

  std::printf("a drag the host answers late\n");
  turn(e, 0, 0.2f);
  turn(e, 0, 0.5f);
  turn(e, 0, 0.8f);
  bool stood = true;
  while (!g_automation.waiting.empty()) {
    handBackOne(e);
    stood = stood && near2(e.shared.params[0], 0.8);
  }
  check(stood, "the knob does not go back through the drag");
  check(near2(shownBy(e, 0), 0.8), "and the host ends where the user left it");

  std::printf("a preset chosen before the host has answered\n");
  turn(e, 0, 0.9f);
  sonore::clapwrap::loadPresetByIndex(&e.shared, 0);
  check(near2(e.shared.params[0], 0.25), "the preset is there");
  handBackAll(e);
  check(near2(e.shared.params[0], 0.25), "the late edit does not go over it");
  check(near2(shownBy(e, 0), 0.25), "and the host shows the preset's value");
  check(near2(e.shared.params[1], 400.0) && near2(shownBy(e, 1), 400.0) && near2(shownBy(e, 2), 2.0),
        "with the rest of the preset");

  std::printf("only what was edited is told as an edit\n");
  turn(e, 0, 0.6f);
  handBackAll(e);
  sonore::clapwrap::loadPresetByIndex(&e.shared, 0);
  check(g_automation.waiting.empty(), "a preset alone writes no automation");

  std::printf("the host's own values\n");
  e.UpdateParameterNormalizedValue("p0", 0.7, AAX_eUpdateSource_Unspecified);
  check(near2(e.shared.params[0], 0.7), "automation is followed");
  turn(e, 0, 0.3f);
  e.UpdateParameterNormalizedValue("p0", 0.65, AAX_eUpdateSource_Unspecified);
  check(near2(e.shared.params[0], 0.65), "also with an edit on its way");
  handBackAll(e);
  check(near2(e.shared.params[0], 0.3), "which then comes after it");
  turn(e, 0, 0.4f);
  handBackAll(e);
  e.UpdateParameterNormalizedValue("p0", 0.3, AAX_eUpdateSource_Unspecified);
  check(near2(e.shared.params[0], 0.3), "an undo to a value the knob had is an undo");
  e.UpdateParameterNormalizedValue("p2", 0.4, AAX_eUpdateSource_Unspecified);
  check(near2(e.shared.params[2], 1.0), "a choice lands on a step");

  std::printf("a session\n");
  uint32_t size = 0;
  check(e.GetChunkSize(sonore::aax::kChunkId, &size) == AAX_SUCCESS && size > 0, "its chunk has a size");
  std::vector<uint8_t> room(sizeof(AAX_SPlugInChunk) + size, 0);
  auto* chunk = reinterpret_cast<AAX_SPlugInChunk*>(room.data());
  check(e.GetChunk(sonore::aax::kChunkId, chunk) == AAX_SUCCESS && (uint32_t) chunk->fSize == size, "and is that size");
  AAX_CBoolean equal = false;
  e.CompareActiveChunk(chunk, &equal);
  check(equal != 0, "the compare light is off");
  turn(e, 0, 0.95f);
  e.CompareActiveChunk(chunk, &equal);
  check(equal == 0, "and on after an edit");
  g_automation.waiting.erase(g_automation.waiting.begin(), g_automation.waiting.end() - 1);
  check(e.SetChunk(sonore::aax::kChunkId, chunk) == AAX_SUCCESS, "it is restored");
  check(g_automation.waiting.size() == 1, "without an edit of its own");
  handBackAll(e);
  check(near2(e.shared.params[0], 0.3) && near2(shownBy(e, 0), 0.3), "and a late edit does not go over it");

  std::printf("audio\n");
  std::vector<float> inL(64, 1.0f), inR(64, -1.0f), outL(64, 9.0f), outR(64, 9.0f);
  float* in[] = {inL.data(), inR.data()};
  float* out[] = {outL.data(), outR.data()};
  int32_t frames = 64;
  sonore::aax::PrivateData data{};
  check(e.ResetFieldData(sonore::aax::kFieldData, &data, sizeof(data)) == AAX_SUCCESS && data.effect == &e,
        "the algorithm is given the data model");
  sonore::aax::RenderContext ctx{};
  ctx.inputs = in;
  ctx.outputs = out;
  ctx.numSamples = &frames;
  ctx.data = &data;
  sonore::aax::RenderContext* const all[] = {&ctx};
  sonore::aax::renderAudio(all, all + 1);
  check(near2(outL[63], 0.3) && near2(outR[63], -0.3), "is played with the parameter's value");
  e.UpdateParameterNormalizedValue(cDefaultMasterBypassID, 1.0, AAX_eUpdateSource_Unspecified);
  for (int i = 0; i < 100; ++i) sonore::aax::renderAudio(all, all + 1);
  check(near2(outL[63], 1.0), "and passed through when bypassed");

  e.Uninitialize();
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
