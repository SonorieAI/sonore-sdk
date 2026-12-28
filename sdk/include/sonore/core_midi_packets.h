// SPDX-License-Identifier: Apache-2.0
// sonore/core_midi_packets.h — the packets of a CoreMIDI list, one at a time.
//
// Read by the byte. On Intel a packet begins wherever the one before it ended,
// at any address, and reading its fields through a pointer to a MIDIPacket --
// which Apple's own MIDIPacketNext does -- is undefined at an address that is
// not a multiple of four.
#pragma once

#if defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)

#include <CoreMIDI/CoreMIDI.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace sonore {
namespace detail {

/** `each(timeStamp, bytes, length)` for every packet of `list`, in order. */
template <typename Each>
inline void forEachMidiPacket(const MIDIPacketList* list, Each&& each) {
  if (!list) return;
  UInt32 count = 0;
  std::memcpy(&count, list, sizeof(count));
  const uint8_t* packet = (const uint8_t*) list + offsetof(MIDIPacketList, packet);
  for (UInt32 i = 0; i < count; ++i) {
    MIDITimeStamp when = 0;
    UInt16 length = 0;
    std::memcpy(&when, packet + offsetof(MIDIPacket, timeStamp), sizeof(when));
    std::memcpy(&length, packet + offsetof(MIDIPacket, length), sizeof(length));
    const uint8_t* const data = packet + offsetof(MIDIPacket, data);
    each(when, data, length);
    // Where MIDIPacketNext says the next one is: on ARM, at a multiple of four.
    packet = data + length;
#if defined(__arm__) || defined(__aarch64__)
    packet = (const uint8_t*) (((uintptr_t) packet + 3) & ~(uintptr_t) 3);
#endif
  }
}

} // namespace detail
} // namespace sonore

#endif
