// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: an LV2 plugin that checks what its host gave it.
//
// Two of the core spec's MUSTs, which the SDK's own LV2 wrapper never leans
// on and so could not show:
//
//   - instantiate()'s bundle_path "MUST include the trailing directory
//     separator so that simply appending a filename will yield the path to
//     that file in the bundle". sonore/host.h passed it without one.
//   - every port must be connected before run() unless it is declared
//     lv2:connectionOptional. host.h connected control, audio and atom ports
//     and skipped the rest, so a CV port was left null.
//
// And one SHOULD: urid:map may be called from more than one thread -- a
// plugin's worker, its UI -- and jalv, the reference host, locks it. host.h's
// was a bare std::map. instantiate() maps from four threads at once and
// checks every answer.
//
// It records the bundle path it was given, every run() that finds a port
// unconnected, and every inconsistent mapping, in the process environment it
// shares with the test.
//
// A second plugin in the same binary, urn:sonore:test:lv2-atoms, has a MIDI
// atom input, a MIDI atom output and a "mode" control, and misbehaves on
// request the way other people's plugins do. The test writes its TTL into a
// bundle of its own, beside a copy of this binary, so the build's bundle
// stays as it is. Mode 0 echoes its input and counts every event timed at
// or past the end of the block; mode 1 writes nothing to its output; mode 2
// writes one event and then claims a sequence two gigabytes long. Its fourth
// port, a control OUTPUT, reports 0.25 + mode / 8 every block -- a meter, as
// far as anyone outside can tell -- for a bundle that declares it, and 1e10
// in mode 3. Mode 4 writes a state:StateChanged, as a plugin does whose state
// moved by itself.
//
// And an interface for it, urn:sonore:test:lv2-atoms#ui, in the same binary:
// it draws nothing and records every float port_event the host sends it, as
// SONORE_LV2_UI_PORT<index>, in thousandths.
//
// A third plugin, urn:sonore:test:lv2-echo, and its interface talk in atoms,
// as a plugin with a file browser or a state view does. Port 0 is an atom
// input and port 1 the notify output, both carrying urn:sonore:test:echo#
// message; ports 2 and 3 are MIDI in and out. The plugin hands every message
// that arrives on port 0 back out on port 1, and every MIDI event on port 3.
// Its interface, on each idle(), writes as many messages to port 0 as
// SONORE_LV2_ECHO_SEND asks, SONORE_LV2_ECHO_BYTES long, numbered from 1 --
// through write_function, as atom:eventTransfer -- and records the ones that
// come back through port_event. A message's body is its number, its length
// and a pattern made from the number, so each end checks it arrived whole.
// With SONORE_LV2_ECHO_CLOSE set, its next idle() answers 1 -- "the UI has
// been closed" -- and it counts every idle() and port_event the host makes
// on it after that, and every cleanup().
//
// A fourth, urn:sonore:test:lv2-options, is built the way the DPF framework
// builds its plugins: no instance without options:options, and its block
// size and rate read from them. It records what the host gave it.
//
// A fifth, urn:sonore:test:lv2-worker, does its slow work as LV2 samplers
// do: no instance without worker:schedule, a job from every run(), and the
// answers taken back in order in work_response().
//
// A sixth, urn:sonore:test:lv2-state, counts every time its state restore()
// meets its run() or its work() on another thread, which the state
// extension forbids.

//
// A ninth, urn:sonore:test:lv2-files, keeps a path in its state as LV2's own
// example sampler does: through state:mapPath, and without it save() and
// restore() answer LV2_STATE_ERR_NO_FEATURE. An instance starts with the path
// in SONORE_LV2_FILES_START, and records the one it restores in
// SONORE_LV2_FILES_NOW and what became of "kits/kick.wav" in _BESIDE.
//
// An eleventh, urn:sonore:test:lv2-ids, keeps URIDs in its state: a choice as
// an atom:URID, of the three it knows, and one of every kind of atom that has
// them inside. An instance starts with the choice in SONORE_LV2_IDS_START, and
// maps as many URIs of no use as SONORE_LV2_IDS_AHEAD before its own. What it
// restores is in SONORE_LV2_IDS_NOW: the choice, or -1 for a number that is
// none of the three, and whether the rest is what it would save.
//
// With SONORE_LV2_UI_TOUCH set, the lv2-atoms interface looks for its ports by
// name and the user has hold of "mode": taken, moved to 1, let go, and taken
// again. It records in SONORE_LV2_UI_FEATURES what it was given.
//
// It can be resized, up to 800x600: past that it says the size it takes
// through ui:resize, from inside the host's call, as an interface that is not
// this SDK's may. It refuses to be 13 wide.

#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/midi/midi.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

constexpr int kPorts = 5; // audio in, audio out, CV in, CV out, control in

void setVar(const char* name, const char* value) {
#if defined(_WIN32)
  SetEnvironmentVariableA(name, value);
#else
  setenv(name, value, 1);
#endif
}

int readVar(const char* name) {
  char text[32] = {0};
#if defined(_WIN32)
  GetEnvironmentVariableA(name, text, (DWORD) sizeof(text));
#else
  if (const char* v = std::getenv(name)) std::snprintf(text, sizeof(text), "%s", v);
#endif
  return std::atoi(text);
}

struct Fixture {
  float* ports[kPorts] = {};
};

/** Four threads map overlapping sets of URIs at once; each id must be
 *  nonzero, the same for the same URI, and different for different ones. */
int mapFromThreads(const LV2_URID_Map* map) {
  constexpr int kThreads = 4, kUris = 3000;
  std::vector<std::vector<LV2_URID>> ids(kThreads, std::vector<LV2_URID>(kUris, 0));
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      char uri[64];
      for (int i = 0; i < kUris; ++i) {
        const int which = (i * 7 + t * 13) % kUris; // the threads overlap in a different order
        std::snprintf(uri, sizeof(uri), "urn:sonore:test:uri:%d", which);
        ids[(size_t) t][(size_t) which] = map->map(map->handle, uri);
      }
    });
  }
  for (auto& th : threads) th.join();
  int bad = 0;
  std::vector<LV2_URID> seen;
  for (int i = 0; i < kUris; ++i) {
    const LV2_URID id = ids[0][(size_t) i];
    for (int t = 1; t < kThreads; ++t)
      if (ids[(size_t) t][(size_t) i] != id) ++bad;
    if (id == 0) ++bad;
    seen.push_back(id);
  }
  std::vector<LV2_URID> sorted = seen;
  std::sort(sorted.begin(), sorted.end());
  for (size_t i = 1; i < sorted.size(); ++i)
    if (sorted[i] == sorted[i - 1]) ++bad;
  return bad;
}

LV2_Handle instantiate(const LV2_Descriptor*, double, const char* bundlePath,
                       const LV2_Feature* const* features) {
  setVar("SONORE_LV2_FIXTURE_BUNDLE", bundlePath ? bundlePath : "(null)");
  const LV2_URID_Map* map = nullptr;
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, LV2_URID__map) == 0)
      map = static_cast<const LV2_URID_Map*>(features[i]->data);
  char text[32];
  std::snprintf(text, sizeof(text), "%d", map ? mapFromThreads(map) : -1);
  setVar("SONORE_LV2_FIXTURE_MAP_ERRORS", text);
  return new Fixture();
}

void connectPort(LV2_Handle h, uint32_t port, void* data) {
  if (port < (uint32_t) kPorts) static_cast<Fixture*>(h)->ports[port] = static_cast<float*>(data);
}

void run(LV2_Handle h, uint32_t frames) {
  auto* f = static_cast<Fixture*>(h);
  int missing = 0;
  for (int p = 0; p < kPorts; ++p)
    if (!f->ports[p]) ++missing;
  if (missing) {
    char text[32];
    std::snprintf(text, sizeof(text), "%d", readVar("SONORE_LV2_FIXTURE_UNCONNECTED") + missing);
    setVar("SONORE_LV2_FIXTURE_UNCONNECTED", text);
    return;
  }
  // A real plugin reads and writes every one of them, CV included.
  for (uint32_t i = 0; i < frames; ++i) {
    f->ports[1][i] = f->ports[0][i] * (1.0f + f->ports[2][i]) * *f->ports[4];
    f->ports[3][i] = f->ports[2][i];
  }
}

void cleanup(LV2_Handle h) { delete static_cast<Fixture*>(h); }

const LV2_Descriptor kDescriptor = {
    "urn:sonore:test:lv2-ports", instantiate, connectPort, nullptr, run, nullptr, cleanup, nullptr,
};

// ── urn:sonore:test:lv2-atoms ───────────────────────────────────────────────

