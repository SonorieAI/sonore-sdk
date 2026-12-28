// SPDX-License-Identifier: Apache-2.0
//
// Ogg Vorbis files written by hand, a field at a time.
//
// An encoder only writes files a decoder likes. These are the other kind: the
// whole file is valid, checksums and all, except for the one thing that is
// asked for. A few hundred bytes each, so the fuzzer's every flip lands on
// something the decoder reads.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace oggcraft {

enum class Flaw {
  None,
  CommentCount,   // more comments than 32 bits of byte count can hold
  HugeCodebook,   // entries times dimensions past 32 bits, expanded from a lattice
  HugeTable,      // the same, with the values written out
  EmptyCodebook,  // a codebook with no code in it, and then it is used
  LoudFloor,      // a floor value a hundred times what a floor can be
  SixteenSubmaps, // as many as four bits can say
  TinyPartitions, // sixteen channels of one-value partitions
  CrookedStep,    // vectors that do not come out even at the end of the block
};

/** Least significant bit first, the way Vorbis packs. */
struct Bits {
  std::vector<uint8_t> bytes;
  int used = 8;
  void put(uint32_t value, int count) {
    for (int i = 0; i < count; ++i) {
      if (used == 8) {
        bytes.push_back(0);
        used = 0;
      }
      if ((value >> i) & 1u) bytes.back() = (uint8_t) (bytes.back() | (1u << used));
      ++used;
    }
  }
  void text(const char* s) {
    while (*s) put((uint8_t) *s++, 8);
  }
};

inline void seal(uint8_t* page, size_t size) {
  for (int i = 22; i < 26; ++i) page[i] = 0;
  uint32_t crc = 0;
  for (size_t i = 0; i < size; ++i) {
    crc ^= (uint32_t) page[i] << 24;
    for (int b = 0; b < 8; ++b) crc = (crc << 1) ^ ((crc & 0x80000000u) ? 0x04c11db7u : 0u);
  }
  for (int i = 0; i < 4; ++i) page[22 + i] = (uint8_t) (crc >> (8 * i));
}

/** Puts every page's checksum right, so what a fuzzer did to the inside of one
 *  is decoded and not turned away at the door. */
inline void reseal(std::vector<uint8_t>* file) {
  std::vector<uint8_t>& b = *file;
  for (size_t at = 0; at + 27 <= b.size();) {
    if (b[at] != 'O' || b[at + 1] != 'g' || b[at + 2] != 'g' || b[at + 3] != 'S') {
      ++at;
      continue;
    }
    size_t size = 27 + (size_t) b[at + 26];
    if (at + size > b.size()) return;
    for (size_t i = 0; i < (size_t) b[at + 26]; ++i) size += b[at + 27 + i];
    if (at + size > b.size()) return;
    seal(b.data() + at, size);
    at += size;
  }
}

inline void page(std::vector<uint8_t>* out, const Bits& packet, int flags, uint32_t granule,
                 uint32_t number) {
  const size_t start = out->size(), n = packet.bytes.size();
  Bits h;
  h.text("OggS");
  h.put(0, 8);
  h.put((uint32_t) flags, 8);
  h.put(granule, 32);
  h.put(0, 32);
  h.put(7, 32); // whose stream it is
  h.put(number, 32);
  h.put(0, 32); // the checksum, below
  h.put((uint32_t) (n / 255 + 1), 8);
  for (size_t i = 0; i < n / 255; ++i) h.put(255, 8);
  h.put((uint32_t) (n % 255), 8);
  out->insert(out->end(), h.bytes.begin(), h.bytes.end());
  out->insert(out->end(), packet.bytes.begin(), packet.bytes.end());
  seal(out->data() + start, out->size() - start);
}

