// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: WAV files.
//
// A reader and a writer for the one format that matters in practice: RIFF/WAVE
// (or RF64) carrying whole numbers of 8 to 32 bits, floats of 32 or 64, or the
// telephone's eight bits, A-law and mu-law. That covers what users
// actually drop on a plugin (impulse responses, samples) and what a standalone
// build renders out. Compressed formats are somebody else's job: the OS ships
// codecs, and a plugin that decodes MP3 itself is carrying liability, not value.
//
// Offline-only by design: these functions allocate and do file IO, so they
// belong in prepare()-time code and tools, never in process().
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "path_io.h"

namespace sonore {

/** Decoded audio: interleaved floats, -1..1, plus the facts about them. */
struct WavData {
  std::vector<float> samples; ///< Interleaved: frame 0's channels, then frame 1's.
  uint32_t sampleRate = 0;     ///< In Hz; 0 for nothing decoded.
  uint16_t numChannels = 0;    ///< Samples per frame.
  /** Frames held: samples.size() / numChannels, 0 with no channels. */
  size_t numFrames() const {
    return numChannels ? samples.size() / numChannels : 0;
  }
};

/**
 * The most audio any decoder in this SDK will materialise from one file.
 *
 * A crash-prevention ceiling, not a policy: several of these formats carry a
 * DECLARED length in a header (FLAC STREAMINFO, an Ogg granule position) that a
 * crafted file sets to billions, and `reserve`/`assign` on that number asks the
 * allocator for hundreds of gigabytes -> std::bad_alloc -> the host goes down.
 * A file claiming more than this is refused outright rather than truncated,
 * because a silently shortened sample is a corruption the user cannot see.
 *
 * 256 Mi samples is ~1 GB at 4 bytes -- ~46 min of 48 kHz stereo, ~11 min of
 * 192 kHz stereo -- past any real impulse response or one-shot, and small
 * enough that even hitting it does not itself OOM a DAW machine.
 */
static constexpr size_t kMaxDecodedSamples = 256u * 1024u * 1024u;

namespace wavdetail {

inline uint32_t readU32(const uint8_t* p) {
  return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) |
         ((uint32_t) p[3] << 24);
}
inline uint16_t readU16(const uint8_t* p) { return (uint16_t) (p[0] | (p[1] << 8)); }

inline void writeU32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back((uint8_t) (v & 0xff));
  out.push_back((uint8_t) ((v >> 8) & 0xff));
  out.push_back((uint8_t) ((v >> 16) & 0xff));
  out.push_back((uint8_t) ((v >> 24) & 0xff));
}
inline void writeU16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back((uint8_t) (v & 0xff));
  out.push_back((uint8_t) ((v >> 8) & 0xff));
}

/** RF64, and BW64 which is the same: a WAV with room for more than 4 GB. A length
 *  of all ones means the real one is in its ds64 chunk. */
inline bool isWide(const uint8_t* magic) {
  return std::memcmp(magic, "RF64", 4) == 0 || std::memcmp(magic, "BW64", 4) == 0;
}

/** How one sample is stored. */
enum class Sample { None, Pcm8, Pcm16, Pcm24, Pcm32, Float32, Float64, ALaw, MuLaw };

inline size_t bytesOf(Sample kind) {
  switch (kind) {
    case Sample::ALaw:
    case Sample::MuLaw:
    case Sample::Pcm8: return 1;
    case Sample::Pcm16: return 2;
    case Sample::Pcm24: return 3;
    case Sample::Pcm32:
    case Sample::Float32: return 4;
    case Sample::Float64: return 8;
    case Sample::None: break;
  }
  return 0;
}

/**
 * Which that is, from a fmt chunk.
 *
 * Whole numbers of 8 to 32 bits sit at the top of as many bytes as they need.
 * 24 of them are also written in four bytes, with nothing below, which only the
 * length of a frame tells: going by the bits alone read that a byte further out
 * of step with every sample, noise at full level.
 */