/** LV2_Log_Log. */
struct Log {
  void* handle;
  int (*printf)(void*, LV2_URID, const char*, ...);
  int (*vprintf)(void*, LV2_URID, const char*, va_list);
};

struct Atoms {
  const LV2_Atom_Sequence* in = nullptr; // port 0
  LV2_Atom_Sequence* out = nullptr;      // port 1
  const float* mode = nullptr;           // port 2
  float* level = nullptr;                // port 3, where a bundle declares it
  LV2_URID sequence = 0, midiEvent = 0, object = 0, stateChanged = 0;
};

LV2_Handle instantiateAtoms(const LV2_Descriptor*, double, const char*,
                            const LV2_Feature* const* features) {
  const LV2_URID_Map* map = nullptr;
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, LV2_URID__map) == 0)
      map = static_cast<const LV2_URID_Map*>(features[i]->data);
  if (!map) return nullptr;
  auto* a = new Atoms();
  a->sequence = map->map(map->handle, LV2_ATOM__Sequence);
  a->midiEvent = map->map(map->handle, LV2_MIDI__MidiEvent);
  a->object = map->map(map->handle, LV2_ATOM__Object);
  a->stateChanged = map->map(map->handle, "http://lv2plug.in/ns/ext/state#StateChanged");
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, "http://lv2plug.in/ns/ext/log#log") == 0) {
      const auto* log = static_cast<const Log*>(features[i]->data);
      log->printf(log->handle, map->map(map->handle, "http://lv2plug.in/ns/ext/log#Warning"),
                  "%d atoms in %s\n", 3, "here");
    }
  return a;
}

void connectAtoms(LV2_Handle h, uint32_t port, void* data) {
  auto* a = static_cast<Atoms*>(h);
  if (port == 0) a->in = static_cast<const LV2_Atom_Sequence*>(data);
  if (port == 1) a->out = static_cast<LV2_Atom_Sequence*>(data);
  if (port == 2) a->mode = static_cast<const float*>(data);
  if (port == 3) a->level = static_cast<float*>(data);
}

void runAtoms(LV2_Handle h, uint32_t frames) {
  auto* a = static_cast<Atoms*>(h);
  if (!a->in || !a->out || !a->mode) return;
  char room[16];
  std::snprintf(room, sizeof(room), "%u", (unsigned) a->out->atom.size);
  setVar("SONORE_LV2_ATOMS_ROOM", room);
  const int mode = (int) *a->mode;
  // Mode 3 reports 1e10, which no uint32 holds: a bundle that names this
  // port "latency" has a plugin reporting a latency of no number of samples.
  if (a->level) *a->level = mode == 3 ? 1.0e10f : 0.25f + 0.125f * (float) mode;
  if (mode == 1) return; // nothing written: the host must not read last block's events again

  const uint32_t capacity = a->out->atom.size;
  a->out->atom.type = a->sequence;
  a->out->atom.size = (uint32_t) sizeof(LV2_Atom_Sequence_Body);
  a->out->body.unit = 0;
  a->out->body.pad = 0;
  uint8_t* outBody = reinterpret_cast<uint8_t*>(&a->out->body);
  auto append = [&](int64_t time, const uint8_t* bytes, uint32_t size, LV2_URID type = 0) {
    const uint32_t need = (uint32_t) sizeof(LV2_Atom_Event) + ((size + 7u) & ~7u);
    if (a->out->atom.size + need > capacity) return;
    auto* ev = reinterpret_cast<LV2_Atom_Event*>(outBody + a->out->atom.size);
    ev->time.frames = time;
    ev->body.type = type ? type : a->midiEvent;
    ev->body.size = size;
    std::memcpy(reinterpret_cast<uint8_t*>(ev) + sizeof(LV2_Atom_Event), bytes, size);
    a->out->atom.size += need;
  };

  int late = 0, midiBytes = 0;
  const uint8_t* inBody = reinterpret_cast<const uint8_t*>(&a->in->body);
  for (uint32_t offset = (uint32_t) sizeof(LV2_Atom_Sequence_Body);
       offset + sizeof(LV2_Atom_Event) <= a->in->atom.size;) {
    const auto* ev = reinterpret_cast<const LV2_Atom_Event*>(inBody + offset);
    if (ev->time.frames < 0 || ev->time.frames >= (int64_t) frames) ++late;
    if (mode == 0 && ev->body.type == a->midiEvent) midiBytes += (int) ev->body.size;
    if (mode == 0 && ev->body.type == a->midiEvent)
      append(ev->time.frames, reinterpret_cast<const uint8_t*>(ev) + sizeof(LV2_Atom_Event),
             ev->body.size);
    offset += (uint32_t) sizeof(LV2_Atom_Event) + ((ev->body.size + 7u) & ~7u);
  }
  if (midiBytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%d", midiBytes);
    setVar("SONORE_LV2_ATOMS_MIDI_BYTES", text);
  }
  if (late) {
    char text[32];
    std::snprintf(text, sizeof(text), "%d", readVar("SONORE_LV2_FIXTURE_LATE_EVENTS") + late);
    setVar("SONORE_LV2_FIXTURE_LATE_EVENTS", text);
  }

  if (mode == 4) {
    const uint32_t body[2] = {0, a->stateChanged};
    append(0, reinterpret_cast<const uint8_t*>(body), sizeof(body), a->object);
  }

  if (mode == 2) {
    // One honest event, then a size no buffer a host gave is that long: a
    // plugin's bug, and the host's to survive.
    const uint8_t on[3] = {0x90, 64, 100};
    append(0, on, 3);
    a->out->atom.size = 0x7FFFFFF0u;
  }
}

void cleanupAtoms(LV2_Handle h) { delete static_cast<Atoms*>(h); }

const LV2_Descriptor kAtomsDescriptor = {
    "urn:sonore:test:lv2-atoms", instantiateAtoms, connectAtoms, nullptr, runAtoms, nullptr,
    cleanupAtoms, nullptr,
};

// ── urn:sonore:test:lv2-atoms#ui ────────────────────────────────────────────
//
// The UI ABI spelled out here, as a host spells it: the extension's header is
// not part of the core package this SDK carries.

struct UiDescriptor {
  const char* URI;
  void* (*instantiate)(const UiDescriptor*, const char*, const char*,
                       void (*)(void*, uint32_t, uint32_t, uint32_t, const void*), void*, void**,
                       const LV2_Feature* const*);
  void (*cleanup)(void*);
  void (*port_event)(void*, uint32_t, uint32_t, uint32_t, const void*);
  const void* (*extension_data)(const char*);
};

struct UiPortMap {
  void* handle;
  uint32_t (*port_index)(void*, const char*);
};
struct UiTouch {
  void* handle;
  void (*touch)(void*, uint32_t, bool);
};

struct UiResize {
  void* handle;
  int (*ui_resize)(void*, int, int);
};
const UiResize* g_uiResize = nullptr;

void* uiInstantiate(const UiDescriptor*, const char*, const char*,
                    void (*write)(void*, uint32_t, uint32_t, uint32_t, const void*), void* controller,
                    void** widget, const LV2_Feature* const* features) {
  // Nothing drawn, nothing to embed, unless it is to be resized: a host takes
  // one with no widget for one with no size.
  static int face = 0;
  if (widget) *widget = readVar("SONORE_LV2_UI_SIZED") ? &face : nullptr;
  g_uiResize = nullptr;
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, "http://lv2plug.in/ns/extensions/ui#resize") == 0)
      g_uiResize = static_cast<const UiResize*>(features[i]->data);
  if (readVar("SONORE_LV2_UI_SIZED") && g_uiResize) g_uiResize->ui_resize(g_uiResize->handle, 400, 300);
  if (readVar("SONORE_LV2_UI_TOUCH")) {
    const UiPortMap* ports = nullptr;
    const UiTouch* touch = nullptr;
    std::string given;
    for (int i = 0; features && features[i]; ++i) {
      const std::string uri = features[i]->URI;
      if (uri == "http://lv2plug.in/ns/extensions/ui#idleInterface") given += "idle ";
      if (uri == "http://lv2plug.in/ns/extensions/ui#portMap") ports = static_cast<const UiPortMap*>(features[i]->data);
      if (uri == "http://lv2plug.in/ns/extensions/ui#touch") touch = static_cast<const UiTouch*>(features[i]->data);
    }
    if (ports) {
      given += "mode=" + std::to_string(ports->port_index(ports->handle, "mode"));
      given += ports->port_index(ports->handle, "no such port") == 0xFFFFFFFFu ? " none " : " some ";
    }
    if (touch) given += "touch";
    setVar("SONORE_LV2_UI_FEATURES", given.c_str());
    const float one = 1.0f;
    if (touch) touch->touch(touch->handle, 2, true);
    write(controller, 2, sizeof(one), 0, &one);
    if (touch) {
      touch->touch(touch->handle, 2, false);
      touch->touch(touch->handle, 2, false); // twice, as some do
      touch->touch(touch->handle, 77, true); // no port of its plugin's
      touch->touch(touch->handle, 2, true);
    }
  }
  return new int(0);
}
void uiCleanup(void* ui) { delete static_cast<int*>(ui); }
void uiPortEvent(void*, uint32_t port, uint32_t size, uint32_t format, const void* buffer) {
  if (format != 0 || size != sizeof(float) || !buffer) return;
  char name[48], text[32];
  std::snprintf(name, sizeof(name), "SONORE_LV2_UI_PORT%u", (unsigned) port);
  std::snprintf(text, sizeof(text), "%d", (int) (*static_cast<const float*>(buffer) * 1000.0f + 0.5f));
  setVar(name, text);
}
int uiResized(void*, int width, int height) {
  if (width == 13) return 1;
  if ((width > 800 || height > 600) && g_uiResize)
    g_uiResize->ui_resize(g_uiResize->handle, width > 800 ? 800 : width, height > 600 ? 600 : height);
  return 0;
}
const UiResize kUiResize = {nullptr, uiResized};
const void* uiExtension(const char* uri) {
  return std::strcmp(uri, "http://lv2plug.in/ns/extensions/ui#resize") == 0 ? &kUiResize : nullptr;
}