inline std::vector<uint8_t> file(Flaw flaw) {
  const int channels = flaw == Flaw::TinyPartitions ? 16 : 2;
  const int blockLog = flaw == Flaw::TinyPartitions ? 13 : 6;
  const uint32_t half = 1u << (blockLog - 1);
  const uint32_t one = (788u << 21) | 1u; // 1.0, as Vorbis writes a float
  std::vector<uint8_t> out;

  Bits id;
  id.put(1, 8);
  id.text("vorbis");
  id.put(0, 32);
  id.put((uint32_t) channels, 8);
  id.put(48000, 32);
  for (int i = 0; i < 3; ++i) id.put(0, 32);
  id.put((uint32_t) (blockLog | (blockLog << 4)), 8);
  id.put(1, 8);
  page(&out, id, 2, 0, 0);

  Bits comment;
  comment.put(3, 8);
  comment.text("vorbis");
  comment.put(4, 32);
  comment.text("hand");
  comment.put(flaw == Flaw::CommentCount ? 0x20000001u : 1u, 32);
  comment.put(3, 32);
  comment.text("A=b");
  comment.put(1, 8);
  page(&out, comment, 0, 0, 1);

  Bits s;
  s.put(5, 8);
  s.text("vorbis");
  const auto book = [&](uint32_t dimensions, uint32_t entries) {
    s.put(0x564342u, 24);
    s.put(dimensions, 16);
    s.put(entries, 24);
  };
  const auto same = [&](uint32_t entries, uint32_t length) { // all one length, in order
    int bits = 0;
    while ((entries >> bits) != 0) ++bits;
    s.put(1, 1);
    s.put(length - 1, 5);
    s.put(entries, bits);
  };
  s.put(3 - 1, 8);
  // 0 says which class a partition is.
  if (flaw == Flaw::EmptyCodebook) {
    book(1, 64);
    s.put(0, 1);
    s.put(1, 1);
    s.put(0, 32);
    s.put(0, 32);
  } else {
    book(1, 2);
    same(2, 1);
  }
  s.put(0, 4);
  // 1 is the vectors.
  if (flaw == Flaw::HugeCodebook) {
    book(13325, 80581); // four bytes each is four more than 32 bits hold
    same(80581, 17);
    s.put(1, 4);
    s.put(0, 32);
    s.put(one, 32);
    s.put(0, 4);
    s.put(0, 1);
    s.put(1, 1);
  } else if (flaw == Flaw::HugeTable) {
    book(32768, 131073);
    same(131073, 18);
    s.put(2, 4);
    s.put(0, 32);
    s.put(one, 32);
    s.put(0, 4);
    s.put(0, 1);
    for (int i = 0; i < 1024; ++i) s.put(0x55555555u, 32);
  } else {
    book(2, 2);
    same(2, 1);
    s.put(2, 4);
    s.put(0, 32);
    s.put(one, 32);
    s.put(1, 4);
    s.put(0, 1);
    for (uint32_t i = 0; i < 4; ++i) s.put(i & 3, 2);
  }
  // 2 is the floor's.
  if (flaw == Flaw::LoudFloor) {
    book(1, 32768);
    same(32768, 15);
  } else {
    book(1, 2);
    same(2, 1);
  }
  s.put(0, 4);

  s.put(0, 6);
  s.put(0, 16);
  // One floor point of its own, and the two every floor has. The second floor
  // is there to be numbered 1 when there is only one residue.
  s.put(2 - 1, 6);
  for (int i = 0; i < 2; ++i) {
    s.put(1, 16);
    s.put(1, 5);
    s.put(0, 4);
    s.put(0, 3);
    s.put(0, 2);
    s.put(2 + 1, 8);
    s.put(flaw == Flaw::LoudFloor ? 3 : 0, 2);
    s.put((uint32_t) blockLog, 4);
    s.put(half - 1, blockLog);
  }
  s.put(0, 6);
  s.put(2, 16);
  // From an odd place in odd lengths, the last vector has one value of room.
  s.put(flaw == Flaw::CrookedStep ? 1 : 0, 24);
  s.put(half * 2, 24);
  s.put((flaw == Flaw::TinyPartitions ? 1 : flaw == Flaw::CrookedStep ? 9 : 8) - 1, 24);
  s.put(0, 6);
  s.put(0, 8);
  s.put(1, 3);
  s.put(0, 1);
  s.put(1, 8);

  const int submaps = flaw == Flaw::SixteenSubmaps ? 16 : 1;
  s.put(0, 6);
  s.put(0, 16);
  s.put(submaps > 1, 1);
  if (submaps > 1) s.put((uint32_t) submaps - 1, 4);
  s.put(0, 1);
  s.put(0, 2);
  if (submaps > 1)
    for (int i = 0; i < channels; ++i) s.put(0, 4);
  for (int i = 0; i < submaps; ++i) {
    s.put(0, 8);
    s.put(submaps > 1 && i == submaps - 1 ? 1 : 0, 8);
    s.put(0, 8);
  }
  s.put(0, 6);
  s.put(0, 1);
  s.put(0, 16);
  s.put(0, 16);
  s.put(0, 8);
  s.put(1, 1);
  page(&out, s, 0, 0, 2);

  uint32_t dice = 0x2545F491u;
  const int packets = 6;
  for (int p = 0; p < packets; ++p) {
    Bits a;
    a.put(0, 1);
    for (int c = 0; c < channels; ++c) {
      a.put(1, 1);
      const int bits = flaw == Flaw::LoudFloor ? 6 : 8;
      a.put(10, bits);
      a.put(11, bits);
      // The largest value there is: its code is all ones.
      a.put(flaw == Flaw::LoudFloor ? 0x7fffu : 0u, flaw == Flaw::LoudFloor ? 15 : 1);
    }
    for (int i = 0; i < (flaw == Flaw::TinyPartitions ? 4000 : 60); ++i) {
      dice = dice * 1664525u + 1013904223u;
      a.put(dice >> 16, 16);
    }
    page(&out, a, p + 1 == packets ? 4 : 0, (uint32_t) p * half, (uint32_t) (3 + p));
  }
  return out;
}

} // namespace oggcraft