inline Sample sampleOf(uint16_t format, uint16_t bits, uint16_t channels, uint16_t frameBytes) {
  if (format == 3)
    return bits == 32 ? Sample::Float32 : (bits == 64 ? Sample::Float64 : Sample::None);
  if (format == 6 || format == 7)
    return bits != 8 ? Sample::None : (format == 6 ? Sample::ALaw : Sample::MuLaw);
  if (format != 1 || bits < 8 || bits > 32) return Sample::None;
  unsigned bytes = (bits + 7u) / 8u;
  if (bytes == 3 && frameBytes == channels * 4u) bytes = 4;
  static const Sample kinds[] = {Sample::Pcm8, Sample::Pcm16, Sample::Pcm24, Sample::Pcm32};
  return kinds[bytes - 1];
}

/** A byte of G.711 as the 16-bit step it stands for: a sign, three bits of
 *  octave and four of where in it. mu-law is kept with every bit turned over,
 *  A-law with every other one. */
inline int32_t muLawStep(uint8_t byte) {
  const unsigned v = (uint8_t) ~byte;
  const int32_t size = (int32_t) ((((v & 0x0fu) << 3) + 0x84u) << ((v >> 4) & 7u)) - 0x84;
  return (v & 0x80u) ? -size : size;
}
inline int32_t aLawStep(uint8_t byte) {
  const unsigned v = byte ^ 0x55u, octave = (v >> 4) & 7u;
  unsigned size = ((v & 0x0fu) << 4) + 8u;
  if (octave > 0) size = (size + 0x100u) << (octave - 1u);
  return (v & 0x80u) ? (int32_t) size : -(int32_t) size;
}

/**
 * Whether sound that says it has no length is a take nobody finished: a
 * recorder writes 0 and fills it in when it stops, so a crash leaves it. Told
 * from one that really is empty by the file's own length, `outer` (what
 * follows its first eight bytes): never filled in either, or no further than
 * `end`, the end of what the file says it has.
 */
inline bool neverFinished(uint64_t outer, uint64_t end) {
  return outer == 0xffffffffu || outer + 8 <= end;
}

/** `count` of them as floats. One that is not a number is silence: a filter it
 *  went into would never come back. */
inline void toFloats(Sample kind, const uint8_t* in, float* out, size_t count) {
  const auto usable = [](float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, 4);
    return (bits & 0x7f800000u) == 0x7f800000u ? 0.0f : v;
  };
  switch (kind) {
    case Sample::Pcm8: // the one that is unsigned
      for (size_t i = 0; i < count; ++i) out[i] = ((float) in[i] - 128.0f) / 128.0f;
      break;
    case Sample::Pcm16:
      for (size_t i = 0; i < count; ++i)
        out[i] = (float) (int16_t) readU16(in + i * 2) / 32768.0f;
      break;
    case Sample::Pcm24:
      for (size_t i = 0; i < count; ++i) {
        const uint8_t* p = in + i * 3;
        const int32_t v = (int32_t) ((uint32_t) p[0] << 8 | (uint32_t) p[1] << 16 |
                                     (uint32_t) p[2] << 24);
        out[i] = (float) (v >> 8) / 8388608.0f; // sign-extended from the top
      }
      break;
    case Sample::Pcm32:
      for (size_t i = 0; i < count; ++i)
        out[i] = (float) ((double) (int32_t) readU32(in + i * 4) / 2147483648.0);
      break;
    case Sample::Float32: // little-endian on every target we ship to
      for (size_t i = 0; i < count; ++i) {
        float v = 0.0f;
        std::memcpy(&v, in + i * 4, 4);
        out[i] = usable(v);
      }
      break;
    case Sample::Float64:
      for (size_t i = 0; i < count; ++i) {
        double v = 0.0;
        std::memcpy(&v, in + i * 8, 8);
        out[i] = v > -3.0e38 && v < 3.0e38 ? usable((float) v) : 0.0f;
      }
      break;
    case Sample::ALaw:
      for (size_t i = 0; i < count; ++i) out[i] = (float) aLawStep(in[i]) / 32768.0f;
      break;
    case Sample::MuLaw:
      for (size_t i = 0; i < count; ++i) out[i] = (float) muLawStep(in[i]) / 32768.0f;
      break;
    case Sample::None: break;
  }
}

