// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: an LV2 plugin that knows only the specification.
//
// It has one atom input for MIDI and time:Position together, as most LV2
// instruments do, and writes what arrived there into its audio output: how
// many positions so far, how many notes so far, whether the last block's
// events came in time order, and the numbers of the last position as they
// stood in the atom, in LV2's own units.
#include <cstdint>
#include <cstring>
#include <new>

#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/midi/midi.h>
#include <lv2/urid/urid.h>

#define TIME "http://lv2plug.in/ns/ext/time#"

namespace {
const char* const kKeys[8] = {TIME "speed",    TIME "frame",       TIME "bar",
                              TIME "barBeat",  TIME "beat",        TIME "beatUnit",
                              TIME "beatsPerBar", TIME "beatsPerMinute"};
struct Self {
  const LV2_Atom_Sequence* in = nullptr;
  float* out = nullptr;
  LV2_URID object, position, midi, aLong, aInt, aFloat, aDouble, keys[8];
  float positions = 0.0f, notes = 0.0f, ordered = 1.0f, values[8] = {};
};

LV2_Handle instantiate(const LV2_Descriptor*, double, const char*, const LV2_Feature* const* f) {
  const LV2_URID_Map* map = nullptr;
  for (; f && *f; ++f)
    if (!std::strcmp((*f)->URI, LV2_URID__map)) map = (const LV2_URID_Map*) (*f)->data;
  if (!map) return nullptr;
  Self* s = new (std::nothrow) Self();
  if (!s) return nullptr;
  const auto id = [&](const char* uri) { return map->map(map->handle, uri); };
  s->object = id(LV2_ATOM__Object);
  s->position = id(TIME "Position");
  s->midi = id(LV2_MIDI__MidiEvent);
  s->aLong = id(LV2_ATOM__Long);
  s->aInt = id(LV2_ATOM__Int);
  s->aFloat = id(LV2_ATOM__Float);
  s->aDouble = id(LV2_ATOM__Double);
  for (int i = 0; i < 8; ++i) s->keys[i] = id(kKeys[i]);
  return s;
}
void connect(LV2_Handle h, uint32_t port, void* data) {
  Self* s = (Self*) h;
  if (port == 0) s->in = (const LV2_Atom_Sequence*) data;
  if (port == 1) s->out = (float*) data;
}
float number(const Self* s, const LV2_Atom* a) {
  const void* v = a + 1;
  if (a->type == s->aLong) return (float) *(const int64_t*) v;
  if (a->type == s->aInt) return (float) *(const int32_t*) v;
  if (a->type == s->aFloat) return *(const float*) v;
  if (a->type == s->aDouble) return (float) *(const double*) v;
  return -999.0f;
}
void run(LV2_Handle h, uint32_t frames) {
  Self* s = (Self*) h;
  if (!s->in || !s->out) return;
  const uint8_t* at = (const uint8_t*) (&s->in->body + 1);
  const uint8_t* end = (const uint8_t*) &s->in->body + s->in->atom.size;
  int64_t last = 0;
  while (at + sizeof(LV2_Atom_Event) <= end) {
    const LV2_Atom_Event* e = (const LV2_Atom_Event*) at;
    if (e->time.frames < last) s->ordered = 0.0f;
    last = e->time.frames;
    if (e->body.type == s->midi) s->notes += 1.0f;
    const LV2_Atom_Object_Body* o = (const LV2_Atom_Object_Body*) (e + 1);
    if (e->body.type == s->object && o->otype == s->position) {
      s->positions += 1.0f;
      for (float& v : s->values) v = -1.0f; // not in it
      const uint8_t* p = (const uint8_t*) (o + 1);
      const uint8_t* stop = (const uint8_t*) o + e->body.size;
      while (p + sizeof(LV2_Atom_Property_Body) <= stop) {
        const LV2_Atom_Property_Body* prop = (const LV2_Atom_Property_Body*) p;
        for (int i = 0; i < 8; ++i)
          if (prop->key == s->keys[i]) s->values[i] = number(s, &prop->value);
        p += sizeof(LV2_Atom_Property_Body) + ((prop->value.size + 7u) & ~7u);
      }
    }
    at += sizeof(LV2_Atom_Event) + ((e->body.size + 7u) & ~7u);
  }
  for (uint32_t i = 0; i < frames; ++i) s->out[i] = 0.0f;
  if (frames < 11) return;
  s->out[0] = s->positions;
  s->out[1] = s->notes;
  s->out[2] = s->ordered;
  for (int i = 0; i < 8; ++i) s->out[3 + i] = s->values[i];
}
void cleanup(LV2_Handle h) { delete (Self*) h; }

const LV2_Descriptor kDescriptor = {"urn:sonore:test:lv2-time", instantiate, connect, nullptr,
                                    run, nullptr, cleanup, nullptr};
} // namespace

LV2_SYMBOL_EXPORT const LV2_Descriptor* lv2_descriptor(uint32_t index) {
  return index == 0 ? &kDescriptor : nullptr;
}
