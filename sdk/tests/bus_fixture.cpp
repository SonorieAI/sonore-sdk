// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: CLAP plugins whose audio ports are not "one
// stereo bus each way".
//
// clap_process_t's audio buffers "must have the same count as specified by
// clap_plugin_audio_ports->count()", each as wide as its port says. A plugin
// is entitled to rely on that -- a compressor reads its sidechain from
// audio_inputs[1] without checking the count first -- and sonore/host.h gave
// every plugin one input and one output, as wide as the CALLER asked: a
// sidechain read past the end of the host's array, and a stereo plugin hosted
// for a mono device read a second channel that was not there.
//
// Written against the raw API so it can check instead of crashing. Each
// plugin compares what process() was handed with what it declared, counts
// every block that does not match in read-only parameter 0, and leaves such
// a block untouched. A block that matches comes out at twice its input on
// every main channel, and the sidechain is added in, so the test can see the
// routing as well as the shape.
//
// Each also keeps CLAP's thread rules for start_processing() and reset(),
// which are the audio thread's: the next process() counts in parameter 1 a
// call that came from any other thread. Parameter 2 counts resets.
//
//   sidechain   in: main stereo + aux mono   out: main stereo + aux mono
//   stereo      in: main stereo              out: main stereo
//   mono        in: main mono                out: main mono
//   reluctant   stereo each way, and refuses start_processing() twice
//   grows       stereo each way until a state is loaded into it, and from then
//               on what `sidechain` has, a note input, and a fourth parameter,
//               "Trim", which it can be set: a state with a sidechain in it.
//               Active, it asks for a restart and changes in deactivate(), as
//               CLAP tells it to. It logs that it did.
//   asks        stereo each way until the host asks for mono or 5.1 with
//               configurable-audio-ports, 5.1 only in the usual channel order
//   menu        the same from audio-ports-config: a menu that lists, ahead of
//               the plain mono and 5.1, a mono with a sidechain and an
//               ambisonic layout as wide as quad, which it has not got
//   film        5.1 each way in a cinema's order: left, centre, right, the
//               sides and the subwoofer. Each loudspeaker comes back times its
//               number in clap.surround, plus one

#include <clap/clap.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {

struct Port {
  const char* name;
  uint32_t channels;
  bool main;
};

struct Variant {
  clap_plugin_descriptor_t descriptor;
  Port inputs[2];
  uint32_t inputCount;
  Port outputs[2];
  uint32_t outputCount;
  int refuseStarts = 0; // how many start_processing() calls fail first
};

const char* const kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
const Variant kVariants[] = {
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.sidechain", "Sonore Bus Fixture (sidechain)",
      "Sonorie", "https://sonorie.com", "", "", "1.0.0",
      "Stereo main ports plus a mono sidechain in and a mono aux out.", kFeatures},
     {{"Main", 2, true}, {"Sidechain", 1, false}},
     2,
     {{"Main", 2, true}, {"Aux", 1, false}},
     2},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.stereo", "Sonore Bus Fixture (stereo)", "Sonorie",
      "https://sonorie.com", "", "", "1.0.0", "One stereo port each way, and nothing else.",
      kFeatures},
     {{"Main", 2, true}, {}},
     1,
     {{"Main", 2, true}, {}},
     1},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.mono", "Sonore Bus Fixture (mono)", "Sonorie",
      "https://sonorie.com", "", "", "1.0.0", "One mono port each way, and nothing else.",
      kFeatures},
     {{"Main", 1, true}, {}},
     1,
     {{"Main", 1, true}, {}},
     1},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.reluctant", "Sonore Bus Fixture (reluctant)",
      "Sonorie", "https://sonorie.com", "", "", "1.0.0",
      "Stereo each way; start_processing() fails twice before it succeeds.", kFeatures},
     {{"Main", 2, true}, {}},
     1,
     {{"Main", 2, true}, {}},
     1,
     2},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.grows", "Sonore Bus Fixture (grows)", "Sonorie",
      "https://sonorie.com", "", "", "1.0.0", "Has a sidechain once a state is loaded into it.", kFeatures},
     {{"Main", 2, true}, {}},
     1,
     {{"Main", 2, true}, {}},
     1},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.asks", "Sonore Bus Fixture (asks)", "Sonorie",
      "https://sonorie.com", "", "", "1.0.0", "Stereo until it is asked for mono or 5.1.", kFeatures},
     {{"Main", 2, true}, {}},
     1,
     {{"Main", 2, true}, {}},
     1},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.menu", "Sonore Bus Fixture (menu)", "Sonorie",
      "https://sonorie.com", "", "", "1.0.0", "Stereo until another layout is picked.", kFeatures},
     {{"Main", 2, true}, {}},
     1,
     {{"Main", 2, true}, {}},
     1},
    {{CLAP_VERSION_INIT, "com.sonorie.test.bus.film", "Sonore Bus Fixture (film)", "Sonorie",
      "https://sonorie.com", "", "", "1.0.0", "5.1 in a cinema's order.", kFeatures},
     {{"Main", 6, true}, {}},
     1,
     {{"Main", 6, true}, {}},
     1},
};
const uint8_t kFilm[6] = {CLAP_SURROUND_FL, CLAP_SURROUND_FC, CLAP_SURROUND_FR,
                          CLAP_SURROUND_SL, CLAP_SURROUND_SR, CLAP_SURROUND_LFE};