/** What the samples of an AIFF or a CAF are: the same ones, the other way round
 *  as often as not, except that eight bits have a sign there. */
struct AiffSamples {
  Sample kind = Sample::None;
  bool bigEndian = true, signedBytes = false;
  bool known = true; ///< False for an AIFF-C encoding that is not one of these.
};

/** Which that is, from the COMM chunk. `encoding` is the four letters an AIFF-C
 *  has and null for an AIFF. None is a compressed one, or none anybody knows. */
inline AiffSamples aiffSamplesOf(uint16_t bits, const uint8_t* encoding) {
  AiffSamples out;
  const auto named = [&](const char* name) { return std::memcmp(encoding, name, 4) == 0; };
  if (encoding) {
    if (named("fl32") || named("FL32")) out.kind = Sample::Float32;
    if (named("fl64") || named("FL64")) out.kind = Sample::Float64;
    if (named("in24")) out.kind = Sample::Pcm24;
    if (named("in32")) out.kind = Sample::Pcm32;
    if (named("alaw") || named("ALAW")) out.kind = Sample::ALaw;
    if (named("ulaw") || named("ULAW")) out.kind = Sample::MuLaw;
    if (out.kind != Sample::None) return out;
    out.bigEndian = !named("sowt");
    out.known = !out.bigEndian || named("NONE") || named("twos");
    if (!out.known) return out;
  }
  if (bits < 1 || bits > 32) return out;
  static const Sample kinds[] = {Sample::Pcm8, Sample::Pcm16, Sample::Pcm24, Sample::Pcm32};
  out.kind = kinds[(bits + 7u) / 8u - 1u]; // at the top, with nothing below
  out.signedBytes = out.kind == Sample::Pcm8;
  return out;
}

/** Where the audio of a CAF or a Wave64 is, and what it is. */
struct AudioLayout {
  AiffSamples samples;
  uint32_t rate = 0;
  uint16_t channels = 0, bits = 0; ///< Channels are 0 for more than the field holds.
  uint64_t audio = 0, bytes = 0;   ///< Of the samples: from the file's start, and how many are there.
  std::string error;               ///< Why not, when it cannot be read.
};

/**
 * Find it, in a file of `size` bytes that `readAt(position, into, count)`
 * reads. Both readers walk a CAF through this one.
 *
 * CAF is the container of Logic, GarageBand and iOS: everything big-endian
 * but the samples, which say for themselves, lengths of 64 bits, and nothing
 * padded. Uncompressed audio and G.711 are read; AAC and Apple Lossless,
 * which a CAF holds as often, are refused by name.
 */
