// SPDX-License-Identifier: Apache-2.0
// Pro Tools' side of AAX, as far as the wrapper's tests need one: it takes a
// plugin's edits and holds them until the test hands them back, keeps a
// timeline, and writes down what a plugin says of itself when it is loaded.
// Included after aax_wrapper.h; compiled only where Avid's SDK is given.
#pragma once

#include <AAX_IACFAutomationDelegate.h>
#include <AAX_IACFCollection.h>
#include <AAX_IACFComponentDescriptor.h>
#include <AAX_IACFController.h>
#include <AAX_IACFEffectDescriptor.h>
#include <AAX_IACFPropertyMap.h>
#include <AAX_IACFTransport.h>
#include <AAX_Init.h>
#include <AAX_UIDs.h>
#include <acfbaseapi.h>
#include <acfextras.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace aaxhost {
inline int g_failures = 0, g_checks = 0;
inline void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  ++g_checks;
  if (!ok) ++g_failures;
}
inline bool near2(double a, double b) { return std::fabs(a - b) < 1e-3 * (1.0 + std::fabs(b)); }
inline bool same(const acfIID& a, const acfIID& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

#define AAXHOST_COUNTED \
  ACFMETHOD_(acfUInt32, AddRef)(void) ACF_OVERRIDE { return 2; } \
  ACFMETHOD_(acfUInt32, Release)(void) ACF_OVERRIDE { return 1; }
#define AAXHOST_ONE(IID, TYPE) \
  AAXHOST_COUNTED \
  ACFMETHOD(QueryInterface)(const acfIID& iid, void** out) ACF_OVERRIDE { \
    *out = same(iid, IID) || same(iid, IID_IACFUnknown) ? static_cast<TYPE*>(this) : nullptr; \
    return *out ? ACF_OK : ACF_E_NOINTERFACE; \
  }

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
inline Automation g_automation;

/** 120 BPM at 48 kHz: 24,000 samples to the quarter note, 40 ticks to one. */
class Timeline : public AAX_IACFTransport_V2 {
public:
  AAXHOST_COUNTED
  ACFMETHOD(QueryInterface)(const acfIID&, void** out) ACF_OVERRIDE { *out = nullptr; return ACF_E_NOINTERFACE; }
  bool playing = true;
  int64_t sample = 0;       // of the block being rendered
  int64_t selection = 0;    // where a stopped transport stands
  int64_t uncompensated = 0; // how far the "current" tick is from the audio
  bool displayTicks = true;  // the position within a beat in 960ths, or in fine ticks
  int beatsPerBar = 3;
  AAX_Result GetCurrentTempo(double* t) const override { *t = 120.0; return AAX_SUCCESS; }
  AAX_Result GetCurrentMeter(int32_t* n, int32_t* d) const override { *n = beatsPerBar; *d = 4; return AAX_SUCCESS; }
  AAX_Result IsTransportPlaying(bool* p) const override { *p = playing; return AAX_SUCCESS; }
  AAX_Result GetCurrentTickPosition(int64_t* t) const override { *t = (playing ? sample : selection) * 40 + uncompensated; return AAX_SUCCESS; }
  AAX_Result GetCurrentLoopPosition(bool* l, int64_t*, int64_t*) const override { *l = false; return AAX_SUCCESS; }
  AAX_Result GetCurrentNativeSampleLocation(int64_t* s) const override { *s = sample; return AAX_SUCCESS; } // stale when stopped
  AAX_Result GetCustomTickPosition(int64_t* t, int64_t at) const override { *t = at * 40; return AAX_SUCCESS; }
  AAX_Result GetBarBeatPosition(int32_t* bars, int32_t* beats, int64_t* ticks, int64_t at) const override {
    const int64_t beat = at / 24000;
    *bars = (int32_t) (beat / beatsPerBar) + 1;
    *beats = (int32_t) (beat % beatsPerBar) + 1;
    *ticks = (at % 24000) * 40 / (displayTicks ? 1000 : 1);
    return AAX_SUCCESS;
  }
  AAX_Result GetTicksPerQuarter(uint32_t* t) const override { *t = 960000; return AAX_SUCCESS; }
  AAX_Result GetCurrentTicksPerBeat(uint32_t* t) const override { *t = 960000; return AAX_SUCCESS; }
  AAX_Result GetTimelineSelectionStartPosition(int64_t* s) const override { *s = selection; return AAX_SUCCESS; }
  AAX_Result GetTimeCodeInfo(AAX_EFrameRate*, int32_t*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result GetFeetFramesInfo(AAX_EFeetFramesRate*, int64_t*) const override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result IsMetronomeEnabled(int32_t*) const override { return AAX_ERROR_UNIMPLEMENTED; }
};
inline Timeline g_timeline;


inline ACFMETHODIMP Controller::QueryInterface(const acfIID& iid, void** out) {
  *out = nullptr;
  if (same(iid, IID_IAAXAutomationDelegateV1)) *out = static_cast<AAX_IACFAutomationDelegate*>(&g_automation);
  else if (same(iid, IID_IAAXTransportV1)) *out = static_cast<AAX_IACFTransport*>(&g_timeline);
  else if (same(iid, IID_IAAXTransportV2)) *out = static_cast<AAX_IACFTransport_V2*>(&g_timeline);
  else if (same(iid, IID_IAAXControllerV1)) *out = static_cast<AAX_IACFController*>(this);
  else if (same(iid, IID_IAAXControllerV2)) *out = static_cast<AAX_IACFController_V2*>(this);
  return *out ? ACF_OK : ACF_E_NOINTERFACE;
}

// ── What a plugin says of itself ─────────────────────────────────────────────

struct Properties : AAX_IACFPropertyMap {
  AAXHOST_ONE(IID_IAAXPropertyMapV1, AAX_IACFPropertyMap)
  std::map<int, AAX_CPropertyValue> values;
  AAX_CBoolean GetProperty(AAX_EProperty p, AAX_CPropertyValue* v) const override {
    const auto at = values.find((int) p);
    if (at == values.end()) return false;
    *v = at->second;
    return true;
  }
  AAX_Result AddProperty(AAX_EProperty p, AAX_CPropertyValue v) override { values[(int) p] = v; return AAX_SUCCESS; }
  AAX_Result RemoveProperty(AAX_EProperty p) override { values.erase((int) p); return AAX_SUCCESS; }
};

inline bool g_takesAuxStems = true; // Avid: hosts without them answer an error

struct Component : AAX_IACFComponentDescriptor {
  AAXHOST_ONE(IID_IAAXComponentDescriptorV1, AAX_IACFComponentDescriptor)
  std::map<int, std::string> fields; // by index: what the host puts there
  std::vector<std::string> stems;
  Properties* properties = nullptr;
  AAX_CProcessProc process = nullptr;
  AAX_Result add(AAX_CFieldIndex i, const char* what) {
    return fields.emplace((int) i, what).second ? AAX_SUCCESS : AAX_ERROR_INVALID_ARGUMENT;
  }
  AAX_Result Clear() override { fields.clear(); return AAX_SUCCESS; }
  AAX_Result AddReservedField(AAX_CFieldIndex i, uint32_t) override { return add(i, "reserved"); }
  AAX_Result AddAudioIn(AAX_CFieldIndex i) override { return add(i, "in"); }
  AAX_Result AddAudioOut(AAX_CFieldIndex i) override { return add(i, "out"); }
  AAX_Result AddAudioBufferLength(AAX_CFieldIndex i) override { return add(i, "length"); }
  AAX_Result AddSampleRate(AAX_CFieldIndex i) override { return add(i, "rate"); }
  AAX_Result AddClock(AAX_CFieldIndex i) override { return add(i, "clock"); }
  AAX_Result AddSideChainIn(AAX_CFieldIndex i) override { return add(i, "key"); }
  AAX_Result AddDataInPort(AAX_CFieldIndex i, uint32_t, AAX_EDataInPortType) override { return add(i, "port"); }
  AAX_Result AddAuxOutputStem(AAX_CFieldIndex, int32_t format, const char name[]) override {
    if (!g_takesAuxStems) return AAX_ERROR_UNIMPLEMENTED;
    stems.push_back(std::string(name) + (format == AAX_eStemFormat_Mono ? "/1" : "/2"));
    return AAX_SUCCESS;
  }
  AAX_Result AddPrivateData(AAX_CFieldIndex i, int32_t, uint32_t) override { return add(i, "data"); }
  AAX_Result AddDmaInstance(AAX_CFieldIndex i, AAX_IDma::EMode) override { return add(i, "dma"); }
  AAX_Result AddMIDINode(AAX_CFieldIndex i, AAX_EMIDINodeType type, const char[], uint32_t) override {
    return add(i, type == AAX_eMIDINodeType_LocalInput ? "midi in" : type == AAX_eMIDINodeType_LocalOutput ? "midi out" : "midi");
  }
  AAX_Result AddProcessProc_Native(AAX_CProcessProc proc, IACFUnknown* p, AAX_CInstanceInitProc, AAX_CBackgroundProc, AAX_CSelector*) override {
    process = proc;
    properties = static_cast<Properties*>(p);
    return AAX_SUCCESS;
  }
  AAX_Result AddProcessProc_TI(const char[], const char[], IACFUnknown*, const char[], const char[], AAX_CSelector*) override { return AAX_ERROR_UNIMPLEMENTED; }
  AAX_Result AddMeters(AAX_CFieldIndex i, const AAX_CTypeID*, const uint32_t) override { return add(i, "meters"); }
};

struct EffectSeen : AAX_IACFEffectDescriptor {
  AAXHOST_ONE(IID_IAAXEffectDescriptorV1, AAX_IACFEffectDescriptor)
  std::vector<Component*> components;
  std::vector<std::string> names;
  uint32_t category = 0;
  std::map<int, void*> procs;
  AAX_Result AddComponent(IACFUnknown* c) override { components.push_back(static_cast<Component*>(c)); return AAX_SUCCESS; }
  AAX_Result AddName(const char* n) override { names.push_back(n); return AAX_SUCCESS; }
  AAX_Result AddCategory(uint32_t c) override { category = c; return AAX_SUCCESS; }
  AAX_Result AddCategoryBypassParameter(uint32_t, AAX_CParamID) override { return AAX_SUCCESS; }
  AAX_Result AddProcPtr(void* p, AAX_CProcPtrID id) override { procs[(int) id] = p; return AAX_SUCCESS; }
  AAX_Result SetProperties(IACFUnknown*) override { return AAX_SUCCESS; }
  AAX_Result AddResourceInfo(AAX_EResourceType, const char*) override { return AAX_SUCCESS; }
  AAX_Result AddMeterDescription(AAX_CTypeID, const char*, IACFUnknown*) override { return AAX_SUCCESS; }
};

struct Collection : AAX_IACFCollection {
  AAXHOST_COUNTED
  ACFMETHOD(QueryInterface)(const acfIID& iid, void** out) ACF_OVERRIDE {
    *out = nullptr;
    if (same(iid, IID_IAAXCollectionV1)) *out = static_cast<AAX_IACFCollection*>(this);
    else if (same(iid, IID_IACFPluginDefinition)) *out = static_cast<IACFPluginDefinition*>(this);
    return *out ? ACF_OK : ACF_E_NOINTERFACE;
  }
  ACFMETHOD(DefineAttribute)(const acfUID&, const acfUID&, const void*, acfUInt32) ACF_OVERRIDE { return ACF_OK; }
  ACFMETHOD(GetAttributeInfo)(const acfUID&, acfUID*, acfUInt32*) ACF_OVERRIDE { return ACF_E_NOTIMPL; }
  ACFMETHOD(CopyAttribute)(const acfUID&, const acfUID&, void*, acfUInt32) ACF_OVERRIDE { return ACF_E_NOTIMPL; }
  ACFMETHOD(InitializePlugin)(const acfUID&, acfUInt32, acfUInt32, const acfWChar*, const acfUID&, const acfWChar*, acfUInt32, acfBool) ACF_OVERRIDE { return ACF_OK; }
  std::vector<EffectSeen*> effects;
  std::string id, manufacturer;
  AAX_Result AddEffect(const char* i, IACFUnknown* e) override { id = i; effects.push_back(static_cast<EffectSeen*>(e)); return AAX_SUCCESS; }
  AAX_Result SetManufacturerName(const char* n) override { manufacturer = n; return AAX_SUCCESS; }
  AAX_Result AddPackageName(const char*) override { return AAX_SUCCESS; }
  AAX_Result SetPackageVersion(uint32_t) override { return AAX_SUCCESS; }
  AAX_Result SetProperties(IACFUnknown*) override { return AAX_SUCCESS; }
};

/** Scans the plugin, as Pro Tools does when it starts. */
struct Scan : IACFComponentFactory {
  AAXHOST_ONE(IID_IACFComponentFactory, IACFComponentFactory)
  Collection collection;
  std::deque<EffectSeen> effects;
  std::deque<Component> components;
  std::deque<Properties> maps;
  ACFMETHOD(CreateComponent)(const acfUID& what, IACFUnknown*, const acfIID& iid, void** out) ACF_OVERRIDE {
    *out = nullptr;
    if (same(what, AAXCompID_AAXCollection)) return collection.QueryInterface(iid, out);
    if (same(what, AAXCompID_AAXEffectDescriptor)) { effects.emplace_back(); return effects.back().QueryInterface(iid, out); }
    if (same(what, AAXCompID_AAXComponentDescriptor)) { components.emplace_back(); return components.back().QueryInterface(iid, out); }
    if (same(what, AAXCompID_AAXPropertyMap)) { maps.emplace_back(); return maps.back().QueryInterface(iid, out); }
    return ACF_E_NOINTERFACE;
  }
  ACFMETHOD(CreateInstance)(const acfCLSID&, IACFUnknown*, const acfIID&, void**) ACF_OVERRIDE { return ACF_E_NOTIMPL; }
  ACFMETHOD(GetClassFactory)(const acfCLSID&, const acfIID&, void**) ACF_OVERRIDE { return ACF_E_NOTIMPL; }
  ACFMETHOD(FindDefinition)(const acfUID&, const acfIID&, IACFDefinition**) ACF_OVERRIDE { return ACF_E_NOTIMPL; }
  ACFMETHOD(EnumDefinitions)(const acfUID&, IACFEnumDefinitions**) ACF_OVERRIDE { return ACF_E_NOTIMPL; }
  AAX_Result result = AAX_ERROR_NULL_OBJECT;
  Scan() {
    IACFPluginDefinition* found = nullptr;
    result = AAXRegisterPlugin(this, &found);
  }
};

} // namespace aaxhost