/** What "asks" and "menu" can be. */
const Variant kWidths[] = {
    {{}, {{"Main", 1, true}, {"Sidechain", 1, false}}, 2, {{"Main", 1, true}, {}}, 1},
    {{}, {{"Main", 4, true}, {}}, 1, {{"Main", 4, true}, {}}, 1},
    {{}, {{"Main", 2, true}, {}}, 1, {{"Main", 2, true}, {}}, 1},
    {{}, {{"Main", 1, true}, {}}, 1, {{"Main", 1, true}, {}}, 1},
    {{}, {{"Main", 6, true}, {}}, 1, {{"Main", 6, true}, {}}, 1},
};
/** What "grows" turns into. */
const Variant kGrown = {{CLAP_VERSION_INIT, "com.sonorie.test.bus.grows", "Sonore Bus Fixture (grows)",
                         "Sonorie", "https://sonorie.com", "", "", "1.0.0", "", kFeatures},
                        {{"Main", 2, true}, {"Sidechain", 1, false}},
                        2,
                        {{"Main", 2, true}, {"Aux", 1, false}},
                        2};

struct Fixture {
  clap_plugin_t plugin{};
  const clap_host_t* host = nullptr;
  const Variant* variant = nullptr;
  std::atomic<int> violations{0};
  std::atomic<int> wrongThread{0};
  std::atomic<int> resets{0};
  int refusalsLeft = 0;
  bool active = false, growing = false; // main thread
  std::atomic<double> trim{0.0};
  // Where the last start_processing() and reset() ran, checked by the next
  // process(). Written before the flag is raised, read after it is lowered.
  std::thread::id startedOn, resetOn;
  std::atomic<bool> checkStart{false}, checkReset{false};
};

Fixture* self(const clap_plugin_t* p) { return static_cast<Fixture*>(p->plugin_data); }

uint32_t portsCount(const clap_plugin_t* p, bool isInput) {
  return isInput ? self(p)->variant->inputCount : self(p)->variant->outputCount;
}
bool portsGet(const clap_plugin_t* p, uint32_t index, bool isInput, clap_audio_port_info_t* info) {
  const Variant* v = self(p)->variant;
  if (index >= (isInput ? v->inputCount : v->outputCount)) return false;
  const Port& port = isInput ? v->inputs[index] : v->outputs[index];
  std::memset(info, 0, sizeof(*info));
  info->id = index;
  std::snprintf(info->name, sizeof(info->name), "%s", port.name);
  info->flags = port.main ? CLAP_AUDIO_PORT_IS_MAIN : 0;
  info->channel_count = port.channels;
  info->port_type = port.channels == 1 ? CLAP_PORT_MONO : port.channels == 2 ? CLAP_PORT_STEREO
                                                                             : nullptr;
  info->in_place_pair = CLAP_INVALID_ID;
  return true;
}
const clap_plugin_audio_ports_t kPorts = {portsCount, portsGet};

bool maskSupported(const clap_plugin_t*, uint64_t) { return false; }
uint32_t channelMap(const clap_plugin_t*, bool, uint32_t port, uint8_t* map, uint32_t capacity) {
  if (port != 0 || capacity < 6) return 0;
  std::memcpy(map, kFilm, 6);
  return 6;
}
const clap_plugin_surround_t kSurround = {maskSupported, channelMap};
bool isFilm(const clap_plugin_t* p) { return std::strstr(self(p)->plugin.desc->id, ".film") != nullptr; }