template <typename ReadAt> bool findCafAudio(uint64_t size, ReadAt&& readAt, AudioLayout* out) {
  const auto be32 = [](const uint8_t* p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | (uint32_t) p[3];
  };
  const auto be64 = [&](const uint8_t* p) { return (uint64_t) be32(p) << 32 | be32(p + 4); };
  const auto refuse = [&](const std::string& why) {
    out->error = why;
    return false;
  };

  uint8_t head[8];
  if (size < sizeof(head) || !readAt(0, head, sizeof(head)) || std::memcmp(head, "caff", 4) != 0 ||
      head[4] != 0 || head[5] != 1)
    return refuse("not a CAF file of version 1");

  uint8_t desc[32];
  bool described = false, found = false;
  uint64_t pos = 8;
  while (size - pos >= 12) {
    uint8_t chunk[12];
    if (!readAt(pos, chunk, sizeof(chunk))) break;
    pos += 12;
    uint64_t length = be64(chunk + 4);
    if (std::memcmp(chunk, "data", 4) == 0) {
      // All ones is a take that was still being written: as long as the file.
      // One that says more than is there is read as far as it goes, as a WAV.
      if (length > size - pos) length = size - pos;
      if (length >= 4) { // a count of edits comes first
        out->audio = pos + 4;
        out->bytes = length - 4;
        found = true;
      }
    } else if (length > size - pos) {
      break;
    } else if (std::memcmp(chunk, "desc", 4) == 0 && length >= sizeof(desc)) {
      if (!readAt(pos, desc, sizeof(desc))) break;
      described = true;
    }
    // Nothing after the two is needed, and silence after them was walked
    // through twelve bytes at a time, as empty chunks.
    if (described && out->bytes > 0) break;
    pos += length;
  }
  if (!described || !found) return refuse("the CAF file has no desc or data chunk");

  double rate = 0.0;
  const uint64_t rateBits = be64(desc);
  std::memcpy(&rate, &rateBits, 8);
  if (!(rate >= 0.5 && rate < 4294967295.0)) return refuse("the CAF sample rate is not a usable number");
  out->rate = (uint32_t) (rate + 0.5);

  const uint32_t flags = be32(desc + 12), packet = be32(desc + 16), frames = be32(desc + 20);
  const uint32_t channels = be32(desc + 24), bits = be32(desc + 28);
  if (channels == 0 || channels > 0xFFFF) return refuse("the CAF channel count is not a usable number");
  out->channels = (uint16_t) channels;

  AiffSamples& s = out->samples;
  if (std::memcmp(desc + 8, "alaw", 4) == 0) s.kind = Sample::ALaw;
  if (std::memcmp(desc + 8, "ulaw", 4) == 0) s.kind = Sample::MuLaw;
  const bool telephone = s.kind != Sample::None;
  if (!telephone && std::memcmp(desc + 8, "lpcm", 4) != 0) {
    std::string name((const char*) desc + 8, 4);
    for (char& c : name)
      if (c < 0x20 || c > 0x7e) c = '?';
    return refuse("CAF audio '" + name + "' is compressed, not PCM or float");
  }
  out->bits = telephone ? (uint16_t) 8 : (uint16_t) (bits < 0xFFFF ? bits : 0xFFFF);

  // How many bytes a sample takes is said by the packet, as a WAV's by its
  // frame: 20 bits in three, 24 in three or in four.
  const uint32_t bytes = packet % channels == 0 ? packet / channels : 0;
  if (telephone) {
    if (bytes != 1) s.kind = Sample::None;
  } else if (flags & 1u) {
    if (bits == 32 && bytes == 4) s.kind = Sample::Float32;
    if (bits == 64 && bytes == 8) s.kind = Sample::Float64;
  } else if (bits >= 8 && bytes <= 4 && bits <= bytes * 8) {
    static const Sample kinds[] = {Sample::Pcm8, Sample::Pcm16, Sample::Pcm24, Sample::Pcm32};
    s.kind = kinds[bytes - 1];
    s.signedBytes = bytes == 1;
  }
  s.bigEndian = !(flags & 2u);
  if (s.kind == Sample::None || frames != 1)
    return refuse("the CAF samples are laid out in a way this reader does not know");
  return true;
}

/** A Wave64 begins with this, where a WAV has the letters RIFF. */
inline bool isWave64(const uint8_t* magic, size_t count) {
  static const uint8_t riff[16] = {'r', 'i', 'f', 'f', 0x2E, 0x91, 0xCF, 0x11,
                                   0xA5, 0xD6, 0x28, 0xDB, 0x04, 0xC1, 0x00, 0x00};
  return std::memcmp(magic, riff, count < 16 ? count : 16) == 0;
}

/**
 * The same as findCafAudio() for a Wave64: Sony's WAV for long recordings,
 * which Sound Forge, Vegas and others write. Its chunks are a WAV's, each
 * named by sixteen bytes that begin with the WAV's four letters; a length is
 * 64 bits and counts its own 24-byte head, and the next chunk starts at a
 * multiple of eight.
 */
