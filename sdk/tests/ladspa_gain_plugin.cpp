// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a LADSPA library of two tiny plugins, for host.h to load.
//
// There is no LADSPA plugin on a Windows machine to test against, and the ones
// on a Linux machine are whatever the distribution shipped. So the test builds
// its own: compiled against ladspa_abi.h -- the same declarations the host
// reads -- as a .dll on Windows and a .so elsewhere, and loaded by
// plugin_state_test through LADSPAPluginFormat like any other.
//
// Two plugins, because one cannot exercise the parts of the format that
// matter:
//   0  "sonore_test_gain"   mono, a gain in dB (bounded, default 0) and a
//                           toggled phase invert. The arithmetic the test
//                           checks against.
//   1  "sonore_test_stereo" stereo pass-through with a "latency" output port
//                           reporting a fixed 64 samples, an integer control,
//                           and a corner frequency bounded as FRACTIONS of
//                           the sample rate with a logarithmic "low" default
//                           -- the hint rules a host most easily gets wrong.
//   2  "sonore_test_malformed"  only while SONORE_LADSPA_TEST_MALFORMED is set
//                           in the environment, so every scan that counts this
//                           library's plugins still sees two: a port that
//                           claims to be audio AND control, which a host must
//                           refuse rather than connect to a single float.
//
// Asked for its first plugin with SONORE_LADSPA_TEST_APPEND_TO set, it writes
// SONORE_LADSPA_TEST_APPEND at the end of that file: what another host does to
// a shared plugin cache while this library is being loaded.
//
// And with SONORE_LADSPA_TEST_UPDATE set to its own path, it does then what an
// installer does: <path>.new takes its place, and it is <path>.old.
//
// Named .clap, it is a CLAP of one plugin, whose init() refuses while
// SONORE_LADSPA_TEST_REFUSE is set, as one does that finds no licence or no
// library it needs.
#include <sonore/ladspa_abi.h>

#include <clap/clap.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if defined(_WIN32)
#define SONORE_LADSPA_EXPORT extern "C" __declspec(dllexport)
#else
#define SONORE_LADSPA_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

using namespace sonore::ladspa;

// ── 0: mono gain ─────────────────────────────────────────────────────────────

enum { kGainPort = 0, kInvertPort, kGainIn, kGainOut, kGainPortCount };

struct Gain {
  Data* ports[kGainPortCount] = {};
  unsigned long rate = 0;
  int activations = 0;
};

const PortDescriptor kGainDescriptors[kGainPortCount] = {
    kPortInput | kPortControl, kPortInput | kPortControl, kPortInput | kPortAudio,
    kPortOutput | kPortAudio};
const char* const kGainNames[kGainPortCount] = {"Gain (dB)", "Invert", "Input", "Output"};
const PortRangeHint kGainHints[kGainPortCount] = {
    {kHintBoundedBelow | kHintBoundedAbove | kHintDefault0, -60.0f, 24.0f},
    {kHintToggled | kHintDefault0, 0.0f, 0.0f},
    {0, 0.0f, 0.0f},
    {0, 0.0f, 0.0f}};

Handle gainInstantiate(const Descriptor*, unsigned long rate) {
  Gain* g = new (std::nothrow) Gain();
  if (g) g->rate = rate;
  return g;
}
void gainConnect(Handle h, unsigned long port, Data* data) {
  if (port < kGainPortCount) static_cast<Gain*>(h)->ports[port] = data;
}
void gainActivate(Handle h) { ++static_cast<Gain*>(h)->activations; }
void gainRun(Handle h, unsigned long n) {
  Gain* g = static_cast<Gain*>(h);
  float factor = std::pow(10.0f, *g->ports[kGainPort] / 20.0f);
  if (*g->ports[kInvertPort] > 0.0f) factor = -factor;
  const Data* in = g->ports[kGainIn];
  Data* out = g->ports[kGainOut];
  for (unsigned long i = 0; i < n; ++i) out[i] = in[i] * factor;
}
void gainCleanup(Handle h) { delete static_cast<Gain*>(h); }

// ── 1: stereo, latency, rate-relative bounds ─────────────────────────────────

enum { kStLatency = 0, kStSteps, kStCorner, kStInL, kStInR, kStOutL, kStOutR, kStPortCount };

