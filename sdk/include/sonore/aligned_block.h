// SPDX-License-Identifier: Apache-2.0
// sonore/aligned_block.h — memory for a plugin instance, aligned as its DSP
// asked.
//
// A wrapper makes the instance itself, because the host lets go of it through
// a C function and not with delete. malloc() is for what needs sixteen bytes
// and no more: a DSP with an alignas(32) buffer in it, or a member on a cache
// line of its own, was put wherever, and the first aligned AVX load in it
// ended the host. That it is often on the right address by luck is what hid it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace sonore {
namespace detail {

/** `size` bytes, uninitialised, or null. The one `offset` in is on a multiple
 *  of `alignment`, which is a power of two. Given back with
 *  freeAlignedBlock(), never free(). */
inline void* allocateAlignedBlock(size_t size, size_t alignment, size_t offset = 0) {
  if (alignment < alignof(std::max_align_t)) alignment = alignof(std::max_align_t);
  const size_t extra = alignment + sizeof(void*);
  if (size > SIZE_MAX - extra) return nullptr;
  void* const whole = std::malloc(size + extra);
  if (!whole) return nullptr;
  const uintptr_t first = (uintptr_t) whole + sizeof(void*) + offset;
  const uintptr_t aligned = (first + alignment - 1) & ~(uintptr_t) (alignment - 1);
  unsigned char* const block = (unsigned char*) whole + (aligned - offset - (uintptr_t) whole);
  std::memcpy(block - sizeof(void*), &whole, sizeof(void*)); // to give back
  return block;
}

inline void freeAlignedBlock(void* block) {
  if (!block) return;
  void* whole = nullptr;
  std::memcpy(&whole, (unsigned char*) block - sizeof(void*), sizeof(void*));
  std::free(whole);
}

} // namespace detail
} // namespace sonore