template <typename ReadAt> bool findWave64Audio(uint64_t size, ReadAt&& readAt, AudioLayout* out) {
  static const uint8_t rest[12] = {0xF3, 0xAC, 0xD3, 0x11, 0x8C, 0xD1, 0x00, 0xC0, 0x4F, 0x8E, 0xDB, 0x8A};
  const auto refuse = [&](const char* why) {
    out->error = why;
    return false;
  };
  const auto named = [&](const uint8_t* chunk, const char* name) {
    return std::memcmp(chunk, name, 4) == 0 && std::memcmp(chunk + 4, rest, 12) == 0;
  };

  uint8_t head[40];
  if (size < sizeof(head) || !readAt(0, head, sizeof(head)) || !isWave64(head, 16) || !named(head + 24, "wave"))
    return refuse("not a Wave64 file");

  uint8_t fmt[40] = {0};
  bool described = false, found = false;
  uint64_t pos = sizeof(head), frames = 0;
  while (size - pos >= 24) {
    uint8_t chunk[24];
    if (!readAt(pos, chunk, sizeof(chunk))) break;
    const uint64_t length = readU32(chunk + 16) | (uint64_t) readU32(chunk + 20) << 32;
    const bool data = named(chunk, "data");
    // Cut short, or never finished: read as far as it goes, as a WAV. A
    // recorder that has not got to the length yet has left nothing there.
    const bool whole = length >= 24 && length <= size - pos;
    if (data && !found) {
      out->audio = pos + 24;
      out->bytes = (whole ? length : size - pos) - 24;
      found = true;
    }
    if (!whole) break;
    if (named(chunk, "fmt ") && length >= 24 + 16) {
      const uint64_t there = length - 24;
      if (!readAt(pos + 24, fmt, there < sizeof(fmt) ? (size_t) there : sizeof(fmt))) break;
      described = true;
      if (there < sizeof(fmt)) fmt[24] = fmt[25] = 0; // no room for an extensible one's format
    }
    uint8_t count[8];
    if (named(chunk, "fact") && length >= 24 + 8 && readAt(pos + 24, count, 8))
      frames = readU32(count) | (uint64_t) readU32(count + 4) << 32;
    const uint64_t next = length + (8 - length % 8) % 8;
    if (next > size - pos) break;
    pos += next;
  }
  if (!described || !found) return refuse("the Wave64 file has no fmt or data chunk");

  uint16_t format = readU16(fmt);
  if (format == 0xFFFE) format = readU16(fmt + 24);
  out->channels = readU16(fmt + 2);
  out->rate = readU32(fmt + 4);
  out->bits = readU16(fmt + 14);
  if (out->channels == 0 || out->rate == 0) return refuse("the Wave64 file has no channels or no sample rate");
  out->samples.kind = sampleOf(format, out->bits, out->channels, readU16(fmt + 12));
  out->samples.bigEndian = false;
  if (out->samples.kind == Sample::None) {
    char why[96];
    std::snprintf(why, sizeof(why), "Wave64 format 0x%04X of %u bits is not PCM or float", (unsigned) format,
                  (unsigned) out->bits);
    return refuse(why);
  }
  // ffmpeg counts the padding after the samples as samples: up to seven bytes
  // of zeros, which in mu-law are a click. Where the file says how many frames
  // it has, those are left off, and nothing longer than padding can be.
  const uint64_t frameBytes = (uint64_t) out->channels * bytesOf(out->samples.kind);
  if (frames > 0 && frames <= out->bytes / frameBytes && out->bytes - frames * frameBytes < 8)
    out->bytes = frames * frameBytes;
  return true;
}

inline void toFloats(const AiffSamples& of, const uint8_t* in, float* out, size_t count) {
  const size_t size = bytesOf(of.kind);
  if (size == 0) return;
  uint8_t turned[1024];
  const size_t most = sizeof(turned) / size;
  while (count > 0) {
    const size_t now = count < most ? count : most;
    for (size_t i = 0; i < now * size; i += size)
      for (size_t b = 0; b < size; ++b)
        turned[i + b] = (uint8_t) (in[i + (of.bigEndian ? size - 1 - b : b)] ^ (of.signedBytes ? 0x80 : 0));
    toFloats(of.kind, turned, out, now);
    in += now * size;
    out += now;
    count -= now;
  }
}

} // namespace wavdetail