const UiDescriptor kUiDescriptor = {"urn:sonore:test:lv2-atoms#ui", uiInstantiate, uiCleanup,
                                    uiPortEvent, uiExtension};

// ── urn:sonore:test:lv2-echo ────────────────────────────────────────────────

const char* const kEchoMessage = "urn:sonore:test:echo#message";
constexpr uint32_t kEchoHeader = 8; // the number, then the length, before the pattern

uint8_t echoByte(uint32_t number, uint32_t i) { return (uint8_t) (number * 31u + i * 7u + 1u); }

/** A message's body: `length` bytes, its number and length first. */
void fillEcho(uint8_t* body, uint32_t number, uint32_t length) {
  std::memcpy(body, &number, 4);
  std::memcpy(body + 4, &length, 4);
  for (uint32_t i = kEchoHeader; i < length; ++i) body[i] = echoByte(number, i);
}
/** Its number if `body` is a whole message of `size` bytes, else 0. */
uint32_t checkEcho(const uint8_t* body, uint32_t size) {
  if (size < kEchoHeader) return 0;
  uint32_t number = 0, length = 0;
  std::memcpy(&number, body, 4);
  std::memcpy(&length, body + 4, 4);
  if (length != size || number == 0) return 0;
  for (uint32_t i = kEchoHeader; i < length; ++i)
    if (body[i] != echoByte(number, i)) return 0;
  return number;
}

void addVar(const char* name, int by) {
  char text[32];
  std::snprintf(text, sizeof(text), "%d", readVar(name) + by);
  setVar(name, text);
}

const LV2_URID_Map* findMap(const LV2_Feature* const* features) {
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, LV2_URID__map) == 0)
      return static_cast<const LV2_URID_Map*>(features[i]->data);
  return nullptr;
}

struct Echo {
  const LV2_Atom_Sequence* control = nullptr; // port 0
  LV2_Atom_Sequence* notify = nullptr;        // port 1
  const LV2_Atom_Sequence* midiIn = nullptr;  // port 2
  LV2_Atom_Sequence* midiOut = nullptr;       // port 3
  LV2_URID sequence = 0, midiEvent = 0, message = 0;
};

LV2_Handle instantiateEcho(const LV2_Descriptor*, double, const char*,
                           const LV2_Feature* const* features) {
  const LV2_URID_Map* map = findMap(features);
  if (!map) return nullptr;
  auto* e = new Echo();
  e->sequence = map->map(map->handle, LV2_ATOM__Sequence);
  e->midiEvent = map->map(map->handle, LV2_MIDI__MidiEvent);
  e->message = map->map(map->handle, kEchoMessage);
  return e;
}

void connectEcho(LV2_Handle h, uint32_t port, void* data) {
  auto* e = static_cast<Echo*>(h);
  if (port == 0) e->control = static_cast<const LV2_Atom_Sequence*>(data);
  if (port == 1) e->notify = static_cast<LV2_Atom_Sequence*>(data);
  if (port == 2) e->midiIn = static_cast<const LV2_Atom_Sequence*>(data);
  if (port == 3) e->midiOut = static_cast<LV2_Atom_Sequence*>(data);
}

/** Every event of `in` whose type is `type`, appended to `out` at its time,
 *  `out` claimed first: a host reads back what the plugin wrote. Messages
 *  are checked and counted on the way. */
void echoEvents(const Echo* e, const LV2_Atom_Sequence* in, LV2_Atom_Sequence* out, LV2_URID type,
                uint32_t frames) {
  const uint32_t capacity = out->atom.size;
  out->atom.type = e->sequence;
  out->atom.size = (uint32_t) sizeof(LV2_Atom_Sequence_Body);
  out->body.unit = 0;
  out->body.pad = 0;
  if (in->atom.type != e->sequence) return;
  const uint8_t* inBody = reinterpret_cast<const uint8_t*>(&in->body);
  uint8_t* outBody = reinterpret_cast<uint8_t*>(&out->body);
  for (uint32_t offset = (uint32_t) sizeof(LV2_Atom_Sequence_Body);
       offset + sizeof(LV2_Atom_Event) <= in->atom.size;) {
    const auto* ev = reinterpret_cast<const LV2_Atom_Event*>(inBody + offset);
    const uint32_t need = (uint32_t) sizeof(LV2_Atom_Event) + ((ev->body.size + 7u) & ~7u);
    if (ev->time.frames < 0 || ev->time.frames >= (int64_t) frames) addVar("SONORE_LV2_ECHO_LATE", 1);
    if (ev->body.type == type) {
      if (type == e->message) {
        addVar("SONORE_LV2_ECHO_HEARD", 1);
        if (checkEcho(reinterpret_cast<const uint8_t*>(ev) + sizeof(LV2_Atom_Event), ev->body.size))
          addVar("SONORE_LV2_ECHO_INTACT", 1);
      }
      if (out->atom.size + need <= capacity) {
        std::memcpy(outBody + out->atom.size, ev, sizeof(LV2_Atom_Event) + ev->body.size);
        out->atom.size += need;
      } else {
        addVar("SONORE_LV2_ECHO_NO_ROOM", 1);
      }
    }
    offset += need;
  }
}

void runEcho(LV2_Handle h, uint32_t frames) {
  auto* e = static_cast<Echo*>(h);
  if (!e->control || !e->notify || !e->midiIn || !e->midiOut) {
    addVar("SONORE_LV2_ECHO_UNCONNECTED", 1);
    return;
  }
  echoEvents(e, e->control, e->notify, e->message, frames);
  echoEvents(e, e->midiIn, e->midiOut, e->midiEvent, frames);
}

void cleanupEcho(LV2_Handle h) { delete static_cast<Echo*>(h); }

const LV2_Descriptor kEchoDescriptor = {
    "urn:sonore:test:lv2-echo", instantiateEcho, connectEcho, nullptr, runEcho, nullptr,
    cleanupEcho, nullptr,
};

// ── urn:sonore:test:lv2-options ─────────────────────────────────────────────
//
// A plugin built the way the DPF framework builds them -- a large share of
// the LV2 plugins there are: it refuses to instantiate without options:options
// and reads its block size and rate from the options. It records what it was
// given: SONORE_LV2_OPTIONS_MAX and _MIN (block lengths), _RATE (Hz),
// _SEQUENCE (bufsz:sequenceSize), _BOUNDED (bufsz:boundedBlockLength was
// there) and _UNMAP (urid:unmap gave the map's URIs back). The option struct
// is declared here, as options.h has it: the header is not vendored.

struct OptionsOption {
  uint32_t context;
  uint32_t subject;
  LV2_URID key;
  uint32_t size;
  LV2_URID type;
  const void* value;
};

struct OptionsPlugin {
  const float* in = nullptr;
  float* out = nullptr;
};

