// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the operating system's own audio decoders.
//
// WindowsMediaAudioFormat decodes through Media Foundation (a source reader
// asked for float PCM: MP3, AAC in M4A/MP4 or ADTS, WMA, ALAC, AC-3 -- whatever
// decoders the machine has installed). CoreAudioFormat does the same on macOS
// through Audio Toolbox's ExtAudioFile. Both land in the WavData every other
// reader here fills.
//
// ── Why this is opt-in ──────────────────────────────────────────────────────
//
// The decoders compiled into audiofile.h open a file identically on every
// machine, and that is a property worth keeping as the DEFAULT: a format that
// opens on the user's Mac and silently fails on their collaborator's PC is a
// project that loads with an empty sampler and nothing saying why. So
// readAudioFile() still answers from its fixed set, and these decoders sit
// behind it only once an application asks -- enableSystemAudioFormats() --
// for the formats it has decided are worth that trade (an M4A a user dragged
// out of their music library is the usual one).
//
// Even then the built-in decoders go FIRST: a WAV, FLAC or MP3 opens through
// the SDK's own code whatever the OS has, and the OS only sees what they could
// not open -- a container they do not know, or a codec inside one they refuse.
//
// ── Why Media Foundation is loaded at runtime ───────────────────────────────
//
// The N and KN editions of Windows ship without Media Foundation until the
// user installs the Media Feature Pack. A plugin LINKED against mfplat.dll
// does not fail to decode there -- it fails to LOAD, and the host reports a
// broken plugin with no reason. LoadLibrary at the first decode, from
// System32 only, turns that into isAvailable() == false. The handful of GUIDs
// needed are spelled out here for the same reason (they would otherwise come
// from mfuuid.lib); audio_io_test checks each against the SDK's own.
//
// ── Paths, not URLs ─────────────────────────────────────────────────────────
//
// MFCreateSourceReaderFromURL takes http:// as happily as a path, and a
// plugin that opens a socket because a string in a project file said so is
// doing something nobody asked for. The file is opened as a byte stream
// (MFCreateFile), which only knows the file system.
//
// ── The length an M4A was encoded at ────────────────────────────────────────
//
// An AAC encoder puts a run-up before the sound, 1024 samples or 2112, and
// fills its last packet, and the file says how much of each. Core Audio leaves
// them out; Media Foundation hands them over as sound, so a loop started 23 ms
// late on Windows alone and did not close. They are taken off here, from what
// the container says (encodedSpanIn). A fragmented file, as a recorder or a
// streaming service writes one, says where the sound starts and not how long it
// is, and keeps the filling. A raw ADTS stream and a WMA say nothing, and keep
// both.
//
// Offline-only, like every reader here: these allocate, block on disk and run
// a decoder, so they belong on a loader thread, never in process().
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "audiofile.h"
#include "path_io.h"
#include "wav.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include "win_com.h"
#elif defined(__APPLE__)
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include "apple_channel_layout.h"
#endif