namespace wavdetail {
/** A reader that gives up part of the way through: false, and what it had
 *  decoded handed back to the system. */
inline bool nothing(WavData* out) {
  *out = WavData();
  return false;
}
} // namespace wavdetail

/**
 * Decode a WAV file that is already in memory: `size` bytes at `fileData`,
 * exactly as they would be on disk -- an impulse response or a sample
 * compiled into the plugin, or one that arrived over the network. The same
 * decoder as the file reader below, with the same refusals and the same
 * ceiling. Returns false (leaving `out` empty) on anything it does not
 * understand, rather than guessing at bytes: a wrong guess here becomes a
 * blast of full-scale noise through a user's monitors.
 */
inline bool readWav(const void* fileData, size_t size, WavData* out,
                    size_t maxSamples = kMaxDecodedSamples) {
  if (!out) return false;
  out->samples.clear();
  out->sampleRate = 0;
  out->numChannels = 0;
  // 1 GB of WAV is not an impulse response; refuse rather than swallow RAM.
  if (!fileData || size < 44 || size > (size_t) (1u << 30)) return false;
  const uint8_t* const bytes = static_cast<const uint8_t*>(fileData);

  using namespace wavdetail;
  const bool wide = isWide(bytes);
  if ((!wide && std::memcmp(bytes, "RIFF", 4) != 0) || std::memcmp(bytes + 8, "WAVE", 4) != 0)
    return false;

  // Walk the chunks. Real files carry LIST/INFO/bext chunks before data, so
  // assuming fixed offsets (the classic shortcut) breaks on real material.
  uint16_t format = 0, channels = 0, bits = 0, frameBytes = 0;
  uint32_t rate = 0;
  const uint8_t* data = nullptr;
  uint32_t dataSize = 0;
  uint32_t wideSize = 0xffffffffu; // as long as it says, or longer than any file read here
  uint64_t riffSize = readU32(bytes + 4);

  size_t pos = 12;
  while (pos + 8 <= size) {
    const uint8_t* header = bytes + pos;
    uint32_t chunkSize = readU32(header + 4);
    const size_t body = pos + 8;
    if (wide && std::memcmp(header, "ds64", 4) == 0 && size - body >= 16 &&
        readU32(bytes + body + 12) == 0)
      wideSize = readU32(bytes + body + 8);
    if (wide && std::memcmp(header, "ds64", 4) == 0 && size - body >= 8 && riffSize == 0xffffffffu)
      riffSize = readU32(bytes + body) | (uint64_t) readU32(bytes + body + 4) << 32;
    if (wide && std::memcmp(header, "data", 4) == 0 && chunkSize == 0xffffffffu)
      chunkSize = wideSize;
    if (chunkSize == 0 && std::memcmp(header, "data", 4) == 0 && neverFinished(riffSize, body))
      chunkSize = 0xffffffffu;
    if (chunkSize > size - body) { // body <= size: the loop guard
      // A data chunk that claims more than the file holds is a take whose
      // header was never finished -- a crash, a full disk, a writer that
      // streams and leaves the length open. What is on the disk is read, as
      // the streaming reader always has; this reader refused the file and
      // the take with it.
      if (std::memcmp(header, "data", 4) == 0) {
        const size_t there = size - body;
        data = bytes + body;
        dataSize = (uint32_t) (there < 0xFFFFFFFFu ? there : 0xFFFFFFFFu);
      }
      break;
    }

    if (std::memcmp(header, "fmt ", 4) == 0 && chunkSize >= 16) {
      format = readU16(bytes + body);
      channels = readU16(bytes + body + 2);
      rate = readU32(bytes + body + 4);
      frameBytes = readU16(bytes + body + 12);
      bits = readU16(bytes + body + 14);
      // WAVE_FORMAT_EXTENSIBLE wraps the real format in a GUID whose first two
      // bytes are the classic tag.
      if (format == 0xFFFE && chunkSize >= 40) format = readU16(bytes + body + 24);
    } else if (std::memcmp(header, "data", 4) == 0) {
      data = bytes + body;
      dataSize = chunkSize;
    }
    if (rate && dataSize > 0) break; // the sound and what it is, the first of each, as the streaming reader
    pos = body + chunkSize + (chunkSize & 1); // chunks are word-aligned
  }

  if (!data || !rate || !channels || channels > 32) return false;

  const Sample kind = sampleOf(format, bits, channels, frameBytes);
  if (kind == Sample::None) return false;

  // Whole frames: a take cut off mid-frame leaves a sample of one channel
  // without its partners, and every frame after it would read skewed. Never
  // the chunk's own length: copying that wrote past the end of the samples.
  const size_t count = dataSize / bytesOf(kind) / channels * channels;
  // The ceiling every other reader is held to. The 1 GB file cap above is
  // not one: a gigabyte of 8-bit audio is a billion samples, four gigabytes
  // of floats, and the bad_alloc takes the host down with it.
  if (count > maxSamples) return false;
  if (!::sonore::pathio::ifMemoryAllows([&] { out->samples.resize(count); return true; })) return false;
  out->sampleRate = rate;
  out->numChannels = channels;

  toFloats(kind, data, out->samples.data(), count);
  return true;
}