LV2_Handle instantiateOptions(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features) {
  const LV2_URID_Map* map = nullptr;
  const LV2_URID_Unmap* unmap = nullptr;
  const OptionsOption* options = nullptr;
  bool bounded = false;
  for (int i = 0; features && features[i]; ++i) {
    const char* uri = features[i]->URI;
    if (std::strcmp(uri, LV2_URID__map) == 0) map = static_cast<const LV2_URID_Map*>(features[i]->data);
    if (std::strcmp(uri, LV2_URID__unmap) == 0)
      unmap = static_cast<const LV2_URID_Unmap*>(features[i]->data);
    if (std::strcmp(uri, "http://lv2plug.in/ns/ext/options#options") == 0)
      options = static_cast<const OptionsOption*>(features[i]->data);
    if (std::strcmp(uri, "http://lv2plug.in/ns/ext/buf-size#boundedBlockLength") == 0) bounded = true;
  }
  if (!map || !options) return nullptr; // "Options feature missing, cannot continue!"
  const LV2_URID atomInt = map->map(map->handle, LV2_ATOM__Int);
  const LV2_URID atomFloat = map->map(map->handle, LV2_ATOM__Float);
  const LV2_URID maxKey = map->map(map->handle, "http://lv2plug.in/ns/ext/buf-size#maxBlockLength");
  const LV2_URID minKey = map->map(map->handle, "http://lv2plug.in/ns/ext/buf-size#minBlockLength");
  const LV2_URID seqKey = map->map(map->handle, "http://lv2plug.in/ns/ext/buf-size#sequenceSize");
  const LV2_URID rateKey = map->map(map->handle, "http://lv2plug.in/ns/ext/parameters#sampleRate");
  char text[32];
  for (const OptionsOption* o = options; o->key != 0 || o->value != nullptr; ++o) {
    const char* name = o->key == maxKey   ? "SONORE_LV2_OPTIONS_MAX"
                       : o->key == minKey ? "SONORE_LV2_OPTIONS_MIN"
                       : o->key == seqKey ? "SONORE_LV2_OPTIONS_SEQUENCE"
                       : o->key == rateKey ? "SONORE_LV2_OPTIONS_RATE"
                                           : nullptr;
    if (!name || !o->value) continue;
    if (o->type == atomInt && o->size == sizeof(int32_t))
      std::snprintf(text, sizeof(text), "%d", (int) *static_cast<const int32_t*>(o->value));
    else if (o->type == atomFloat && o->size == sizeof(float))
      std::snprintf(text, sizeof(text), "%d", (int) *static_cast<const float*>(o->value));
    else
      continue;
    setVar(name, text);
  }
  setVar("SONORE_LV2_OPTIONS_BOUNDED", bounded ? "1" : "0");
  const LV2_URID probe = map->map(map->handle, "urn:sonore:test:lv2-options#probe");
  const char* back = unmap ? unmap->unmap(unmap->handle, probe) : nullptr;
  setVar("SONORE_LV2_OPTIONS_UNMAP",
         back && std::strcmp(back, "urn:sonore:test:lv2-options#probe") == 0 ? "1" : "0");
  return new OptionsPlugin();
}

void connectOptions(LV2_Handle h, uint32_t port, void* data) {
  auto* p = static_cast<OptionsPlugin*>(h);
  if (port == 0) p->in = static_cast<const float*>(data);
  if (port == 1) p->out = static_cast<float*>(data);
}

void runOptions(LV2_Handle h, uint32_t frames) {
  auto* p = static_cast<OptionsPlugin*>(h);
  if (p->in && p->out)
    for (uint32_t i = 0; i < frames; ++i) p->out[i] = p->in[i];
}

void cleanupOptions(LV2_Handle h) { delete static_cast<OptionsPlugin*>(h); }

const LV2_Descriptor kOptionsDescriptor = {
    "urn:sonore:test:lv2-options", instantiateOptions, connectOptions, nullptr, runOptions, nullptr,
    cleanupOptions, nullptr,
};

// ── urn:sonore:test:lv2-worker ──────────────────────────────────────────────
//
// A plugin that does its slow work the way LV2 samplers do: no instance
// without worker:schedule, a job scheduled from run(), done on the host's
// worker, and the answer taken back in work_response() before the next
// run(). Each run() schedules job N (a 4-byte number); work() answers N + 1000.
// It records SONORE_LV2_WORKER_RESPONSES (answers taken, which must arrive
// in order), _BAD (an answer out of order or wrong), _OFF_THREAD (work() ran
// on a thread that is not run()'s), _END_RUNS (end_run() calls) and _RUNS.
// The worker ABI is declared here, as lv2_host_test does.

using WorkStatus = uint32_t; // LV2_Worker_Status: 0 success, 2 no space
using WorkRespond = WorkStatus (*)(void*, uint32_t, const void*);
struct WorkSchedule {
  void* handle;
  WorkStatus (*schedule_work)(void*, uint32_t, const void*);
};
struct WorkInterface {
  WorkStatus (*work)(LV2_Handle, WorkRespond, void*, uint32_t, const void*);
  WorkStatus (*work_response)(LV2_Handle, uint32_t, const void*);
  WorkStatus (*end_run)(LV2_Handle);
};

struct WorkerPlugin {
  const WorkSchedule* schedule = nullptr;
  const float* in = nullptr;
  float* out = nullptr;
  uint32_t scheduled = 0, answered = 0;
  int endRuns = 0;
  // Atomic: written by every run() while the worker reads it for the job
  // before, which is a race the fixture would otherwise bring to every
  // ThreadSanitizer run of the host.
  std::atomic<std::thread::id> runThread{std::thread::id()};
};

LV2_Handle instantiateWorker(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features) {
  const WorkSchedule* schedule = nullptr;
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, "http://lv2plug.in/ns/ext/worker#schedule") == 0)
      schedule = static_cast<const WorkSchedule*>(features[i]->data);
  if (!schedule) return nullptr;
  for (const char* name : {"SONORE_LV2_WORKER_RESPONSES", "SONORE_LV2_WORKER_BAD",
                           "SONORE_LV2_WORKER_OFF_THREAD", "SONORE_LV2_WORKER_END_RUNS",
                           "SONORE_LV2_WORKER_RUNS"})
    setVar(name, "0");
  auto* p = new WorkerPlugin();
  p->schedule = schedule;
  return p;
}

void connectWorker(LV2_Handle h, uint32_t port, void* data) {
  auto* p = static_cast<WorkerPlugin*>(h);
  if (port == 0) p->in = static_cast<const float*>(data);
  if (port == 1) p->out = static_cast<float*>(data);
}

void setCount(const char* name, int value) {
  char text[32];
  std::snprintf(text, sizeof(text), "%d", value);
  setVar(name, text);
}

void runWorker(LV2_Handle h, uint32_t frames) {
  auto* p = static_cast<WorkerPlugin*>(h);
  p->runThread = std::this_thread::get_id();
  if (p->in && p->out)
    for (uint32_t i = 0; i < frames; ++i) p->out[i] = p->in[i];
  const uint32_t job = ++p->scheduled;
  p->schedule->schedule_work(p->schedule->handle, sizeof(job), &job);
  setCount("SONORE_LV2_WORKER_RUNS", (int) p->scheduled);
}

WorkStatus workWorker(LV2_Handle h, WorkRespond respond, void* handle, uint32_t size, const void* data) {
  auto* p = static_cast<WorkerPlugin*>(h);
  if (std::this_thread::get_id() != p->runThread.load()) setVar("SONORE_LV2_WORKER_OFF_THREAD", "1");
  uint32_t job = 0;
  if (size == sizeof(job)) std::memcpy(&job, data, sizeof(job));
  const uint32_t answer = job + 1000;
  return respond(handle, sizeof(answer), &answer);
}

WorkStatus workResponse(LV2_Handle h, uint32_t size, const void* data) {
  auto* p = static_cast<WorkerPlugin*>(h);
  uint32_t answer = 0;
  if (size == sizeof(answer)) std::memcpy(&answer, data, sizeof(answer));
  if (answer != p->answered + 1 + 1000) setCount("SONORE_LV2_WORKER_BAD", readVar("SONORE_LV2_WORKER_BAD") + 1);
  ++p->answered;
  setCount("SONORE_LV2_WORKER_RESPONSES", (int) p->answered);
  return 0;
}

WorkStatus endRunWorker(LV2_Handle h) {
  auto* p = static_cast<WorkerPlugin*>(h);
  setCount("SONORE_LV2_WORKER_END_RUNS", ++p->endRuns);
  return 0;
}

const WorkInterface kWorkInterface = {workWorker, workResponse, endRunWorker};

const void* workerExtension(const char* uri) {
  return std::strcmp(uri, "http://lv2plug.in/ns/ext/worker#interface") == 0 ? &kWorkInterface : nullptr;
}