/** The plain layout this request is for, or null. */
const Variant* asked(const clap_audio_port_configuration_request_t* requests, uint32_t count) {
  if (count != 2 || requests[0].is_input == requests[1].is_input) return nullptr;
  for (uint32_t i = 0; i < 2; ++i) {
    const auto& r = requests[i];
    if (r.port_index != 0 || r.channel_count != requests[0].channel_count || !r.port_type) return nullptr;
    const char* type = r.channel_count == 1 ? CLAP_PORT_MONO : r.channel_count == 2 ? CLAP_PORT_STEREO
                                                                                    : CLAP_PORT_SURROUND;
    if (std::strcmp(r.port_type, type) != 0) return nullptr;
    const uint8_t usual[6] = {CLAP_SURROUND_FL, CLAP_SURROUND_FR, CLAP_SURROUND_FC,
                              CLAP_SURROUND_LFE, CLAP_SURROUND_BL, CLAP_SURROUND_BR};
    if (r.channel_count == 6 && (!r.port_details || std::memcmp(r.port_details, usual, 6) != 0)) return nullptr;
  }
  for (size_t i = 2; i < 5; ++i)
    if (kWidths[i].inputs[0].channels == requests[0].channel_count) return &kWidths[i];
  return nullptr;
}
bool canApply(const clap_plugin_t*, const clap_audio_port_configuration_request_t* requests, uint32_t count) {
  return asked(requests, count) != nullptr;
}
bool isActive(const clap_plugin_t* p);
bool apply(const clap_plugin_t* p, const clap_audio_port_configuration_request_t* requests, uint32_t count) {
  const Variant* to = asked(requests, count);
  if (!to || isActive(p)) return false;
  self(p)->variant = to;
  return true;
}
const clap_plugin_configurable_audio_ports_t kConfigurable = {canApply, apply};

uint32_t menuCount(const clap_plugin_t*) { return 5; }
bool menuGet(const clap_plugin_t*, uint32_t index, clap_audio_ports_config_t* config) {
  if (index >= 5) return false;
  const Variant& v = kWidths[index];
  std::memset(config, 0, sizeof(*config));
  config->id = 40 + index;
  config->input_port_count = v.inputCount;
  config->output_port_count = v.outputCount;
  config->has_main_input = config->has_main_output = true;
  config->main_input_channel_count = v.inputs[0].channels;
  config->main_output_channel_count = v.outputs[0].channels;
  config->main_input_port_type = config->main_output_port_type = index == 1 ? CLAP_PORT_AMBISONIC : nullptr;
  return true;
}
bool menuSelect(const clap_plugin_t* p, clap_id id) {
  if (id < 40 || id >= 45 || isActive(p)) return false;
  self(p)->variant = &kWidths[id - 40];
  return true;
}
const clap_plugin_audio_ports_config_t kMenu = {menuCount, menuGet, menuSelect};
bool isActive(const clap_plugin_t* p) { return self(p)->active; }

const char* const kParamNames[] = {"Violations", "Wrong thread", "Resets", "Trim"};
uint32_t paramsCount(const clap_plugin_t* p) { return self(p)->variant == &kGrown ? 4 : 3; }
bool paramsGetInfo(const clap_plugin_t* p, uint32_t index, clap_param_info_t* info) {
  if (index >= paramsCount(p)) return false;
  std::memset(info, 0, sizeof(*info));
  info->id = index;
  info->flags = index == 3 ? CLAP_PARAM_IS_AUTOMATABLE : CLAP_PARAM_IS_READONLY;
  std::snprintf(info->name, sizeof(info->name), "%s", kParamNames[index]);
  info->max_value = 1e9;
  return true;
}
bool paramsGetValue(const clap_plugin_t* p, clap_id id, double* out) {
  const Fixture* f = self(p);
  if (id == 0) *out = (double) f->violations.load();
  else if (id == 1) *out = (double) f->wrongThread.load();
  else if (id == 2) *out = (double) f->resets.load();
  else if (id == 3) *out = f->trim.load();
  else return false;
  return true;
}
bool paramsValueToText(const clap_plugin_t*, clap_id, double v, char* out, uint32_t size) {
  std::snprintf(out, size, "%.0f", v);
  return true;
}
bool paramsTextToValue(const clap_plugin_t*, clap_id, const char*, double*) { return false; }
void paramsFlush(const clap_plugin_t*, const clap_input_events_t*, const clap_output_events_t*) {}
const clap_plugin_params_t kParams = {paramsCount,       paramsGetInfo,     paramsGetValue,
                                      paramsValueToText, paramsTextToValue, paramsFlush};