struct Stereo {
  Data* ports[kStPortCount] = {};
};

const PortDescriptor kStDescriptors[kStPortCount] = {
    kPortOutput | kPortControl, kPortInput | kPortControl, kPortInput | kPortControl,
    kPortInput | kPortAudio,    kPortInput | kPortAudio,   kPortOutput | kPortAudio,
    kPortOutput | kPortAudio};
const char* const kStNames[kStPortCount] = {"latency", "Steps", "Corner", "In L",
                                            "In R",    "Out L", "Out R"};
const PortRangeHint kStHints[kStPortCount] = {
    {0, 0.0f, 0.0f},
    {kHintBoundedBelow | kHintBoundedAbove | kHintInteger | kHintDefaultMiddle, 1.0f, 8.0f},
    {kHintBoundedBelow | kHintBoundedAbove | kHintSampleRate | kHintLogarithmic | kHintDefaultLow,
     0.0001f, 0.25f},
    {0, 0.0f, 0.0f},
    {0, 0.0f, 0.0f},
    {0, 0.0f, 0.0f},
    {0, 0.0f, 0.0f}};

Handle stInstantiate(const Descriptor*, unsigned long) { return new (std::nothrow) Stereo(); }
void stConnect(Handle h, unsigned long port, Data* data) {
  if (port < kStPortCount) static_cast<Stereo*>(h)->ports[port] = data;
}
void stRun(Handle h, unsigned long n) {
  Stereo* s = static_cast<Stereo*>(h);
  *s->ports[kStLatency] = 64.0f;
  for (unsigned long i = 0; i < n; ++i) {
    s->ports[kStOutL][i] = s->ports[kStInL][i];
    s->ports[kStOutR][i] = s->ports[kStInR][i];
  }
}
void stCleanup(Handle h) { delete static_cast<Stereo*>(h); }

Descriptor makeGain() {
  Descriptor d{};
  d.uniqueId = 4242001ul;
  d.label = "sonore_test_gain";
  d.properties = kPropertyHardRtCapable;
  d.name = "Sonore Test Gain";
  d.maker = "Sonore SDK tests";
  d.copyright = "Apache-2.0";
  d.portCount = kGainPortCount;
  d.portDescriptors = kGainDescriptors;
  d.portNames = kGainNames;
  d.portRangeHints = kGainHints;
  d.instantiate = gainInstantiate;
  d.connect_port = gainConnect;
  d.activate = gainActivate;
  d.run = gainRun;
  d.cleanup = gainCleanup;
  return d;
}

Descriptor makeStereo() {
  Descriptor d{};
  d.uniqueId = 4242002ul;
  d.label = "sonore_test_stereo";
  d.properties = kPropertyHardRtCapable | kPropertyInplaceBroken;
  d.name = "Sonore Test Stereo";
  d.maker = "Sonore SDK tests";
  d.copyright = "Apache-2.0";
  d.portCount = kStPortCount;
  d.portDescriptors = kStDescriptors;
  d.portNames = kStNames;
  d.portRangeHints = kStHints;
  d.instantiate = stInstantiate;
  d.connect_port = stConnect;
  d.run = stRun;
  d.cleanup = stCleanup;
  return d;
}

// ── 2: malformed, on request ─────────────────────────────────────────────────
//
// Port 0 is declared audio AND control. The plugin treats it as the audio
// output it also says it is, and writes a block of samples to it -- so a host
// that connects it to one control float has the plugin write past that float.

enum { kBadOut = 0, kBadIn, kBadPortCount };

struct Malformed {
  Data* ports[kBadPortCount] = {};
};

const PortDescriptor kBadDescriptors[kBadPortCount] = {kPortOutput | kPortAudio | kPortControl,
                                                       kPortInput | kPortAudio};
const char* const kBadNames[kBadPortCount] = {"Out", "In"};

Handle badInstantiate(const Descriptor*, unsigned long) { return new (std::nothrow) Malformed(); }
void badConnect(Handle h, unsigned long port, Data* data) {
  if (port < kBadPortCount) static_cast<Malformed*>(h)->ports[port] = data;
}
void badRun(Handle h, unsigned long n) {
  Malformed* m = static_cast<Malformed*>(h);
  for (unsigned long i = 0; i < n; ++i) m->ports[kBadOut][i] = m->ports[kBadIn][i];
}
void badCleanup(Handle h) { delete static_cast<Malformed*>(h); }