void cleanupWorker(LV2_Handle h) { delete static_cast<WorkerPlugin*>(h); }

const LV2_Descriptor kWorkerDescriptor = {
    "urn:sonore:test:lv2-worker", instantiateWorker, connectWorker, nullptr, runWorker, nullptr,
    cleanupWorker, workerExtension,
};

// ── urn:sonore:test:lv2-state ───────────────────────────────────────────────
//
// A plugin whose state restore must have the instance to itself, as the
// state extension says of restore(): it "MUST NOT be called concurrently
// with any other function on the same plugin instance". This one rebuilds
// in restore() what run() reads, as a sampler swapping its sample does, and
// takes a couple of milliseconds over it. Its run() and its worker's work()
// mark themselves busy; every one of them that finds a restore() under way,
// and every restore() that finds one of them busy, is an overlap, counted in
// SONORE_LV2_STATE_OVERLAPS. SONORE_LV2_STATE_RESTORES counts restores and
// SONORE_LV2_STATE_RUNS, on cleanup, runs. It saves one property, and
// schedules a job from every run(). Its activate() and deactivate() -- which
// LV2 puts in the instantiation class, beside nothing else either -- count
// as busy too, and SONORE_LV2_STATE_ACTIVATIONS counts activations. Nor may
// they be called beside its save(), which takes a moment for that.

struct StatePlugin {
  const WorkSchedule* schedule = nullptr;
  const float* in = nullptr;
  float* out = nullptr;
  LV2_URID key = 0, type = 0;
  std::atomic<int> busy{0};      // inside run() or work()
  std::atomic<int> restoring{0}; // inside restore()
  std::atomic<int> saving{0};    // inside save()
  std::atomic<int> overlaps{0};
  std::atomic<int> runs{0};
  std::atomic<int> activations{0};
  int restores = 0;
};

LV2_Handle instantiateState(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features) {
  const WorkSchedule* schedule = nullptr;
  const LV2_URID_Map* map = nullptr;
  for (int i = 0; features && features[i]; ++i) {
    if (std::strcmp(features[i]->URI, "http://lv2plug.in/ns/ext/worker#schedule") == 0)
      schedule = static_cast<const WorkSchedule*>(features[i]->data);
    if (std::strcmp(features[i]->URI, LV2_URID__map) == 0)
      map = static_cast<const LV2_URID_Map*>(features[i]->data);
  }
  if (!schedule || !map) return nullptr;
  setVar("SONORE_LV2_STATE_OVERLAPS", "0");
  setVar("SONORE_LV2_STATE_RESTORES", "0");
  auto* p = new StatePlugin();
  p->schedule = schedule;
  p->key = map->map(map->handle, "urn:sonore:test:lv2-state#sample");
  p->type = map->map(map->handle, LV2_ATOM__Int);
  return p;
}

void connectState(LV2_Handle h, uint32_t port, void* data) {
  auto* p = static_cast<StatePlugin*>(h);
  if (port == 0) p->in = static_cast<const float*>(data);
  if (port == 1) p->out = static_cast<float*>(data);
}

void runState(LV2_Handle h, uint32_t frames) {
  auto* p = static_cast<StatePlugin*>(h);
  p->busy.fetch_add(1);
  if (p->restoring.load()) p->overlaps.fetch_add(1);
  p->runs.fetch_add(1);
  if (p->in && p->out)
    for (uint32_t i = 0; i < frames; ++i) p->out[i] = p->in[i];
  const uint32_t job = 1;
  p->schedule->schedule_work(p->schedule->handle, sizeof(job), &job);
  if (p->restoring.load()) p->overlaps.fetch_add(1);
  p->busy.fetch_sub(1);
}

WorkStatus workState(LV2_Handle h, WorkRespond, void*, uint32_t, const void*) {
  auto* p = static_cast<StatePlugin*>(h);
  p->busy.fetch_add(1);
  if (p->restoring.load()) p->overlaps.fetch_add(1);
  std::this_thread::sleep_for(std::chrono::microseconds(200));
  if (p->restoring.load()) p->overlaps.fetch_add(1);
  p->busy.fetch_sub(1);
  return 0;
}