/** What the host handed over, against what was declared. */
bool shapeMatches(const clap_audio_buffer_t* buffers, uint32_t count, const Port* declared,
                  uint32_t declaredCount) {
  if (count != declaredCount || (count > 0 && !buffers)) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (buffers[i].channel_count != declared[i].channels || !buffers[i].data32) return false;
    for (uint32_t c = 0; c < declared[i].channels; ++c)
      if (!buffers[i].data32[c]) return false;
  }
  return true;
}

bool pluginInit(const clap_plugin_t*) { return true; }
void pluginDestroy(const clap_plugin_t* p) { delete self(p); }
bool pluginActivate(const clap_plugin_t* p, double, uint32_t, uint32_t) { return self(p)->active = true; }
template <typename Ext>
const Ext* hostExt(const Fixture* f, const char* id) {
  return static_cast<const Ext*>(f->host->get_extension(f->host, id));
}
/** The host's say in it first, as CLAP has it, and the news of all three. */
void grow(Fixture* f) {
  f->growing = false;
  const auto* ports = hostExt<clap_host_audio_ports_t>(f, CLAP_EXT_AUDIO_PORTS);
  const auto* notes = hostExt<clap_host_note_ports_t>(f, CLAP_EXT_NOTE_PORTS);
  const auto* params = hostExt<clap_host_params_t>(f, CLAP_EXT_PARAMS);
  f->variant = &kGrown;
  if (ports && ports->is_rescan_flag_supported(f->host, CLAP_AUDIO_PORTS_RESCAN_LIST))
    ports->rescan(f->host, CLAP_AUDIO_PORTS_RESCAN_LIST);
  if (notes && (notes->supported_dialects(f->host) & CLAP_NOTE_DIALECT_MIDI))
    notes->rescan(f->host, CLAP_NOTE_PORTS_RESCAN_ALL);
  if (params) params->rescan(f->host, CLAP_PARAM_RESCAN_ALL);
  if (const auto* log = hostExt<clap_host_log_t>(f, CLAP_EXT_LOG))
    log->log(f->host, CLAP_LOG_WARNING, "the sidechain is there now");
}
void pluginDeactivate(const clap_plugin_t* p) {
  if (self(p)->growing) grow(self(p));
  self(p)->active = false;
}
bool stateSave(const clap_plugin_t*, const clap_ostream_t* stream) {
  const uint8_t byte = 1;
  return stream->write(stream, &byte, 1) == 1;
}
bool stateLoad(const clap_plugin_t* p, const clap_istream_t*) {
  Fixture* f = self(p);
  if (f->active) {
    f->growing = true;
    f->host->request_restart(f->host);
  } else {
    grow(f);
  }
  return true;
}
const clap_plugin_state_t kState = {stateSave, stateLoad};
uint32_t notesCount(const clap_plugin_t* p, bool isInput) {
  return isInput && self(p)->variant == &kGrown ? 1 : 0;
}
bool notesGet(const clap_plugin_t* p, uint32_t index, bool isInput, clap_note_port_info_t* info) {
  if (index >= notesCount(p, isInput)) return false;
  std::memset(info, 0, sizeof(*info));
  info->supported_dialects = info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
  return true;
}
const clap_plugin_note_ports_t kNotes = {notesCount, notesGet};
bool pluginStartProcessing(const clap_plugin_t* p) {
  Fixture* f = self(p);
  f->startedOn = std::this_thread::get_id();
  f->checkStart.store(true);
  if (f->refusalsLeft > 0) {
    --f->refusalsLeft;
    return false;
  }
  return true;
}
void pluginStopProcessing(const clap_plugin_t*) {}
void pluginReset(const clap_plugin_t* p) {
  Fixture* f = self(p);
  f->resets.fetch_add(1);
  f->resetOn = std::this_thread::get_id();
  f->checkReset.store(true);
}
clap_process_status pluginProcess(const clap_plugin_t* p, const clap_process_t* process) {
  Fixture* f = self(p);
  const Variant* v = f->variant;
  for (uint32_t i = 0; v == &kGrown && i < process->in_events->size(process->in_events); ++i) {
    const clap_event_header_t* e = process->in_events->get(process->in_events, i);
    if (e->type != CLAP_EVENT_PARAM_VALUE) continue;
    const auto* value = reinterpret_cast<const clap_event_param_value_t*>(e);
    if (value->param_id == 3) f->trim.store(value->value);
  }
  const std::thread::id here = std::this_thread::get_id();
  if (f->checkStart.exchange(false) && f->startedOn != here) f->wrongThread.fetch_add(1);
  if (f->checkReset.exchange(false) && f->resetOn != here) f->wrongThread.fetch_add(1);
  if (!shapeMatches(process->audio_inputs, process->audio_inputs_count, v->inputs,
                    v->inputCount) ||
      !shapeMatches(process->audio_outputs, process->audio_outputs_count, v->outputs,
                    v->outputCount)) {
    f->violations.fetch_add(1);
    return CLAP_PROCESS_CONTINUE;
  }
  const uint32_t frames = process->frames_count;
  const clap_audio_buffer_t& in = process->audio_inputs[0];
  const clap_audio_buffer_t& out = process->audio_outputs[0];
  const float* side = v->inputCount > 1 ? process->audio_inputs[1].data32[0] : nullptr;
  for (uint32_t c = 0; c < out.channel_count; ++c)
    for (uint32_t i = 0; i < frames; ++i)
      out.data32[c][i] = (isFilm(p) ? (float) (kFilm[c] + 1) : 2.0f) * in.data32[c][i] + (side ? side[i] : 0.0f);
  if (v->outputCount > 1)
    for (uint32_t i = 0; i < frames; ++i) process->audio_outputs[1].data32[0][i] = 1.0f;
  // One block it cannot do, half of it in the output already.
  if (in.data32[0][0] == 0.75f) return CLAP_PROCESS_ERROR;
  return CLAP_PROCESS_CONTINUE;
}
const void* pluginGetExtension(const clap_plugin_t* p, const char* id) {
  if (std::strcmp(self(p)->plugin.desc->id, kGrown.descriptor.id) == 0) {
    if (std::strcmp(id, CLAP_EXT_STATE) == 0) return &kState;
    if (std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) return &kNotes;
  }
  const char* which = self(p)->plugin.desc->id;
  if (std::strcmp(id, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS) == 0 && std::strstr(which, ".asks")) return &kConfigurable;
  if (std::strcmp(id, CLAP_EXT_SURROUND) == 0 && isFilm(p)) return &kSurround;
  if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS_CONFIG) == 0 && std::strstr(which, ".menu")) return &kMenu;
  if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) return &kPorts;
  if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) return &kParams;
  return nullptr;
}
void pluginOnMainThread(const clap_plugin_t*) {}