namespace sonore {

namespace sysaudiodetail {

inline bool fail(WavData* out, std::string* error, const char* why) {
  if (out) {
    out->samples.clear();
    out->sampleRate = 0;
    out->numChannels = 0;
  }
  if (error) *error = why;
  return false;
}

/** Grow `dst` by `count` samples, or refuse past the ceiling every decoder
 *  here is held to: a system decoder expands a small file into gigabytes as
 *  readily as ours would. */
inline bool roomFor(const std::vector<float>& dst, size_t count, size_t maxSamples) {
  return count <= maxSamples && dst.size() <= maxSamples - count;
}

/** Where in all that an MP4's sound track decodes to the sound is that was
 *  encoded: `length` samples from `start` on, of `whole`, at `rate`. Everything
 *  from `start` on where `whole` is 0, for a file that does not say how much
 *  there is. */
struct EncodedSpan {
  uint64_t start = 0, length = 0, whole = 0;
  uint32_t rate = 0;
};

inline uint32_t mp4U32(const uint8_t* p) {
  return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | (uint32_t) p[3];
}
inline uint64_t mp4U64(const uint8_t* p) { return (uint64_t) mp4U32(p) << 32 | mp4U32(p + 4); }

/** `visit(type, body, size)` for each of the boxes that `size` bytes hold. */
template <typename Visit> inline void eachMp4Box(const uint8_t* p, size_t size, Visit&& visit) {
  while (size >= 8) {
    uint64_t length = mp4U32(p);
    size_t head = 8;
    if (length == 1 && size >= 16) {
      length = mp4U64(p + 8);
      head = 16;
    }
    if (length == 0) length = size; // the last one, and as long as there is
    if (length < head || length > size) return;
    visit(p + 4, p + head, (size_t) length - head);
    p += length;
    size -= (size_t) length;
  }
}

inline bool isMp4Box(const uint8_t* type, const char* name) { return std::memcmp(type, name, 4) == 0; }

/** The units a second is counted in, of an mvhd or an mdhd box: two times of 32
 *  bits or 64 before it. 0 where the box is too short to say. */
inline uint32_t mp4Timescale(const uint8_t* body, size_t size) {
  const size_t at = size > 0 && body[0] == 1 ? 20 : 12;
  return size >= at + 4 ? mp4U32(body + at) : 0u;
}

/** How long a track's samples are together, of an stts box, in the track's units. */
inline uint64_t mp4SamplesLength(const uint8_t* body, size_t size) {
  uint64_t length = 0;
  if (size < 8) return length;
  const uint64_t runs = (std::min)((uint64_t) mp4U32(body + 4), (uint64_t) (size - 8) / 8);
  for (uint64_t i = 0; i < runs && length < (uint64_t) 1 << 62; ++i)
    length += (uint64_t) mp4U32(body + 8 + i * 8) * mp4U32(body + 12 + i * 8);
  return length;
}

/** iTunes's own note of the same, in files from before it wrote edit lists: a
 *  text of hexadecimal numbers, of which the second is the run-up, the third
 *  the filling and the fourth what is between them. */
inline bool iTunesSpanIn(const uint8_t* moov, size_t size, EncodedSpan* span) {
  static const char name[] = "iTunSMPB";
  const uint8_t* const end = moov + size;
  const uint8_t* at = std::search(moov, end, name, name + 8);
  if (end - at < 8 + 16) return false;
  at += 8; // and the value's box follows: its head, its type and its language
  const uint64_t length = mp4U32(at);
  if (length < 16 || length > (uint64_t) (end - at) || std::memcmp(at + 4, "data", 4) != 0) return false;
  uint64_t number[4] = {};
  const uint8_t* p = at + 16;
  const uint8_t* const stop = at + length;
  for (uint64_t& n : number) {
    while (p < stop && *p == ' ') ++p;
    int digits = 0;
    for (; p < stop && digits < 16; ++p, ++digits) {
      const int c = *p;
      const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
      if (digit < 0) break;
      n = n << 4 | (uint64_t) digit;
    }
    if (digits == 0) return false;
  }
  if (number[1] >= span->whole || number[3] == 0 || number[3] > span->whole - number[1]) return false;
  span->start = number[1];
  span->length = number[3];
  return true;
}

/** Which codec an 'mp4a' sample entry is for, as the number its esds box has
 *  for it, or 0 where that is not found. Looked for by name: QuickTime puts it
 *  a box deeper, behind a longer head. */
inline int mp4aCodecIn(const uint8_t* entry, size_t size) {
  static const char name[] = "esds";
  const uint8_t* const end = entry + size;
  const uint8_t* p = std::search(entry, end, name, name + 4);
  if (end - p < 8) return 0;
  p += 8; // and its version and flags
  // Each descriptor is a tag, a length of up to four bytes, and what it holds.
  const auto enter = [&](uint8_t tag) {
    if (p == end || *p++ != tag) return false;
    for (int i = 0; i < 4 && p < end; ++i)
      if ((*p++ & 0x80) == 0) break;
    return p < end;
  };
  if (!enter(3) || end - p < 3) return 0;
  const uint8_t has = p[2];
  p += 3;
  size_t skip = (has & 0x80) ? 2 : 0; // the stream it depends on
  if (has & 0x40) {                   // a web address, of a length of its own
    if ((size_t) (end - p) <= skip) return 0;
    skip += (size_t) 1 + p[skip];
  }
  if (has & 0x20) skip += 2; // the stream with its clock
  if ((size_t) (end - p) <= skip) return 0;
  p += skip;
  return enter(4) ? *p : 0;
}

/** What Media Foundation's MP3 decoder leaves off the front itself: its own
 *  delay, which an MP4's edit list counts along with the encoder's. */
constexpr uint64_t kMp3DecoderDelay = 528;

/**
 * Read it from the `size` bytes of an MP4's moov box. False where nothing is
 * to be taken off: no AAC or MP3 track or several sound tracks, no edit list
 * and no iTunes note, or an edit list of more than one piece, which somebody
 * cut and which is played whole, as it was.
 */
inline bool encodedSpanIn(const uint8_t* moov, size_t size, EncodedSpan* out) {
  const auto is = isMp4Box;
  struct Track {
    bool sound = false, aac = false, mp3 = false;
    uint32_t rate = 0;
    uint64_t samples = 0, editLength = 0, editStart = 0;
    uint32_t edits = 0, entries = 0;
  };
  uint32_t movieRate = 0;
  int sounds = 0;
  bool fragments = false;
  Track track; // the last sound track, which is to be the only one
  eachMp4Box(moov, size, [&](const uint8_t* type, const uint8_t* body, size_t n) {
    if (is(type, "mvhd")) movieRate = mp4Timescale(body, n);
    if (is(type, "mvex")) fragments = true;
    if (!is(type, "trak")) return;
    Track t;
    const auto table = [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (is(what, "stsd") && bytes >= 16 && is(b + 12, "mp4a")) {
        // Not AAC alone: MP3 has the same entry, and so has whatever else
        // MPEG-4 numbers.
        const int codec = mp4aCodecIn(b + 8, bytes - 8);
        t.aac = codec == 0 || codec == 0x40 || (codec >= 0x66 && codec <= 0x68);
        t.mp3 = codec == 0x69 || codec == 0x6B;
      }
      if (is(what, "stts")) t.samples += mp4SamplesLength(b, bytes);
    };
    const auto media = [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (is(what, "mdhd")) t.rate = mp4Timescale(b, bytes);
      if (is(what, "hdlr") && bytes >= 12) t.sound = is(b + 8, "soun");
      if (is(what, "minf"))
        eachMp4Box(b, bytes, [&](const uint8_t* inner, const uint8_t* c, size_t m) {
          if (is(inner, "stbl")) eachMp4Box(c, m, table);
        });
    };
    const auto edit = [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (!is(what, "elst") || bytes < 8) return;
      const bool wide = b[0] == 1;
      const size_t entry = wide ? 20 : 12;
      t.entries = mp4U32(b + 4);
      for (uint64_t i = 0; i < t.entries && i < (bytes - 8) / entry; ++i) {
        const uint8_t* e = b + 8 + i * entry;
        const int64_t from = wide ? (int64_t) mp4U64(e + 8) : (int64_t) (int32_t) mp4U32(e + 4);
        if (from < 0) continue; // silence before it, which nothing here plays
        ++t.edits;
        t.editStart = (uint64_t) from;
        t.editLength = wide ? mp4U64(e) : mp4U32(e);
      }
    };
    eachMp4Box(body, n, [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (is(what, "mdia")) eachMp4Box(b, bytes, media);
      if (is(what, "edts")) eachMp4Box(b, bytes, edit);
    });
    if (!t.sound) return;
    ++sounds;
    track = t;
  });
  if (sounds != 1 || !(track.aac || track.mp3) || track.rate == 0) return false;

  EncodedSpan span;
  if (fragments) {
    // Most of the samples, or all, are counted in the fragments, and the
    // table and the edit's length are of the piece that comes before them. Cut
    // there, a recording of a minute was its first half second. The start is
    // the track's.
    if (!track.aac || track.edits != 1 || track.editStart == 0) return false;
    span.start = track.editStart;
    span.rate = track.rate;
    *out = span;
    return true;
  }
  if (track.samples == 0) return false;
  span.whole = track.samples;
  span.rate = track.rate;
  if (track.entries == 0) {
    if (!iTunesSpanIn(moov, size, &span)) return false;
  } else {
    if (track.edits != 1 || track.editStart >= span.whole) return false;
    span.start = track.editStart;
    span.length = span.whole - span.start;
    // The edit's own length is in the movie's units, a millisecond as often as
    // not: too coarse to cut a sound at, and used where it says less than the
    // samples do by more than that. 0 is a length nobody filled in.
    const double unit = movieRate > 0 ? (double) track.rate / movieRate : 0.0;
    const double says = (double) track.editLength * unit;
    if (says >= 1.0 && says + (unit > 1.0 ? unit : 0.0) + 0.5 < (double) span.length)
      span.length = (uint64_t) (says + 0.5);
  }
  if (track.mp3) {
    if (span.start < kMp3DecoderDelay) return false;
    span.start -= kMp3DecoderDelay;
    span.whole -= kMp3DecoderDelay;
  }
  *out = span;
  return true;
}

/** Where in a film's track its picture or its sound begins, and when that is to
 *  be seen or heard: `begin` seconds into what the track holds, `at` seconds
 *  into the film. `shift` is what makes the film's time of one that Media
 *  Foundation gives. */
struct TrackStart {
  double begin = 0.0, at = 0.0, shift = 0.0;
  /** How much of the track comes before Media Foundation's time 0, and is given
   *  that time and none of its own. */
  double unnumbered() const { return (std::max)(0.0, shift - at + begin); }
};

/**
 * Both, from the edit lists in the `size` bytes of an MP4's moov box. An encoder
 * that reorders its pictures has the first one a frame or two into the track, a
 * film cut without encoding it again has what was cut off before it, and an
 * empty edit is a track that comes in late.
 *
 * Only of what Media Foundation leaves undone, which was measured on Windows 11
 * 26300: it passes over a list of one piece, unless the file is in fragments, and
 * of an empty edit with one piece after it goes by the piece and not by the wait.
 * `shift` is by that, until measureShift() below has it from the file. Any other
 * list, of several pieces or at another speed, it plays as it is written, and
 * that track is at 0 here.
 *
 * False, and both at 0, where which it is cannot be told: a list that begins past
 * the end, and tracks of a kind that do not begin alike, of which the system has
 * its own way to choose. One of the two put right alone would be out of step.
 */
inline bool trackStartsIn(const uint8_t* moov, size_t size, TrackStart* picture, TrackStart* sound) {
  struct Track {
    bool picture = false, sound = false, waits = false;
    uint32_t rate = 0;
    uint64_t samples = 0, begin = 0, wait = 0;
  };
  *picture = *sound = TrackStart();
  uint32_t movieRate = 0;
  uint64_t movieLength = 0;
  bool fragments = false;
  std::vector<Track> tracks;
  eachMp4Box(moov, size, [&](const uint8_t* type, const uint8_t* body, size_t n) {
    if (isMp4Box(type, "mvhd") && n >= 32) {
      movieRate = mp4Timescale(body, n);
      movieLength = body[0] == 1 ? mp4U64(body + 24) : mp4U32(body + 16);
    }
    if (isMp4Box(type, "mvex")) fragments = true;
    if (!isMp4Box(type, "trak")) return;
    Track t;
    const auto media = [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (isMp4Box(what, "mdhd")) t.rate = mp4Timescale(b, bytes);
      if (isMp4Box(what, "hdlr") && bytes >= 12) {
        t.picture = isMp4Box(b + 8, "vide");
        t.sound = isMp4Box(b + 8, "soun");
      }
      if (isMp4Box(what, "minf"))
        eachMp4Box(b, bytes, [&](const uint8_t* inner, const uint8_t* c, size_t m) {
          if (isMp4Box(inner, "stbl"))
            eachMp4Box(c, m, [&](const uint8_t* table, const uint8_t* d, size_t k) {
              if (isMp4Box(table, "stts")) t.samples += mp4SamplesLength(d, k);
            });
        });
    };
    const auto edit = [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (!isMp4Box(what, "elst") || bytes < 8) return;
      const bool wide = b[0] == 1;
      const size_t entry = wide ? 20 : 12;
      const uint32_t entries = mp4U32(b + 4);
      if (entries < 1 || entries > 2 || (bytes - 8) / entry < entries) return;
      const auto from = [&](const uint8_t* e) {
        return wide ? (int64_t) mp4U64(e + 8) : (int64_t) (int32_t) mp4U32(e + 4);
      };
      const uint8_t* const first = b + 8;
      const uint8_t* const piece = first + (entries - 1) * entry;
      if (from(piece) < 0 || mp4U32(piece + entry - 4) != 0x10000 || (entries == 2 && from(first) != -1)) return;
      t.begin = (uint64_t) from(piece);
      t.waits = entries == 2;
      t.wait = !t.waits ? 0 : wide ? mp4U64(first) : mp4U32(first);
    };
    eachMp4Box(body, n, [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (isMp4Box(what, "mdia")) eachMp4Box(b, bytes, media);
      if (isMp4Box(what, "edts")) eachMp4Box(b, bytes, edit);
    });
    if (t.picture || t.sound) tracks.push_back(t);
  });
  TrackStart starts[2];
  bool seen[2] = {};
  for (const Track& t : tracks) {
    // A fragmented file's tables hold its first piece or nothing.
    if (t.rate == 0 || movieRate == 0 || (!fragments && t.begin > 0 && t.begin >= t.samples) ||
        (t.wait > 0 && t.wait >= movieLength))
      return false;
    TrackStart start;
    start.begin = (double) t.begin / t.rate;
    start.at = (double) t.wait / movieRate;
    start.shift = fragments || t.waits ? start.at : start.at - start.begin;
    TrackStart& kept = starts[t.picture ? 0 : 1];
    bool& before = seen[t.picture ? 0 : 1];
    if (before && (kept.begin != start.begin || kept.at != start.at || kept.shift != start.shift)) return false;
    kept = start;
    before = true;
  }
  *picture = starts[0];
  *sound = starts[1];
  return true;
}

/** A packet of a track as Media Foundation gives it, not decoded: its time in
 *  seconds, and how many bytes it is. */
struct TrackPacket {
  double time = 0.0;
  uint64_t bytes = 0;
};

/**
 * The `shift` of a track that trackStartsIn() gave `start` for, from its first
 * packets in the order they come in. What Media Foundation does with an edit list
 * is not the same in every Windows: Server 2022 was seen to add the beginning of
 * a list of one piece to the times, where Windows 11 26300 passes it over, and to
 * go by the wait of a track that comes in late. The tables in the moov box say
 * when each packet is to be seen or heard, so the difference is the shift.
 *
 * False, and `start` as it was, where the two do not differ by the same all along
 * or there is nothing to compare: a file in fragments has no tables.
 */
inline bool measureShift(const uint8_t* moov, size_t size, bool picture, const std::vector<TrackPacket>& packets,
                         TrackStart* start) {
  // Before the beginning several can have one time, 0, which is not theirs.
  std::vector<double> given;
  for (const TrackPacket& p : packets) given.push_back(p.time);
  std::sort(given.begin(), given.end());
  const auto isItsOwn = [&](double time) {
    const auto same = std::equal_range(given.begin(), given.end(), time);
    return time > 0.0 && same.second - same.first == 1;
  };
  /** Runs of so many samples with the same number, as stts and ctts have them. */
  struct Runs {
    const uint8_t* next = nullptr;
    uint64_t runs = 0; // after this one
    uint64_t left = 0; // of this one
    uint32_t number = 0;
    void open(const uint8_t* body, size_t bytes) {
      if (bytes < 8) return;
      next = body + 8;
      runs = (std::min)((uint64_t) mp4U32(body + 4), (uint64_t) (bytes - 8) / 8);
    }
    bool more() {
      for (; left == 0 && runs > 0; --runs, next += 8) {
        left = mp4U32(next);
        number = mp4U32(next + 4);
      }
      return left > 0;
    }
  };
  bool measured = false;
  eachMp4Box(moov, size, [&](const uint8_t* type, const uint8_t* body, size_t n) {
    if (measured || !isMp4Box(type, "trak")) return;
    bool wanted = false;
    uint32_t rate = 0, each = 0; // `each`: the size of a sample where all have the same
    Runs lengths, offsets;
    const auto table = [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (isMp4Box(what, "stts")) lengths.open(b, bytes);
      if (isMp4Box(what, "ctts")) offsets.open(b, bytes);
      if (isMp4Box(what, "stsz") && bytes >= 8) each = mp4U32(b + 4);
    };
    eachMp4Box(body, n, [&](const uint8_t* what, const uint8_t* b, size_t bytes) {
      if (!isMp4Box(what, "mdia")) return;
      eachMp4Box(b, bytes, [&](const uint8_t* inner, const uint8_t* c, size_t m) {
        if (isMp4Box(inner, "mdhd")) rate = mp4Timescale(c, m);
        if (isMp4Box(inner, "hdlr") && m >= 12) wanted = isMp4Box(c + 8, picture ? "vide" : "soun");
        if (isMp4Box(inner, "minf"))
          eachMp4Box(c, m, [&](const uint8_t* deeper, const uint8_t* d, size_t k) {
            if (isMp4Box(deeper, "stbl")) eachMp4Box(d, k, table);
          });
      });
    });
    if (!wanted || rate == 0) return;
    std::vector<double> shifts;
    double decoded = 0.0; // the time of the sample the packet begins with, in the track's units
    for (const TrackPacket& p : packets) {
      if (!lengths.more()) break;
      const double offset = offsets.more() ? (double) (int32_t) offsets.number : 0.0;
      if (isItsOwn(p.time)) shifts.push_back((decoded + offset) / rate - start->begin + start->at - p.time);
      // A packet is a sample, but of PCM many: there each is as long as a frame.
      for (uint64_t left = each > 0 ? (std::max)((uint64_t) 1, p.bytes / each) : 1; left > 0 && lengths.more();) {
        const uint64_t take = (std::min)(left, lengths.left);
        decoded += (double) take * lengths.number;
        lengths.left -= take;
        for (uint64_t of = take; of > 0 && offsets.more();) {
          const uint64_t some = (std::min)(of, offsets.left);
          offsets.left -= some;
          of -= some;
        }
        left -= take;
      }
    }
    if (shifts.empty()) return;
    std::sort(shifts.begin(), shifts.end());
    if (shifts.back() - shifts.front() > 0.001) return;
    // Media Foundation's times are whole tenths of a microsecond: no nearer than
    // that, it is the one there was.
    const double shift = shifts[shifts.size() / 2];
    if (std::fabs(shift - start->shift) > 1e-6) start->shift = shift;
    measured = true;
  });
  return measured;
}

/** The moov box of the file at `path`, without its head: false for one that is
 *  not an MP4. */
inline bool readMoov(const char* path, std::vector<uint8_t>* out) {
  std::FILE* f = ::sonore::pathio::open(path, "rb");
  if (!f) return false;
  const auto seek = [f](uint64_t to) {
#if defined(_WIN32)
    return _fseeki64(f, (long long) to, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t) to, SEEK_SET) == 0;
#endif
  };
  bool found = false;
  uint64_t pos = 0;
  // A real one has a handful of these; the count keeps a made-up one of
  // millions from being walked.
  for (int boxes = 0; boxes < 1000; ++boxes) {
    uint8_t head[16];
    if (!seek(pos) || std::fread(head, 1, 8, f) != 8) break;
    if (boxes == 0 && std::memcmp(head + 4, "ftyp", 4) != 0) break;
    uint64_t length = mp4U32(head), headSize = 8;
    if (length == 1) {
      if (std::fread(head + 8, 1, 8, f) != 8) break;
      length = mp4U64(head + 8);
      headSize = 16;
    }
    if (length < headSize || length > (uint64_t) 1 << 62) break; // 0 is the rest of the file, and the last
    if (std::memcmp(head + 4, "moov", 4) == 0) {
      const uint64_t bytes = length - headSize;
      found = bytes <= (uint64_t) 64 << 20 && ::sonore::pathio::ifMemoryAllows([&] {
        out->resize((size_t) bytes);
        return std::fread(out->data(), 1, out->size(), f) == out->size();
      });
      break;
    }
    pos += length;
  }
  std::fclose(f);
  return found;
}

/** encodedSpanIn() for the file at `path`: false for one that is not an MP4. */
inline bool encodedSpanOf(const char* path, EncodedSpan* out) {
  std::vector<uint8_t> moov;
  return readMoov(path, &moov) && encodedSpanIn(moov.data(), moov.size(), out);
}

/** Leave the encoded sound of what `samples` decoded to. As it is when that is
 *  less than the whole track: a decoder that has taken the run-up off. */
inline void keepSpan(std::vector<float>& samples, uint32_t channels, uint32_t rate, const EncodedSpan& span) {
  if (channels == 0 || span.rate == 0) return;
  // HE-AAC decodes to twice the rate its track is counted in. Held to what a
  // uint64_t has room for: the counts are the file's to say.
  const auto scaled = [&](uint64_t n) {
    return (uint64_t) (std::min)((double) n * rate / span.rate + 0.5, 9.0e18);
  };
  const uint64_t frames = samples.size() / channels;
  const uint64_t start = scaled(span.start);
  const uint64_t end = span.whole == 0 ? frames : scaled(span.start + span.length);
  if (frames < scaled(span.whole) || end <= start || end > frames) return;
  samples.resize((size_t) end * channels);
  samples.erase(samples.begin(), samples.begin() + (std::ptrdiff_t) ((size_t) start * channels));
}

/** ALAC has the centre first and the LFE last, and everything else here has the
 *  order a WAV has them in. Media Foundation's decoder hands them over as they
 *  are; Core Audio's says which is which, and waveOrder() below asks. */
inline void alacToWavOrder(float* interleaved, size_t frames, uint32_t channels) {
  static const uint8_t kFrom[9][8] = {
      {}, {}, {}, {1, 2, 0}, {1, 2, 0, 3}, {1, 2, 0, 3, 4}, {1, 2, 0, 5, 3, 4}, {1, 2, 0, 6, 3, 4, 5},
      {3, 4, 0, 7, 5, 6, 1, 2}};
  if (channels < 3 || channels > 8) return;
  float was[8];
  for (size_t f = 0; f < frames; ++f, interleaved += channels) {
    std::memcpy(was, interleaved, (size_t) channels * sizeof(float));
    for (uint32_t c = 0; c < channels; ++c) interleaved[c] = was[kFrom[channels][c]];
  }
}

/** Whether foldWavOrder() below makes so many channels of so many. */
inline bool canFoldWavOrder(uint32_t channels, uint32_t to) {
  return to >= channels || (to >= 1 && to <= 2 && channels <= 8);
}

/**
 * Three to eight channels in a WAV's order, as alacToWavOrder() leaves them, to
 * one or two at the levels Windows folds the other formats at: measured on its
 * resampler, which does it where the decoder does not. A back or side channel is
 * turned into its own half of the picture, the LFE is a tenth, and all of it is
 * scaled so that it cannot clip. To as many or more, each stays where it is.
 */
inline void foldWavOrder(const float* in, size_t frames, uint32_t channels, float* out, uint32_t to) {
  // Left, right, centre, LFE, back left and right, back centre, and the two
  // between the centre and the sides.
  static const char* const kRoles[9] = {"", "", "", "LRC", "LRCb", "LRClr", "LRCWlr", "LRCWlrb", "LRCWlrcd"};
  if (!canFoldWavOrder(channels, to)) return;
  float level[2][8] = {};
  if (to < channels) {
    double all = 0.0;
    for (uint32_t c = 0; c < channels; ++c) {
      double left = 1.0, right = 0.0;
      switch (kRoles[channels][c]) {
        case 'R': left = 0.0, right = 1.0; break;
        case 'C':
        case 'b': left = right = 0.7071; break;
        case 'W': left = right = 0.1; break;
        case 'l': left = 0.8526, right = 0.5225; break;
        case 'r': left = 0.5225, right = 0.8526; break;
        case 'c': left = 0.9239, right = 0.3827; break;
        case 'd': left = 0.3827, right = 0.9239; break;
        default: break;
      }
      if (to == 1) left = kRoles[channels][c] == 'W' ? 0.2 : 1.0;
      level[0][c] = (float) left;
      level[1][c] = (float) right;
      all += left;
    }
    for (auto& side : level)
      for (float& l : side) l = (float) (l / all);
  }
  for (size_t f = 0; f < frames; ++f, in += channels, out += to)
    for (uint32_t o = 0; o < to; ++o) {
      float sum = to >= channels && o < channels ? in[o] : 0.0f;
      for (uint32_t c = 0; to < channels && c < channels; ++c) sum += level[o][c] * in[c];
      out[o] = sum;
    }
}

#if defined(_WIN32)

// The GUIDs, as mfapi.h spells them. `inline constexpr` so there is ONE
// object of each in the program: a reference is passed to SetGUID, and a
// per-TU copy reached through an inline function would be an ODR violation.
inline constexpr GUID kMtMajorType = {
    0x48eba18e, 0xf8c9, 0x4687, {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}};
inline constexpr GUID kMtSubtype = {
    0xf7e34c9a, 0x42e8, 0x4714, {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}};
inline constexpr GUID kMediaTypeAudio = {
    0x73647561, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
inline constexpr GUID kAudioFormatPcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
inline constexpr GUID kAudioFormatFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
inline constexpr GUID kMtAudioNumChannels = {
    0x37e48bf5, 0x645e, 0x4c5b, {0x89, 0xde, 0xad, 0xa9, 0xe2, 0x9b, 0x69, 0x6a}};
inline constexpr GUID kMtAudioSamplesPerSecond = {
    0x5faeeae7, 0x0290, 0x4c31, {0x9e, 0x8a, 0xc5, 0x34, 0xf6, 0x8d, 0x9d, 0xba}};
inline constexpr GUID kMtAudioBitsPerSample = {
    0xf2deb57f, 0x40fa, 0x4764, {0xaa, 0x33, 0xed, 0x4f, 0x2d, 0x1f, 0xf6, 0x69}};
inline constexpr GUID kMtAudioChannelMask = {
    0x55fb5765, 0x644a, 0x4caf, {0x84, 0x79, 0x93, 0x89, 0x83, 0xbb, 0x15, 0x88}};

/** MF_VERSION as Windows 7 and later define it. Spelled out because mfapi.h
 *  derives it from _WIN32_WINNT, and a project that pins an older target
 *  would otherwise ask for the Vista API and be refused. */
constexpr ULONG kMfVersion = (0x0002u << 16) | 0x0070u;

/** The five entry points, resolved once. Never freed: a system DLL loaded
 *  into a host process stays there, and unloading it under another plugin
 *  that also uses it is how hosts crash at exit. */
struct MfApi {
  using StartupFn = HRESULT(WINAPI*)(ULONG, DWORD);
  using ShutdownFn = HRESULT(WINAPI*)();
  using MediaTypeFn = HRESULT(WINAPI*)(IMFMediaType**);
  using FileStreamFn = HRESULT(WINAPI*)(MF_FILE_ACCESSMODE, MF_FILE_OPENMODE, MF_FILE_FLAGS,
                                        LPCWSTR, IMFByteStream**);
  using ReaderFn = HRESULT(WINAPI*)(IMFByteStream*, IMFAttributes*, IMFSourceReader**);

  StartupFn startup = nullptr;
  ShutdownFn shutdown = nullptr;
  MediaTypeFn createMediaType = nullptr;
  FileStreamFn createFileStream = nullptr;
  ReaderFn createReader = nullptr;

  bool loaded() const {
    return startup && shutdown && createMediaType && createFileStream && createReader;
  }
};

inline const MfApi& mfApi() {
  static const MfApi api = [] {
    MfApi a;
    // System32 only: a bare name would also search the host's own folder,
    // and a planted mfplat.dll beside a DAW would run inside it.
    HMODULE plat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!plat || !rw) return a;
    a.startup = (MfApi::StartupFn) (void*) GetProcAddress(plat, "MFStartup");
    a.shutdown = (MfApi::ShutdownFn) (void*) GetProcAddress(plat, "MFShutdown");
    a.createMediaType = (MfApi::MediaTypeFn) (void*) GetProcAddress(plat, "MFCreateMediaType");
    a.createFileStream = (MfApi::FileStreamFn) (void*) GetProcAddress(plat, "MFCreateFile");
    a.createReader =
        (MfApi::ReaderFn) (void*) GetProcAddress(rw, "MFCreateSourceReaderFromByteStream");
    return a;
  }();
  return api;
}

/** MFStartup and MFShutdown are reference counted, so a scope per decode is
 *  correct even while another thread -- or another plugin -- is mid-decode. */
class MfSession {
public:
  explicit MfSession(const MfApi& api) : api_(api) {
    started_ = SUCCEEDED(api_.startup(kMfVersion, MFSTARTUP_NOSOCKET));
  }
  ~MfSession() {
    if (started_) api_.shutdown();
  }
  MfSession(const MfSession&) = delete;
  MfSession& operator=(const MfSession&) = delete;
  bool started() const { return started_; }

private:
  const MfApi& api_;
  bool started_ = false;
};

struct MfFormat {
  bool isFloat = false;
  UINT32 bits = 0;
  UINT32 channels = 0;
  UINT32 rate = 0;
};

inline bool currentFormat(IMFSourceReader* reader, MfFormat* fmt) {
  comdetail::Ref<IMFMediaType> type;
  if (FAILED(reader->GetCurrentMediaType((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                                         type.put())) ||
      !type)
    return false;
  GUID subtype{};
  if (FAILED(type->GetGUID(kMtSubtype, &subtype))) return false;
  MfFormat f;
  f.isFloat = IsEqualGUID(subtype, kAudioFormatFloat) != 0;
  if (!f.isFloat && !IsEqualGUID(subtype, kAudioFormatPcm)) return false;
  if (FAILED(type->GetUINT32(kMtAudioNumChannels, &f.channels)) ||
      FAILED(type->GetUINT32(kMtAudioSamplesPerSecond, &f.rate)) ||
      FAILED(type->GetUINT32(kMtAudioBitsPerSample, &f.bits)))
    return false;
  if (f.channels == 0 || f.channels > 32 || f.rate == 0) return false;
  if (f.isFloat ? f.bits != 32 : (f.bits != 8 && f.bits != 16 && f.bits != 24 && f.bits != 32))
    return false;
  *fmt = f;
  return true;
}

/** Whether the stream is ALAC and comes in ALAC's own order. The decoder says
 *  nothing of the order now; one that put them in a WAV's would say so with a
 *  channel mask, as the AAC decoder does. */
inline bool isInAlacOrder(IMFSourceReader* reader) {
  const DWORD stream = (DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM;
  comdetail::Ref<IMFMediaType> native, now;
  GUID codec{};
  UINT32 mask = 0;
  return SUCCEEDED(reader->GetNativeMediaType(stream, 0, native.put())) && native &&
         SUCCEEDED(native->GetGUID(kMtSubtype, &codec)) &&
         (codec.Data1 == 0x616c6163 || codec.Data1 == 0x6c61) && // 'alac', and WAVE_FORMAT_ALAC
         SUCCEEDED(reader->GetCurrentMediaType(stream, now.put())) && now &&
         FAILED(now->GetUINT32(kMtAudioChannelMask, &mask));
}

/** One decoded buffer onto the end of `dst`, as floats. Only whole frames:
 *  a decoder that hands over a ragged tail would otherwise shift every
 *  channel after it by one. */
inline bool appendDecoded(const BYTE* data, DWORD bytes, const MfFormat& fmt,
                          std::vector<float>& dst, size_t maxSamples) {
  const size_t width = fmt.bits / 8u;
  const size_t frameBytes = width * fmt.channels;
  const size_t count = (bytes / frameBytes) * fmt.channels;
  if (!roomFor(dst, count, maxSamples)) return false;
  const size_t at = dst.size();
  dst.resize(at + count);
  float* to = dst.data() + at;
  const BYTE* p = data;
  for (size_t i = 0; i < count; ++i, p += width) {
    if (fmt.isFloat) {
      float v;
      std::memcpy(&v, p, sizeof(v));
      to[i] = v;
    } else if (fmt.bits == 8) {
      to[i] = ((float) p[0] - 128.0f) / 128.0f; // 8-bit WAV is unsigned
    } else if (fmt.bits == 16) {
      to[i] = (float) (int16_t) (uint16_t) (p[0] | (p[1] << 8)) / 32768.0f;
    } else if (fmt.bits == 24) {
      const int32_t v = (int32_t) (((uint32_t) p[0] << 8) | ((uint32_t) p[1] << 16) |
                                   ((uint32_t) p[2] << 24)) >> 8;
      to[i] = (float) v / 8388608.0f;
    } else {
      int32_t v;
      std::memcpy(&v, p, sizeof(v));
      to[i] = (float) ((double) v / 2147483648.0);
    }
  }
  return true;
}

inline bool readMediaFoundation(const char* path, WavData* out, std::string* error,
                                size_t maxSamples) {
  if (!path || !out) return fail(out, error, "no path or no destination");
  fail(out, nullptr, "");
  const MfApi& api = mfApi();
  if (!api.loaded())
    return fail(out, error,
                "Media Foundation is not on this machine (an N edition of Windows without "
                "the Media Feature Pack?)");
  // Declared in this order so they are destroyed in the reverse one: every
  // interface released, then MFShutdown, then the apartment.
  comdetail::Apartment com;
  if (!com.usable()) return fail(out, error, "COM could not be initialised on this thread");
  MfSession session(api);
  if (!session.started()) return fail(out, error, "MFStartup failed");

  const std::wstring wide = pathio::widenPath(path);
  comdetail::Ref<IMFByteStream> stream;
  if (FAILED(api.createFileStream(MF_ACCESSMODE_READ, MF_OPENMODE_FAIL_IF_NOT_EXIST,
                                  MF_FILEFLAGS_NONE, wide.c_str(), stream.put())) ||
      !stream)
    return fail(out, error, "the file could not be opened");
  comdetail::Ref<IMFSourceReader> reader;
  if (FAILED(api.createReader(stream.get(), nullptr, reader.put())) || !reader)
    return fail(out, error, "no installed media source understands this file");

  reader->SetStreamSelection((DWORD) MF_SOURCE_READER_ALL_STREAMS, FALSE);
  if (FAILED(reader->SetStreamSelection((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE)))
    return fail(out, error, "the file has no audio stream");

  // Float first, which every decoder Windows ships can produce. A partial
  // type -- major type and subtype only -- leaves the channel count and rate
  // to the stream, which is the point: this reads the file as it is.
  comdetail::Ref<IMFMediaType> want;
  if (FAILED(api.createMediaType(want.put())) || !want)
    return fail(out, error, "MFCreateMediaType failed");
  want->SetGUID(kMtMajorType, kMediaTypeAudio);
  want->SetGUID(kMtSubtype, kAudioFormatFloat);
  if (FAILED(reader->SetCurrentMediaType((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr,
                                         want.get()))) {
    // Uncompressed sources offer only what the file holds and a reader with
    // no converter in the chain cannot turn 16-bit into float, so ask for
    // integer PCM and convert here.
    want->SetGUID(kMtSubtype, kAudioFormatPcm);
    if (FAILED(reader->SetCurrentMediaType((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr,
                                           want.get())))
      return fail(out, error, "no installed decoder handles this stream");
  }
  MfFormat fmt;
  if (!currentFormat(reader.get(), &fmt))
    return fail(out, error, "the decoder offered a sample format this reader does not take");

  std::vector<float>& dst = out->samples;
  for (;;) {
    DWORD streamIndex = 0, flags = 0;
    LONGLONG time = 0;
    comdetail::Ref<IMFSample> sample;
    if (FAILED(reader->ReadSample((DWORD) MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &streamIndex,
                                  &flags, &time, sample.put())))
      return fail(out, error, "the decoder failed partway through the file");
    if (flags & MF_SOURCE_READERF_ERROR) return fail(out, error, "the stream reported an error");
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
      // A stream that changes shape mid-file would silently corrupt the
      // interleaving -- the same refusal readMp3 makes. Before the first sample
      // there is nothing to corrupt: of AAC at 24 kHz and below the decoder
      // guesses twice the rate and two channels until it has seen a frame.
      MfFormat now;
      if (!currentFormat(reader.get(), &now) ||
          (!dst.empty() && (now.channels != fmt.channels || now.rate != fmt.rate)))
        return fail(out, error, "the stream changed channel count or rate partway through");
      fmt = now;
    }
    if (sample) {
      comdetail::Ref<IMFMediaBuffer> buffer;
      if (FAILED(sample->ConvertToContiguousBuffer(buffer.put())) || !buffer)
        return fail(out, error, "a decoded buffer could not be read");
      BYTE* data = nullptr;
      DWORD length = 0;
      if (FAILED(buffer->Lock(&data, nullptr, &length)))
        return fail(out, error, "a decoded buffer could not be locked");
      const bool fits =
          ::sonore::pathio::ifMemoryAllows([&] { return appendDecoded(data, length, fmt, dst, maxSamples); });
      buffer->Unlock();
      if (!fits) return fail(out, error, "the decoded audio is past the size ceiling");
    }
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
  }
  if (fmt.channels > 2 && isInAlacOrder(reader.get()))
    alacToWavOrder(dst.data(), dst.size() / fmt.channels, fmt.channels);
  EncodedSpan span;
  if (encodedSpanOf(path, &span)) keepSpan(dst, fmt.channels, fmt.rate, span);
  if (dst.empty()) return fail(out, error, "the file decoded to no audio");
  out->numChannels = (uint16_t) fmt.channels;
  out->sampleRate = fmt.rate;
  if (error) error->clear();
  return true;
}

#elif defined(__APPLE__)

/**
 * Which of the file's channels comes first in a WAV's order, and so on; empty
 * where it is that order already or the file does not say. AAC puts the centre
 * first, and it came out of a WavData's left.
 */
inline std::vector<UInt32> waveOrder(ExtAudioFileRef file, UInt32 channels) {
  UInt32 size = 0;
  Boolean writable = 0;
  if (channels < 3 ||
      ExtAudioFileGetPropertyInfo(file, kExtAudioFileProperty_FileChannelLayout, &size, &writable) != noErr)
    return {};
  std::vector<UInt32> held((size_t) size / sizeof(UInt32) + 1);
  if (ExtAudioFileGetProperty(file, kExtAudioFileProperty_FileChannelLayout, &size, held.data()) != noErr) return {};
  const std::vector<uint8_t> roles =
      apple::rolesOfLayout(reinterpret_cast<const AudioChannelLayout*>(held.data()), size);
  if (roles.size() != channels) return {};
  std::vector<UInt32> order;
  for (UInt32 c = 0; c < channels; ++c) order.push_back(c);
  // A role's number is its bit in a WAV's channel mask, whose order this is.
  std::sort(order.begin(), order.end(), [&](UInt32 a, UInt32 b) { return roles[a] < roles[b]; });
  return std::is_sorted(order.begin(), order.end()) ? std::vector<UInt32>() : order;
}

inline bool readExtAudioFile(const char* path, WavData* out, std::string* error,
                             size_t maxSamples) {
  if (!path || !out) return fail(out, error, "no path or no destination");
  fail(out, nullptr, "");
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(
      kCFAllocatorDefault, (const UInt8*) path, (CFIndex) std::strlen(path), false);
  if (!url) return fail(out, error, "the path could not be made into a URL");
  ExtAudioFileRef file = nullptr;
  const OSStatus opened = ExtAudioFileOpenURL(url, &file);
  CFRelease(url);
  if (opened != noErr || !file) return fail(out, error, "Core Audio cannot open this file");

  // ExtAudioFile is a C handle with no destructor: every exit below goes
  // through here or leaks the decoder.
  struct Closer {
    ExtAudioFileRef f;
    ~Closer() { ExtAudioFileDispose(f); }
  } closer{file};

  AudioStreamBasicDescription fileFormat;
  std::memset(&fileFormat, 0, sizeof(fileFormat));
  UInt32 size = (UInt32) sizeof(fileFormat);
  if (ExtAudioFileGetProperty(file, kExtAudioFileProperty_FileDataFormat, &size, &fileFormat) !=
      noErr)
    return fail(out, error, "the file's format could not be read");
  const UInt32 channels = fileFormat.mChannelsPerFrame;
  if (channels == 0 || channels > 32 || !(fileFormat.mSampleRate > 0.0) ||
      fileFormat.mSampleRate > 4.0e6)
    return fail(out, error, "the file declares an impossible channel count or rate");

  // The client format is what ExtAudioFile converts TO: interleaved float at
  // the file's own rate and channel count, so there is no resampling and no
  // remix -- the file as it is, in the one layout WavData holds, which is why
  // the channels are put in a WAV's order below. ExtAudioFile
  // also applies the container's priming and remainder, so an M4A comes out
  // the length it was encoded at.
  AudioStreamBasicDescription client;
  std::memset(&client, 0, sizeof(client));
  client.mSampleRate = fileFormat.mSampleRate;
  client.mFormatID = kAudioFormatLinearPCM;
  client.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
  client.mBitsPerChannel = 32;
  client.mChannelsPerFrame = channels;
  client.mFramesPerPacket = 1;
  client.mBytesPerFrame = 4u * channels;
  client.mBytesPerPacket = 4u * channels;
  if (ExtAudioFileSetProperty(file, kExtAudioFileProperty_ClientDataFormat,
                              (UInt32) sizeof(client), &client) != noErr)
    return fail(out, error, "no decoder converts this file to float");

  const std::vector<UInt32> order = waveOrder(file, channels);
  std::vector<float> frame(channels);
  const UInt32 chunkFrames = 4096;
  std::vector<float> chunk((size_t) chunkFrames * channels);
  std::vector<float>& dst = out->samples;
  for (;;) {
    AudioBufferList list;
    list.mNumberBuffers = 1;
    list.mBuffers[0].mNumberChannels = channels;
    list.mBuffers[0].mDataByteSize = (UInt32) (chunk.size() * sizeof(float));
    list.mBuffers[0].mData = chunk.data();
    UInt32 frames = chunkFrames;
    if (ExtAudioFileRead(file, &frames, &list) != noErr)
      return fail(out, error, "the decoder failed partway through the file");
    if (frames == 0) break;
    const size_t count = (size_t) frames * channels;
    if (!roomFor(dst, count, maxSamples))
      return fail(out, error, "the decoded audio is past the size ceiling");
    for (size_t at = 0; !order.empty() && at < count; at += channels) {
      std::copy_n(chunk.begin() + (std::ptrdiff_t) at, channels, frame.begin());
      for (UInt32 c = 0; c < channels; ++c) chunk[at + c] = frame[order[c]];
    }
    if (!::sonore::pathio::ifMemoryAllows([&] {
          dst.insert(dst.end(), chunk.begin(), chunk.begin() + (std::ptrdiff_t) count);
          return true;
        }))
      return fail(out, error, "there is not enough memory for the decoded audio");
  }
  if (dst.empty()) return fail(out, error, "the file decoded to no audio");
  out->numChannels = (uint16_t) channels;
  out->sampleRate = (uint32_t) (fileFormat.mSampleRate + 0.5);
  if (error) error->clear();
  return true;
}

#endif

} // namespace sysaudiodetail

/**
 * Decoding through Windows Media Foundation.
 *
 * Exists on every platform so code that names it compiles everywhere;
 * isAvailable() is false off Windows, and on a Windows without Media
 * Foundation installed.
 */
class WindowsMediaAudioFormat {
public:
  /** True on a Windows where Media Foundation could be loaded. */
  static bool isAvailable() {
#if defined(_WIN32)
    return sysaudiodetail::mfApi().loaded();
#else
    return false;
#endif
  }

  /** Decode the file at a UTF-8 path to interleaved float. False, with `out`
   *  empty and `error` (if given) saying why, when no installed decoder takes
   *  it. `maxSamples` is the ceiling every reader here keeps; the parameter
   *  exists for tests. */
  static bool read(const char* path, WavData* out, std::string* error = nullptr,
                   size_t maxSamples = kMaxDecodedSamples) {
#if defined(_WIN32)
    return sysaudiodetail::readMediaFoundation(path, out, error, maxSamples);
#else
    (void) maxSamples;
    (void) path;
    return sysaudiodetail::fail(out, error, "Media Foundation exists only on Windows");
#endif
  }

  /** What a stock Windows 10/11 decodes. A file picker's filter, not a
   *  promise: codec packs add to it, and N editions take all of it away. */
  static std::vector<std::string> fileExtensions() {
    return {".mp3", ".m4a", ".mp4", ".aac", ".adts", ".wma", ".asf", ".3gp",
            ".3g2", ".ac3", ".ec3", ".amr", ".flac", ".wav"};
  }
};

/**
 * Decoding through Audio Toolbox's ExtAudioFile on macOS: AAC and ALAC in
 * M4A/CAF, MP3, AIFF-C codecs, and whatever else the system can read.
 */
class CoreAudioFormat {
public:
  /** True on macOS, false elsewhere. */
  static bool isAvailable() {
#if defined(__APPLE__)
    return true;
#else
    return false;
#endif
  }

  /** Decode the file at a UTF-8 path to interleaved float. False, with `out`
   *  empty and `error` (if given) saying why, when the system cannot read
   *  it; always false off macOS. `maxSamples` is the ceiling every reader
   *  here keeps. */
  static bool read(const char* path, WavData* out, std::string* error = nullptr,
                   size_t maxSamples = kMaxDecodedSamples) {
#if defined(__APPLE__)
    return sysaudiodetail::readExtAudioFile(path, out, error, maxSamples);
#else
    (void) maxSamples;
    (void) path;
    return sysaudiodetail::fail(out, error, "Core Audio exists only on macOS");
#endif
  }

  /** What a stock macOS decodes, for a file picker's filter. */
  static std::vector<std::string> fileExtensions() {
    return {".m4a", ".mp4", ".aac", ".adts", ".caf", ".mp3", ".aif", ".aiff", ".aifc",
            ".wav", ".3gp", ".3g2", ".ac3", ".amr", ".snd", ".au", ".flac"};
  }
};

/** True when this platform has a system decoder this SDK can reach. Linux has
 *  none: there is no system codec API there, only libraries a user may or may
 *  not have, and the built-in set is the answer. */
inline bool systemAudioFormatsAvailable() {
  return WindowsMediaAudioFormat::isAvailable() || CoreAudioFormat::isAvailable();
}

/** Decode through this platform's system decoder, whatever the file is --
 *  bypassing the built-in ones. readAudioFile is the entry point that prefers
 *  the built-in decoders; this is for a caller that has decided otherwise. */
inline bool readAudioFileWithSystemCodecs(const char* path, WavData* out,
                                          std::string* error = nullptr) {
#if defined(_WIN32)
  return WindowsMediaAudioFormat::read(path, out, error);
#elif defined(__APPLE__)
  return CoreAudioFormat::read(path, out, error);
#else
  (void) path;
  return sysaudiodetail::fail(out, error, "this platform has no system audio decoder");
#endif
}

namespace sysaudiodetail {
inline bool fallbackDecoder(const char* path, WavData* out) {
  return readAudioFileWithSystemCodecs(path, out, nullptr);
}
} // namespace sysaudiodetail

/** Put the system decoders behind readAudioFile -- after the built-in ones --
 *  or, with false, take them away again. Per module (a plugin's choice is its
 *  own), and safe to call while other threads are loading files. */
inline void enableSystemAudioFormats(bool enable = true) {
  setAudioFileFallback(enable ? &sysaudiodetail::fallbackDecoder : nullptr);
}

} // namespace sonore