LV2_State_Status saveStatePlugin(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle handle,
                                 uint32_t, const LV2_Feature* const*) {
  auto* p = static_cast<StatePlugin*>(h);
  const int32_t sample = 7;
  p->saving.store(1);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  p->saving.store(0);
  return store(handle, p->key, &sample, sizeof(sample), p->type,
               LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}

LV2_State_Status restoreStatePlugin(LV2_Handle h, LV2_State_Retrieve_Function retrieve,
                                    LV2_State_Handle handle, uint32_t, const LV2_Feature* const*) {
  auto* p = static_cast<StatePlugin*>(h);
  p->restoring.store(1);
  if (p->busy.load()) p->overlaps.fetch_add(1);
  size_t size = 0;
  uint32_t type = 0, flags = 0;
  retrieve(handle, p->key, &size, &type, &flags);
  std::this_thread::sleep_for(std::chrono::milliseconds(2));
  if (p->busy.load()) p->overlaps.fetch_add(1);
  p->restoring.store(0);
  setCount("SONORE_LV2_STATE_RESTORES", ++p->restores);
  setCount("SONORE_LV2_STATE_OVERLAPS", p->overlaps.load());
  return LV2_STATE_SUCCESS;
}

const LV2_State_Interface kStateInterface = {saveStatePlugin, restoreStatePlugin};
const WorkInterface kStateWorkInterface = {workState, nullptr, nullptr};

const void* stateExtension(const char* uri) {
  if (std::strcmp(uri, LV2_STATE__interface) == 0) return &kStateInterface;
  if (std::strcmp(uri, "http://lv2plug.in/ns/ext/worker#interface") == 0) return &kStateWorkInterface;
  return nullptr;
}

void cleanupState(LV2_Handle h) {
  auto* p = static_cast<StatePlugin*>(h);
  setCount("SONORE_LV2_STATE_OVERLAPS", p->overlaps.load());
  setCount("SONORE_LV2_STATE_RUNS", p->runs.load());
  delete p;
}

/** activate() and deactivate(): busy like run(), and an overlap if a
 *  restore(), a save() or a work() is under way -- any of them. */
void instantiationClassCall(LV2_Handle h) {
  auto* p = static_cast<StatePlugin*>(h);
  if (p->busy.fetch_add(1) != 0 || p->restoring.load() || p->saving.load()) p->overlaps.fetch_add(1);
  // A spin, not a sleep: Windows sleeps a millisecond or more for any
  // request, and that is the audio thread's time here.
  const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
  while (std::chrono::steady_clock::now() < until) {
  }
  if (p->restoring.load() || p->saving.load()) p->overlaps.fetch_add(1);
  p->busy.fetch_sub(1);
}
void activateState(LV2_Handle h) {
  instantiationClassCall(h);
  setCount("SONORE_LV2_STATE_ACTIVATIONS", ++static_cast<StatePlugin*>(h)->activations);
}
void deactivateState(LV2_Handle h) { instantiationClassCall(h); }

const LV2_Descriptor kStateDescriptor = {
    "urn:sonore:test:lv2-state", instantiateState, connectState, activateState, runState,
    deactivateState, cleanupState, stateExtension,
};

// ── urn:sonore:test:lv2-settings ────────────────────────────────────────────
//
// A plugin with settings that are no port, as a sampler has: a path, a number
// and a counter it moves itself, by patch:Set and patch:Get on port 0 and
// patch:Put on port 1. It answers a Get with all of them, keeps the path and
// the number in its state, and with SONORE_LV2_SETTINGS_PICK set takes a path
// of its own choosing at the next block and says so with a patch:Set.

struct Settings {
  const LV2_Atom_Sequence* in = nullptr;
  LV2_Atom_Sequence* out = nullptr;
  LV2_URID object, sequence, get, put, set, property, value, body, urid, path, single, integer;
  LV2_URID sample, depth, blocks;
  char file[4100] = {0};
  float level = 0.25f;
  int32_t count = 0;
};

LV2_Handle instantiateSettings(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features) {
  const LV2_URID_Map* map = findMap(features);
  if (!map) return nullptr;
  auto* s = new Settings();
  const auto id = [map](const char* uri) { return map->map(map->handle, uri); };
  s->object = id(LV2_ATOM__Object);
  s->sequence = id(LV2_ATOM__Sequence);
  s->urid = id(LV2_ATOM__URID);
  s->path = id(LV2_ATOM__Path);
  s->single = id(LV2_ATOM__Float);
  s->integer = id(LV2_ATOM__Int);
  s->get = id("http://lv2plug.in/ns/ext/patch#Get");
  s->put = id("http://lv2plug.in/ns/ext/patch#Put");
  s->set = id("http://lv2plug.in/ns/ext/patch#Set");
  s->property = id("http://lv2plug.in/ns/ext/patch#property");
  s->value = id("http://lv2plug.in/ns/ext/patch#value");
  s->body = id("http://lv2plug.in/ns/ext/patch#body");
  s->sample = id("urn:sonore:test:lv2-settings#sample");
  s->depth = id("urn:sonore:test:lv2-settings#depth");
  s->blocks = id("urn:sonore:test:lv2-settings#blocks");
  return s;
}

void connectSettings(LV2_Handle h, uint32_t port, void* data) {
  auto* s = static_cast<Settings*>(h);
  if (port == 0) s->in = static_cast<const LV2_Atom_Sequence*>(data);
  if (port == 1) s->out = static_cast<LV2_Atom_Sequence*>(data);
}

/** One property of an object, padded to 8, at `at`. */
uint8_t* putProperty(uint8_t* at, LV2_URID key, LV2_URID type, const void* data, uint32_t size) {
  LV2_Atom_Property_Body p{};
  p.key = key;
  p.value.size = size;
  p.value.type = type;
  std::memcpy(at, &p, sizeof(p));
  std::memset(at + sizeof(p), 0, (size + 7u) & ~7u);
  std::memcpy(at + sizeof(p), data, size);
  return at + sizeof(p) + ((size + 7u) & ~7u);
}

void runSettings(LV2_Handle h, uint32_t) {
  auto* s = static_cast<Settings*>(h);
  bool asked = false, said = false;
  const auto* body = reinterpret_cast<const uint8_t*>(&s->in->body);
  for (uint32_t at = sizeof(LV2_Atom_Sequence_Body); at + sizeof(LV2_Atom_Event) <= s->in->atom.size;) {
    const auto* ev = reinterpret_cast<const LV2_Atom_Event*>(body + at);
    at += (uint32_t) sizeof(LV2_Atom_Event) + ((ev->body.size + 7u) & ~7u);
    if (ev->body.type != s->object) continue;
    const auto* object = reinterpret_cast<const uint8_t*>(ev + 1);
    const LV2_URID kind = reinterpret_cast<const LV2_Atom_Object_Body*>(object)->otype;
    if (kind == s->get) asked = true;
    if (kind != s->set) continue;
    LV2_URID key = 0;
    for (uint32_t p = sizeof(LV2_Atom_Object_Body); p < ev->body.size;) {
      const auto* prop = reinterpret_cast<const LV2_Atom_Property_Body*>(object + p);
      const uint32_t size = prop->value.size;
      p += (uint32_t) sizeof(LV2_Atom_Property_Body) + ((size + 7u) & ~7u);
      if (prop->key == s->property && prop->value.type == s->urid) std::memcpy(&key, prop + 1, sizeof(key));
      if (prop->key != s->value) continue;
      if (key == s->sample && prop->value.type == s->path && size <= sizeof(s->file)) {
        std::memcpy(s->file, prop + 1, size);
        setVar("SONORE_LV2_SETTINGS_FILE", s->file);
      }
      if (key == s->depth && prop->value.type == s->single) std::memcpy(&s->level, prop + 1, sizeof(float));
    }
  }
  ++s->count;
  if (readVar("SONORE_LV2_SETTINGS_PICK")) {
    setVar("SONORE_LV2_SETTINGS_PICK", "0");
    std::snprintf(s->file, sizeof(s->file), "/picked/in the window.wav");
    said = true;
  }
  s->out->atom.type = s->sequence;
  s->out->atom.size = sizeof(LV2_Atom_Sequence_Body);
  if (!asked && !said) return;
  auto* ev = reinterpret_cast<LV2_Atom_Event*>(reinterpret_cast<uint8_t*>(&s->out->body) +
                                               sizeof(LV2_Atom_Sequence_Body));
  ev->time.frames = 0;
  ev->body.type = s->object;
  auto* object = reinterpret_cast<uint8_t*>(ev + 1);
  LV2_Atom_Object_Body header{};
  header.otype = asked ? s->put : s->set;
  std::memcpy(object, &header, sizeof(header));
  uint8_t* at = object + sizeof(header);
  const uint32_t length = (uint32_t) std::strlen(s->file) + 1;
  if (asked) {
    auto* whole = at; // patch:body, itself an object
    at += sizeof(LV2_Atom_Property_Body);
    LV2_Atom_Object_Body inner{};
    std::memcpy(at, &inner, sizeof(inner));
    at += sizeof(inner);
    at = putProperty(at, s->sample, s->path, s->file, length);
    at = putProperty(at, s->depth, s->single, &s->level, sizeof(float));
    at = putProperty(at, s->blocks, s->integer, &s->count, sizeof(int32_t));
    LV2_Atom_Property_Body p{};
    p.key = s->body;
    p.value.type = s->object;
    p.value.size = (uint32_t) (at - whole - sizeof(p));
    std::memcpy(whole, &p, sizeof(p));
  } else {
    at = putProperty(at, s->property, s->urid, &s->sample, sizeof(LV2_URID));
    at = putProperty(at, s->value, s->path, s->file, length);
  }
  ev->body.size = (uint32_t) (at - object);
  s->out->atom.size += (uint32_t) (sizeof(LV2_Atom_Event) + ev->body.size);
}

LV2_State_Status saveSettings(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle handle, uint32_t,
                              const LV2_Feature* const*) {
  auto* s = static_cast<Settings*>(h);
  store(handle, s->sample, s->file, std::strlen(s->file) + 1, s->path, LV2_STATE_IS_POD);
  return store(handle, s->depth, &s->level, sizeof(float), s->single, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}
LV2_State_Status restoreSettings(LV2_Handle h, LV2_State_Retrieve_Function retrieve, LV2_State_Handle handle,
                                 uint32_t, const LV2_Feature* const*) {
  auto* s = static_cast<Settings*>(h);
  size_t size = 0;
  uint32_t type = 0, flags = 0;
  const void* file = retrieve(handle, s->sample, &size, &type, &flags);
  if (file && type == s->path && size <= sizeof(s->file)) std::memcpy(s->file, file, size);
  const void* level = retrieve(handle, s->depth, &size, &type, &flags);
  if (level && type == s->single && size == sizeof(float)) std::memcpy(&s->level, level, size);
  return LV2_STATE_SUCCESS;
}
const LV2_State_Interface kSettingsState = {saveSettings, restoreSettings};
const void* settingsExtension(const char* uri) {
  return std::strcmp(uri, LV2_STATE__interface) == 0 ? &kSettingsState : nullptr;
}
void cleanupSettings(LV2_Handle h) { delete static_cast<Settings*>(h); }

const LV2_Descriptor kSettingsDescriptor = {
    "urn:sonore:test:lv2-settings", instantiateSettings, connectSettings, nullptr, runSettings, nullptr,
    cleanupSettings, settingsExtension,
};

// ── urn:sonore:test:lv2-echo#ui ─────────────────────────────────────────────

using UiWrite = void (*)(void*, uint32_t, uint32_t, uint32_t, const void*);

struct EchoUi {
  UiWrite write = nullptr;
  void* controller = nullptr;
  LV2_URID transfer = 0, message = 0, midiEvent = 0;
  uint32_t sent = 0, lastHeard = 0;
  /** Its idle() has said it is closed: nothing should reach it but cleanup(). */
  bool closed = false;
};

void* echoUiInstantiate(const UiDescriptor*, const char*, const char*, UiWrite write,
                        void* controller, void** widget, const LV2_Feature* const* features) {
  if (widget) *widget = nullptr;
  auto* ui = new EchoUi();
  ui->write = write;
  ui->controller = controller;
  // An interface that talks in atoms needs the host's urid:map to name
  // eventTransfer, and its own message type.
  const LV2_URID_Map* map = findMap(features);
  setVar("SONORE_LV2_ECHO_UI_MAP", map ? "1" : "0");
  if (map) {
    ui->transfer = map->map(map->handle, LV2_ATOM__eventTransfer);
    ui->message = map->map(map->handle, kEchoMessage);
    ui->midiEvent = map->map(map->handle, LV2_MIDI__MidiEvent);
  }
  return ui;
}
void echoUiCleanup(void* handle) {
  addVar("SONORE_LV2_ECHO_UI_CLEANUPS", 1);
  delete static_cast<EchoUi*>(handle);
}

/** What the host forwards from the plugin's atom outputs: one atom per
 *  event, as eventTransfer has it. Messages are checked and must come in
 *  the order they were sent; MIDI should never come at all. */
void echoUiPortEvent(void* handle, uint32_t port, uint32_t size, uint32_t format,
                     const void* buffer) {
  auto* ui = static_cast<EchoUi*>(handle);
  if (ui && ui->closed) addVar("SONORE_LV2_ECHO_EVENTS_AFTER_CLOSE", 1);
  if (!ui || format == 0 || !buffer) return;
  if (format != ui->transfer || size < sizeof(LV2_Atom)) {
    addVar("SONORE_LV2_ECHO_UI_ODD", 1);
    return;
  }
  const auto* atom = static_cast<const LV2_Atom*>(buffer);
  if (sizeof(LV2_Atom) + atom->size != size) {
    addVar("SONORE_LV2_ECHO_UI_ODD", 1);
    return;
  }
  if (atom->type == ui->midiEvent) addVar("SONORE_LV2_ECHO_UI_MIDI", 1);
  if (atom->type != ui->message || port != 1) return;
  const uint32_t number = checkEcho(reinterpret_cast<const uint8_t*>(atom + 1), atom->size);
  addVar("SONORE_LV2_ECHO_UI_GOT", 1);
  if (number == 0) return;
  addVar("SONORE_LV2_ECHO_UI_INTACT", 1);
  if (number <= ui->lastHeard) addVar("SONORE_LV2_ECHO_UI_DISORDER", 1);
  ui->lastHeard = number;
  char text[32];
  std::snprintf(text, sizeof(text), "%u", number);
  setVar("SONORE_LV2_ECHO_UI_LAST", text);
}

/** The host's tick: the messages the test asked for, written to port 0. */
int echoUiIdle(void* handle) {
  auto* ui = static_cast<EchoUi*>(handle);
  if (ui && ui->closed) {
    addVar("SONORE_LV2_ECHO_IDLE_AFTER_CLOSE", 1);
    return 1;
  }
  // Closed by its own hand -- a close box of its own, a crashed renderer --
  // which LV2 says through idle()'s answer.
  if (ui && readVar("SONORE_LV2_ECHO_CLOSE")) {
    setVar("SONORE_LV2_ECHO_CLOSE", "0");
    ui->closed = true;
    return 1;
  }
  const int count = readVar("SONORE_LV2_ECHO_SEND");
  setVar("SONORE_LV2_ECHO_SEND", "0");
  if (!ui || !ui->write || !ui->transfer) return 0;
  const int asked = readVar("SONORE_LV2_ECHO_BYTES");
  const uint32_t length = asked >= (int) kEchoHeader ? (uint32_t) asked : 40u;
  std::vector<uint8_t> atom(sizeof(LV2_Atom) + length);
  for (int k = 0; k < count; ++k) {
    auto* header = reinterpret_cast<LV2_Atom*>(atom.data());
    header->size = length;
    header->type = ui->message;
    fillEcho(atom.data() + sizeof(LV2_Atom), ++ui->sent, length);
    ui->write(ui->controller, 0, (uint32_t) atom.size(), ui->transfer, atom.data());
    // The buffer is the interface's own, and reused at once.
    std::memset(atom.data() + sizeof(LV2_Atom), 0, length);
  }
  return 0;
}
struct UiIdle {
  int (*idle)(void*);
};
const UiIdle kEchoUiIdle = {echoUiIdle};
const void* echoUiExtension(const char* uri) {
  return uri && std::strcmp(uri, "http://lv2plug.in/ns/extensions/ui#idleInterface") == 0
             ? &kEchoUiIdle
             : nullptr;
}

const UiDescriptor kEchoUiDescriptor = {"urn:sonore:test:lv2-echo#ui", echoUiInstantiate,
                                        echoUiCleanup, echoUiPortEvent, echoUiExtension};

// ── urn:sonore:test:lv2-files ───────────────────────────────────────────────

struct Files {
  const float* in = nullptr;
  float* out = nullptr;
  LV2_URID key = 0, path = 0;
  std::string file;
};
LV2_Handle instantiateFiles(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features) {
  const LV2_URID_Map* map = findMap(features);
  if (!map) return nullptr;
  auto* f = new Files();
  f->key = map->map(map->handle, "urn:sonore:test:lv2-files#sample");
  f->path = map->map(map->handle, LV2_ATOM__Path);
  char start[256] = {0};
#if defined(_WIN32)
  GetEnvironmentVariableA("SONORE_LV2_FILES_START", start, (DWORD) sizeof(start));
#else
  if (const char* v = std::getenv("SONORE_LV2_FILES_START")) std::snprintf(start, sizeof(start), "%s", v);
#endif
  f->file = start;
  return f;
}
void connectFiles(LV2_Handle h, uint32_t port, void* data) {
  auto* f = static_cast<Files*>(h);
  if (port == 0) f->in = static_cast<const float*>(data);
  if (port == 1) f->out = static_cast<float*>(data);
}
void runFiles(LV2_Handle h, uint32_t frames) {
  auto* f = static_cast<Files*>(h);
  if (f->in && f->out)
    for (uint32_t i = 0; i < frames; ++i) f->out[i] = f->in[i];
}
template <typename Data>
const Data* featureOf(const LV2_Feature* const* features, const char* uri) {
  for (int i = 0; features && features[i]; ++i)
    if (std::strcmp(features[i]->URI, uri) == 0) return static_cast<const Data*>(features[i]->data);
  return nullptr;
}
/** The host's string, given back the way it offers, or as from before that. */
std::string takePath(char* path, const LV2_State_Free_Path* give) {
  const std::string text = path ? path : "(null)";
  if (give) give->free_path(give->handle, path);
  return text;
}
LV2_State_Status saveFiles(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle handle, uint32_t,
                           const LV2_Feature* const* features) {
  auto* f = static_cast<Files*>(h);
  if (f->file.empty()) return LV2_STATE_SUCCESS;
  const auto* paths = featureOf<LV2_State_Map_Path>(features, LV2_STATE__mapPath);
  if (!paths) return LV2_STATE_ERR_NO_FEATURE;
  const std::string kept = takePath(paths->abstract_path(paths->handle, f->file.c_str()),
                                    featureOf<LV2_State_Free_Path>(features, LV2_STATE__freePath));
  return store(handle, f->key, kept.c_str(), kept.size() + 1, f->path, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}
LV2_State_Status restoreFiles(LV2_Handle h, LV2_State_Retrieve_Function retrieve, LV2_State_Handle handle, uint32_t,
                              const LV2_Feature* const* features) {
  auto* f = static_cast<Files*>(h);
  const auto* paths = featureOf<LV2_State_Map_Path>(features, LV2_STATE__mapPath);
  if (!paths) return LV2_STATE_ERR_NO_FEATURE;
  const auto* give = featureOf<LV2_State_Free_Path>(features, LV2_STATE__freePath);
  size_t size = 0;
  uint32_t type = 0, flags = 0;
  const auto* kept = static_cast<const char*>(retrieve(handle, f->key, &size, &type, &flags));
  if (!kept || type != f->path) return LV2_STATE_ERR_NO_PROPERTY;
  f->file = takePath(paths->absolute_path(paths->handle, kept), give);
  setVar("SONORE_LV2_FILES_NOW", f->file.c_str());
  setVar("SONORE_LV2_FILES_BESIDE", takePath(paths->absolute_path(paths->handle, "kits/kick.wav"), give).c_str());
  return LV2_STATE_SUCCESS;
}
const LV2_State_Interface kFilesState = {saveFiles, restoreFiles};
const void* filesExtension(const char* uri) {
  return std::strcmp(uri, LV2_STATE__interface) == 0 ? &kFilesState : nullptr;
}
void cleanupFiles(LV2_Handle h) { delete static_cast<Files*>(h); }
const LV2_Descriptor kFilesDescriptor = {
    "urn:sonore:test:lv2-files", instantiateFiles, connectFiles, nullptr, runFiles, nullptr,
    cleanupFiles, filesExtension,
};

// ── urn:sonore:test:lv2-speakers ────────────────────────────────────────────

/** Six in and six out, each out times its number, counted from one. */
struct Speakers {
  float* ports[12] = {};
};
LV2_Handle instantiateSpeakers(const LV2_Descriptor*, double, const char*, const LV2_Feature* const*) {
  return new Speakers();
}
void connectSpeakers(LV2_Handle h, uint32_t port, void* data) {
  if (port < 12) static_cast<Speakers*>(h)->ports[port] = static_cast<float*>(data);
}
void runSpeakers(LV2_Handle h, uint32_t frames) {
  auto* s = static_cast<Speakers*>(h);
  for (uint32_t c = 0; c < 6; ++c)
    for (uint32_t i = 0; s->ports[c] && s->ports[6 + c] && i < frames; ++i)
      s->ports[6 + c][i] = (float) (c + 1) * s->ports[c][i];
}
void cleanupSpeakers(LV2_Handle h) { delete static_cast<Speakers*>(h); }
const LV2_Descriptor kSpeakersDescriptor = {
    "urn:sonore:test:lv2-speakers", instantiateSpeakers, connectSpeakers, nullptr, runSpeakers, nullptr,
    cleanupSpeakers, nullptr,
};

// ── urn:sonore:test:lv2-sum ─────────────────────────────────────────────────

/** Two in and two out, both outs half the sum of the ins. */
struct Sum {
  float* ports[4] = {};
};
LV2_Handle instantiateSum(const LV2_Descriptor*, double, const char*, const LV2_Feature* const*) { return new Sum(); }
void connectSum(LV2_Handle h, uint32_t port, void* data) {
  if (port < 4) static_cast<Sum*>(h)->ports[port] = static_cast<float*>(data);
}
void runSum(LV2_Handle h, uint32_t frames) {
  float* const* p = static_cast<Sum*>(h)->ports;
  for (uint32_t i = 0; i < frames; ++i) p[2][i] = p[3][i] = 0.5f * (p[0][i] + p[1][i]);
}
void cleanupSum(LV2_Handle h) { delete static_cast<Sum*>(h); }
const LV2_Descriptor kSumDescriptor = {
    "urn:sonore:test:lv2-sum", instantiateSum, connectSum, nullptr, runSum, nullptr, cleanupSum, nullptr,
};

// ── urn:sonore:test:lv2-ids ─────────────────────────────────────────────────

struct Ids {
  LV2_URID choices[3] = {};
  LV2_URID choiceKey = 0, allKey = 0, urid = 0, vector = 0, tuple = 0, object = 0, blank = 0, sequence = 0,
           literal = 0, string = 0, single = 0, beats = 0;
  int choice = 0;
};
using Bytes = std::vector<uint8_t>;
void putWords(Bytes& out, std::initializer_list<uint32_t> words) {
  for (const uint32_t w : words) {
    const auto* at = reinterpret_cast<const uint8_t*>(&w);
    out.insert(out.end(), at, at + sizeof(w));
  }
}
/** An atom with its header, padded to 8. */
void putAtom(Bytes& out, LV2_URID type, const Bytes& body) {
  putWords(out, {(uint32_t) body.size(), type});
  out.insert(out.end(), body.begin(), body.end());
  out.resize((out.size() + 7u) & ~(size_t) 7u);
}
/** The body of an atom:Tuple with the rest in it. */
Bytes everyKind(const Ids& p) {
  const LV2_URID a = p.choices[0], b = p.choices[1], c = p.choices[2];
  const auto words = [](std::initializer_list<uint32_t> w) {
    Bytes out;
    putWords(out, w);
    return out;
  };
  Bytes literal = words({a, b});
  literal.push_back('x');
  Bytes object = words({a, b, c, a}); // its id and type, then a key and a context
  putAtom(object, p.literal, literal);
  putWords(object, {b, 0});
  putAtom(object, p.urid, words({c}));
  Bytes sequence = words({p.beats, 0, 0, 0}); // the unit and the padding, then a time
  putAtom(sequence, p.object, object);
  putWords(sequence, {1, 2}); // a time that looks like two of them
  putAtom(sequence, p.urid, words({b}));
  Bytes out;
  putAtom(out, p.string, {'n', 'o', 0});
  putAtom(out, p.vector, words({4, p.urid, c, a, b}));
  putAtom(out, p.vector, words({4, p.single, 1, 2})); // numbers, whatever else they could be
  putAtom(out, p.object, object);
  putAtom(out, p.blank, words({1, c, a, 0, 4, p.urid, b})); // the first is the number of the node
  putAtom(out, p.sequence, sequence);
  return out;
}
LV2_Handle instantiateIds(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* features) {
  const LV2_URID_Map* map = findMap(features);
  if (!map) return nullptr;
  const auto id = [map](const char* uri) { return map->map(map->handle, uri); };
  for (int i = 0; i < readVar("SONORE_LV2_IDS_AHEAD"); ++i) id(("urn:sonore:test:lv2-ids:" + std::to_string(i)).c_str());
  auto* p = new Ids();
  p->choices[0] = id("urn:sonore:test:lv2-ids#sine");
  p->choices[1] = id("urn:sonore:test:lv2-ids#saw");
  p->choices[2] = id("urn:sonore:test:lv2-ids#square");
  p->urid = id(LV2_ATOM__URID);
  p->vector = id(LV2_ATOM__Vector);
  p->tuple = id(LV2_ATOM__Tuple);
  p->object = id(LV2_ATOM__Object);
  p->blank = id(LV2_ATOM__Blank);
  p->sequence = id(LV2_ATOM__Sequence);
  p->literal = id(LV2_ATOM__Literal);
  p->string = id(LV2_ATOM__String);
  p->single = id(LV2_ATOM__Float);
  p->beats = id(LV2_ATOM__beatTime);
  p->choiceKey = id("urn:sonore:test:lv2-ids#choice");
  p->allKey = id("urn:sonore:test:lv2-ids#all");
  p->choice = (std::max)(0, (std::min)(2, readVar("SONORE_LV2_IDS_START")));
  return p;
}
LV2_State_Status saveIds(LV2_Handle h, LV2_State_Store_Function store, LV2_State_Handle handle, uint32_t,
                         const LV2_Feature* const*) {
  auto* p = static_cast<Ids*>(h);
  const Bytes all = everyKind(*p);
  store(handle, p->choiceKey, &p->choices[p->choice], sizeof(LV2_URID), p->urid,
        LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
  return store(handle, p->allKey, all.data(), all.size(), p->tuple, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE);
}
LV2_State_Status restoreIds(LV2_Handle h, LV2_State_Retrieve_Function retrieve, LV2_State_Handle handle, uint32_t,
                            const LV2_Feature* const*) {
  auto* p = static_cast<Ids*>(h);
  size_t size = 0;
  uint32_t type = 0, flags = 0;
  int choice = -1;
  const void* value = retrieve(handle, p->choiceKey, &size, &type, &flags);
  LV2_URID id = 0;
  if (value && type == p->urid && size == sizeof(id)) std::memcpy(&id, value, sizeof(id));
  for (int i = 0; i < 3; ++i)
    if (id == p->choices[i]) choice = i;
  if (choice >= 0) p->choice = choice;
  const Bytes all = everyKind(*p);
  value = retrieve(handle, p->allKey, &size, &type, &flags);
  const bool same = value && type == p->tuple && size == all.size() && std::memcmp(value, all.data(), size) == 0;
  setVar("SONORE_LV2_IDS_NOW", (std::to_string(choice) + (same ? " same" : " other")).c_str());
  return LV2_STATE_SUCCESS;
}
const LV2_State_Interface kIdsState = {saveIds, restoreIds};
const void* idsExtension(const char* uri) {
  return std::strcmp(uri, LV2_STATE__interface) == 0 ? &kIdsState : nullptr;
}
void cleanupIds(LV2_Handle h) { delete static_cast<Ids*>(h); }
void connectIds(LV2_Handle, uint32_t, void*) {}
void runIds(LV2_Handle, uint32_t) {}
const LV2_Descriptor kIdsDescriptor = {
    "urn:sonore:test:lv2-ids", instantiateIds, connectIds, nullptr, runIds, nullptr, cleanupIds, idsExtension,
};

} // namespace

// LV2_SYMBOL_EXPORT carries the extern "C" itself.
LV2_SYMBOL_EXPORT const LV2_Descriptor* lv2_descriptor(uint32_t index) {
  switch (index) {
    case 0: return &kDescriptor;
    case 1: return &kAtomsDescriptor;
    case 2: return &kEchoDescriptor;
    case 3: return &kOptionsDescriptor;
    case 4: return &kWorkerDescriptor;
    case 5: return &kStateDescriptor;
    case 6: return &kSettingsDescriptor;
    case 7: return &kSpeakersDescriptor;
    case 8: return &kFilesDescriptor;
    case 9: return &kSumDescriptor;
    case 10: return &kIdsDescriptor;
    default: return nullptr;
  }
}

LV2_SYMBOL_EXPORT const void* lv2ui_descriptor(uint32_t index) {
  return index == 0 ? &kUiDescriptor : (index == 1 ? &kEchoUiDescriptor : nullptr);
}