constexpr uint32_t kVariantCount = sizeof(kVariants) / sizeof(kVariants[0]);
uint32_t factoryCount(const clap_plugin_factory_t*) { return kVariantCount; }
const clap_plugin_descriptor_t* factoryDescriptor(const clap_plugin_factory_t*, uint32_t index) {
  return index < kVariantCount ? &kVariants[index].descriptor : nullptr;
}
const clap_plugin_t* factoryCreate(const clap_plugin_factory_t*, const clap_host_t* host,
                                   const char* id) {
  const Variant* variant = nullptr;
  for (const Variant& v : kVariants)
    if (id && std::strcmp(id, v.descriptor.id) == 0) variant = &v;
  if (!variant) return nullptr;
  auto* f = new Fixture();
  f->host = host;
  f->variant = variant;
  f->refusalsLeft = variant->refuseStarts;
  f->plugin.desc = &variant->descriptor;
  f->plugin.plugin_data = f;
  f->plugin.init = pluginInit;
  f->plugin.destroy = pluginDestroy;
  f->plugin.activate = pluginActivate;
  f->plugin.deactivate = pluginDeactivate;
  f->plugin.start_processing = pluginStartProcessing;
  f->plugin.stop_processing = pluginStopProcessing;
  f->plugin.reset = pluginReset;
  f->plugin.process = pluginProcess;
  f->plugin.get_extension = pluginGetExtension;
  f->plugin.on_main_thread = pluginOnMainThread;
  return &f->plugin;
}
const clap_plugin_factory_t kFactory = {factoryCount, factoryDescriptor, factoryCreate};

bool entryInit(const char*) { return true; }
void entryDeinit() {}
const void* entryGetFactory(const char* id) {
  return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kFactory : nullptr;
}

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION_INIT,
    entryInit,
    entryDeinit,
    entryGetFactory,
};
