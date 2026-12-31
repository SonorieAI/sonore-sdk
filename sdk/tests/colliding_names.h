/** Names a hash cannot tell apart, for the tests of whatever keeps the names a
 *  file or a script gives it. */
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * 65,536 names of 128 letters whose FNV-1a hashes agree in their low 32 bits:
 * the whole of the 32-bit hash, and every bit MSVC's std::hash picks a bucket
 * by. Two pieces of eight letters that take the hash to the same place are
 * found from where the last pair left it, sixteen times over, and each name
 * is a choice of one from every pair.
 */
inline std::vector<std::string> collidingNames(uint32_t start, uint32_t prime) {
  std::vector<std::string> names(1);
  uint32_t state = start;
  for (int pair = 0; pair < 16; ++pair) {
    std::unordered_map<uint32_t, std::string> seen;
    std::string one, other;
    for (uint32_t n = 0; other.empty(); ++n) {
      std::string piece;
      uint32_t h = state;
      uint64_t k = n * 0x9E3779B97F4A7C15ull; // spread: counted through in order they take far longer to meet
      for (int i = 0; i < 8; ++i, k >>= 5) piece += (char) ('a' + (k >> 24) % 26);
      for (const char c : piece) h = (h ^ (uint8_t) c) * prime;
      const auto found = seen.emplace(h, piece);
      if (found.second) continue;
      one = found.first->second;
      other = piece;
      state = h;
    }
    std::vector<std::string> longer;
    longer.reserve(names.size() * 2);
    for (const std::string& name : names) {
      longer.push_back(name + one);
      longer.push_back(name + other);
    }
    names.swap(longer);
  }
  return names;
}
/** For the 32-bit FNV-1a. */
inline std::vector<std::string> collidingNames32() { return collidingNames(2166136261u, 16777619u); }
/** For the 64-bit one, MSVC's std::hash<std::string>. */
inline std::vector<std::string> collidingNames64() { return collidingNames(0x84222325u, 0x1B3u); }