/**
 * Read a WAV file. Returns false (leaving `out` empty) on anything it does
 * not understand: see the in-memory readWav() above, which this reads the
 * file into and calls.
 */
inline bool readWav(const char* path, WavData* out, size_t maxSamples = kMaxDecodedSamples) {
  if (!path || !out) return false;
  out->samples.clear();
  out->sampleRate = 0;
  out->numChannels = 0;

  // Refused before it is read, by the same bounds the decoder holds to.
  std::vector<uint8_t> bytes;
  if (!::sonore::pathio::readWhole(path, &bytes, 44, 1L << 30)) return false;
  return readWav(bytes.data(), bytes.size(), out, maxSamples);
}

/**
 * Write interleaved floats as a 32-bit float WAV. Float, not 16-bit PCM,
 * because the standalone's renders are for INSPECTION: quantising the thing
 * you are trying to measure defeats the purpose.
 */
inline bool writeWav(const char* path, const float* interleaved, size_t numFrames,
                     uint16_t numChannels, uint32_t sampleRate) {
  if (!path || !interleaved || !numChannels || !sampleRate) return false;
  using namespace wavdetail;

  // RIFF sizes are 32-bit. Past 4 GB the header would wrap and every reader
  // would see a file whose chunks disagree with its length; refused instead.
  const uint64_t wide = (uint64_t) numFrames * numChannels * sizeof(float);
  if (wide > 0xFFFFFFFFull - 44ull) return false;
  const uint32_t dataBytes = (uint32_t) wide;
  // The header alone is built here; the audio goes from the caller's buffer
  // straight to the file. Building the whole file in a second vector first
  // doubled the memory a long render needed just to be saved -- 230 MB more
  // for ten minutes of stereo.
  std::vector<uint8_t> out;
  out.reserve(44);

  out.insert(out.end(), {'R', 'I', 'F', 'F'});
  writeU32(out, 36 + dataBytes);
  out.insert(out.end(), {'W', 'A', 'V', 'E'});
  out.insert(out.end(), {'f', 'm', 't', ' '});
  writeU32(out, 16);
  writeU16(out, 3); // IEEE float
  writeU16(out, numChannels);
  writeU32(out, sampleRate);
  writeU32(out, sampleRate * numChannels * (uint32_t) sizeof(float));
  writeU16(out, (uint16_t) (numChannels * sizeof(float)));
  writeU16(out, 32);
  out.insert(out.end(), {'d', 'a', 't', 'a'});
  writeU32(out, dataBytes);

  return ::sonore::pathio::writeWhole(path, out.data(), out.size(), interleaved, dataBytes);
}

} // namespace sonore