Descriptor makeMalformed() {
  Descriptor d{};
  d.uniqueId = 4242003ul;
  d.label = "sonore_test_malformed";
  d.name = "Sonore Test Malformed";
  d.maker = "Sonore SDK tests";
  d.copyright = "Apache-2.0";
  d.portCount = kBadPortCount;
  d.portDescriptors = kBadDescriptors;
  d.portNames = kBadNames;
  d.instantiate = badInstantiate;
  d.connect_port = badConnect;
  d.run = badRun;
  d.cleanup = badCleanup;
  return d;
}

/** The PROCESS environment, not a C runtime's copy of it: the test sets the
 *  variable from its own runtime, which on Windows need not be this one. */
bool wanted(const char* name, char* value, size_t size) {
#if defined(_WIN32)
  return GetEnvironmentVariableA(name, value, (DWORD) size) > 0;
#else
  const char* v = std::getenv(name);
  if (v) std::snprintf(value, size, "%s", v);
  return v != nullptr;
#endif
}
bool malformedWanted() {
  char value[8];
  return wanted("SONORE_LADSPA_TEST_MALFORMED", value, sizeof(value));
}

void appendAsAsked() {
  char path[1024] = {}, text[1024] = {};
#if defined(_WIN32)
  GetEnvironmentVariableA("SONORE_LADSPA_TEST_APPEND_TO", path, sizeof(path));
  GetEnvironmentVariableA("SONORE_LADSPA_TEST_APPEND", text, sizeof(text));
#else
  if (const char* v = std::getenv("SONORE_LADSPA_TEST_APPEND_TO")) std::snprintf(path, sizeof(path), "%s", v);
  if (const char* v = std::getenv("SONORE_LADSPA_TEST_APPEND")) std::snprintf(text, sizeof(text), "%s", v);
#endif
  char own[1024] = {};
  if (wanted("SONORE_LADSPA_TEST_UPDATE", own, sizeof(own))) {
    const std::string file = own;
    if (std::rename(file.c_str(), (file + ".old").c_str()) == 0) std::rename((file + ".new").c_str(), file.c_str());
  }
  std::FILE* f = path[0] ? std::fopen(path, "ab") : nullptr;
  if (!f) return;
  std::fputs(text, f);
  std::fclose(f);
}

const Descriptor kGain = makeGain();
const Descriptor kStereo = makeStereo();
const Descriptor kMalformed = makeMalformed();

// ── The CLAP of one plugin ───────────────────────────────────────────────────

const char* const kNoFeatures[] = {nullptr};
const clap_plugin_descriptor_t kClapPlugin = {
    CLAP_VERSION, "com.sonore.test.refuses", "Sonore Test Refuses", "Sonore SDK tests", "", "", "", "1.0", "",
    kNoFeatures};
uint32_t CLAP_ABI clapCount(const clap_plugin_factory_t*) { return 1; }
const clap_plugin_descriptor_t* CLAP_ABI clapDescriptor(const clap_plugin_factory_t*, uint32_t index) {
  return index == 0 ? &kClapPlugin : nullptr;
}
const clap_plugin_t* CLAP_ABI clapCreate(const clap_plugin_factory_t*, const clap_host_t*, const char*) {
  return nullptr; // described, and no more
}
const clap_plugin_factory_t kClapFactory = {clapCount, clapDescriptor, clapCreate};
bool CLAP_ABI clapInit(const char*) {
  char value[8];
  return !wanted("SONORE_LADSPA_TEST_REFUSE", value, sizeof(value));
}
void CLAP_ABI clapDeinit() {}
const void* CLAP_ABI clapGetFactory(const char* id) {
  return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kClapFactory : nullptr;
}

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {CLAP_VERSION, clapInit, clapDeinit, clapGetFactory};

SONORE_LADSPA_EXPORT const sonore::ladspa::Descriptor* ladspa_descriptor(unsigned long index) {
  if (index == 0) appendAsAsked();
  if (index == 2) return malformedWanted() ? &kMalformed : nullptr;
  return index == 0 ? &kGain : (index == 1 ? &kStereo : nullptr);
}
