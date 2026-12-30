// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the VST3 format wrapper.
//
// Written against Steinberg's C ABI (`vst3_c_api.h`, BSD-3-Clause) rather than
// the C++ SDK. That choice matters: the C header is one file under a permissive
// licence, so everything below is OUR code and the plugin links no framework at
// all. The C++ SDK would drag in a build system, a class hierarchy, and the dual
// GPLv3/proprietary terms this SDK exists to avoid.
//
// Include it AFTER clap_wrapper.h in the same translation unit. The CLAP wrapper
// owns the machinery both formats share (the DSP instance, parameters, state,
// the webview bridge), and this file adapts it to VST3's shape, so one source
// file builds a .clap and a .vst3 that cannot drift apart.
//
// Three differences drive everything here:
//
//   1. VST3 parameters are NORMALISED 0..1; ours are plain values. Every
//      crossing converts, and getting one direction wrong is silent: the knob
//      simply lands somewhere other than where the user put it.
//   2. VST3 is COM-like: refcounted objects reached through queryInterface. One
//      object implements IComponent + IAudioProcessor + IEditController (a
//      "single component effect"), which is what modern hosts expect and which
//      halves the state that would otherwise need syncing.
//   3. UI edits must reach the host through IComponentHandler on the MAIN
//      thread, unlike CLAP, where the plugin emits them from the audio thread.
#pragma once

#include <atomic>
#include <chrono>
#include <vst3_c_api.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "audio.h"
#include "gui.h"
#include "plugin.h"
#include "presets.h"
#include "vst3_uid.h"

#ifndef SONORE_NUM_PARAMS
#error "Define SONORE_NUM_PARAMS (and struct SonoreDsp) before including vst3_wrapper.h"
#endif

namespace sonore {
namespace vst3 {

using clapwrap::Instance;
// `kDesc` is the plugin's own descriptor at global scope: the same one the
// CLAP wrapper reads, found by ordinary lookup.

// ── Identity ─────────────────────────────────────────────────────────────────

/** VST3 identifies classes by a 16-byte UID. Ours is DERIVED from the plugin's
 *  reverse-URI id (FNV-1a, twice, with a salt), so it is stable across builds
 *  and unique per product without anyone generating and pasting a GUID: a step
 *  a generator would get wrong exactly once and then ship forever. The hashes
 *  make the GUID in its own order; it is stored the way the VST3 SDK stores
 *  one on this platform (vst3_uid.h), so its text -- what a session carries
 *  between Windows and macOS -- is the same on both. */
inline void deriveUid(const char* id, const char* salt, Steinberg_TUID out) {
  uint64_t h1 = 0xcbf29ce484222325ULL;
  uint64_t h2 = 0x9e3779b97f4a7c15ULL;
  for (const char* p = id; p && *p; ++p) {
    h1 = (h1 ^ (uint64_t) (uint8_t) *p) * 0x100000001b3ULL;
    h2 = (h2 ^ (uint64_t) (uint8_t) *p) * 0x100000001b3ULL;
    h2 = (h2 << 7) | (h2 >> 57);
  }
  for (const char* p = salt; p && *p; ++p) h2 = (h2 ^ (uint64_t) (uint8_t) *p) * 0x100000001b3ULL;
  uint8_t canonical[16];
  for (int i = 0; i < 8; ++i) {
    canonical[i] = (uint8_t) ((h1 >> (56 - i * 8)) & 0xff);
    canonical[i + 8] = (uint8_t) ((h2 >> (56 - i * 8)) & 0xff);
  }
  vst3uid::canonicalToNative(canonical, reinterpret_cast<uint8_t*>(out));
}

inline const Steinberg_int8* componentUid() {
  struct Uid {
    Steinberg_TUID bytes;
  };
  static const Uid uid = [] { // whole before any thread sees it
    Uid made = {};
    deriveUid(kDesc.id, "component", made.bytes);
    return made;
  }();
  return uid.bytes;
}

inline bool sameUid(const Steinberg_TUID a, const Steinberg_TUID b) {
  return std::memcmp(a, b, sizeof(Steinberg_TUID)) == 0;
}

/** UTF-8 to VST3's String128 (UTF-16, 128 units including the terminator).
 *  The whole range: a code point past the BMP becomes a surrogate pair, and
 *  is dropped whole when only one unit of room is left -- half a pair is
 *  worse than a missing character. A malformed byte becomes '?' and the
 *  decoder moves on one byte, so garbage can never run past the terminator. */
inline void toString128(const char* utf8, Steinberg_Vst_String128 out) {
  int n = 0;
  const unsigned char* p = (const unsigned char*) (utf8 ? utf8 : "");
  const auto cont = [](unsigned char c) { return (c & 0xC0u) == 0x80u; };
  while (*p && n < 127) {
    uint32_t cp = *p;
    if (cp < 0x80) {
      ++p;
    } else if ((cp >> 5) == 0x6 && cont(p[1])) {
      cp = ((cp & 0x1fu) << 6) | (p[1] & 0x3fu);
      p += 2;
    } else if ((cp >> 4) == 0xe && cont(p[1]) && cont(p[2])) {
      cp = ((cp & 0x0fu) << 12) | ((p[1] & 0x3fu) << 6) | (p[2] & 0x3fu);
      p += 3;
    } else if ((cp >> 3) == 0x1e && cont(p[1]) && cont(p[2]) && cont(p[3])) {
      cp = ((cp & 0x07u) << 18) | ((p[1] & 0x3fu) << 12) | ((p[2] & 0x3fu) << 6) |
           (p[3] & 0x3fu);
      p += 4;
    } else {
      cp = '?';
      ++p;
    }
    if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = '?';
    if (cp > 0xFFFFu) {
      if (n > 125) break; // no room for both halves of the pair
      cp -= 0x10000u;
      out[n++] = (Steinberg_char16) (0xD800u | (cp >> 10));
      out[n++] = (Steinberg_char16) (0xDC00u | (cp & 0x3FFu));
    } else {
      out[n++] = (Steinberg_char16) cp;
    }
  }
  out[n] = 0;
}

/** VST3 hands parameter text back as UTF-16. We only parse numbers out of it,
 *  so narrowing is the honest conversion rather than a lossy pretence. */
inline void fromString128(const Steinberg_Vst_TChar* in, char* out, size_t capacity) {
  size_t n = 0;
  for (; in && in[n] && n + 1 < capacity; ++n)
    out[n] = (char) (in[n] < 128 ? (char) in[n] : '?');
  out[n] = '\0';
}

/**
 * UTF-16 to UTF-8, properly, for the strings a USER typed.
 *
 * fromString128 above narrows anything non-ASCII to '?', which is honest for
 * the numbers it parses and wrong for a name: a track called "Bläser" would
 * reach the plugin as "Bl?ser" and be displayed that way in its UI. Surrogate
 * pairs are recombined rather than emitted as two lone halves, which is the
 * difference between an emoji in a track name and two replacement boxes.
 *
 * `maxUnits` bounds the read: VST3's String128 is not required to be
 * terminated when the text fills it exactly.
 */
inline std::string utf16ToUtf8(const Steinberg_Vst_TChar* in, int maxUnits) {
  std::string out;
  if (!in) return out;
  for (int i = 0; i < maxUnits && in[i]; ++i) {
    unsigned int cp = (unsigned int) (unsigned short) in[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < maxUnits) {
      const unsigned int low = (unsigned int) (unsigned short) in[i + 1];
      if (low >= 0xDC00 && low <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        ++i;
      }
    }
    if (cp < 0x80) {
      out.push_back((char) cp);
    } else if (cp < 0x800) {
      out.push_back((char) (0xC0 | (cp >> 6)));
      out.push_back((char) (0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back((char) (0xE0 | (cp >> 12)));
      out.push_back((char) (0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char) (0x80 | (cp & 0x3F)));
    } else {
      out.push_back((char) (0xF0 | (cp >> 18)));
      out.push_back((char) (0x80 | ((cp >> 12) & 0x3F)));
      out.push_back((char) (0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char) (0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

// ── Parameter normalisation ──────────────────────────────────────────────────
// The most error-prone crossing in this file, so both directions live together
// where they cannot drift apart.

inline double toNormalised(const ParamInfo& p, double plain) {
  // Forwarded, not copied. The curve lives in plugin.h because a plugin's own
  // knob and the host's automation lane must agree about where a value sits,
  // and two implementations of a power law do not stay agreed.
  return toNormalisedValue(p, plain);
}

inline double toPlain(const ParamInfo& p, double normalised) {
  double plain = toPlainValue(p, normalised);
  // A stepped control must land ON a step, or a host's automation lane reads
  // back a value the plugin can never actually produce.
  if (p.stepCount > 0) plain = (double) snapToStep(p, (float) plain);
  return plain;
}

/** VST3 spells host bypass as one extra automatable parameter carrying the
 *  kIsBypass flag. Its id is FIXED ('byps', as CLAP's is), so the real
 *  parameters keep index==id and appending one moves nothing: it was
 *  SONORE_NUM_PARAMS, and a session's bypass automation followed the number
 *  onto the parameter a new version added. Effects only: an instrument has no
 *  dry signal to pass, and hosts treat instrument bypass as their own mute. */
constexpr Steinberg_Vst_ParamID kBypassParamId = 0x62797073u;

// ── Factory presets, which VST3 calls programs ───────────────────────────────
//
// A plugin's presets showed up in CLAP through preset discovery and in LV2 as
// pset:Preset, and in VST3 as nothing at all: the IUnitInfo program half was a
// row of stubs returning "none". A saturator shipping three presets offered
// none of them in Cubase or Reaper.
//
// VST3's model is a PROGRAM LIST attached to a unit, selected by writing to a
// parameter the plugin flags kIsProgramChange. So there are two halves: the
// list, which is metadata, and the parameter, which is how a host actually
// changes one.
constexpr Steinberg_Vst_ParamID kProgramParamId = 0x7072676Du; // 'prgm', fixed for the same reason
constexpr Steinberg_Vst_ProgramListID kProgramListId = 1;

inline bool hasPrograms() { return kDesc.presets != nullptr && kDesc.numPresets > 0; }

/** Normalised 0..1 to a preset index, ROUNDED rather than truncated: a host
 *  sending 0.999 for the last of three means the last one, and truncation
 *  would land on the middle. */
inline int programIndexFromNormalised(double normalised) {
  if (!hasPrograms()) return 0;
  const double steps = kDesc.numPresets > 1 ? (double) (kDesc.numPresets - 1) : 1.0;
  // Clamped before it is an int: what does not fit in one, or is not a number,
  // has no defined conversion.
  if (!(normalised > 0.0)) return 0;
  if (normalised >= 1.0) return kDesc.numPresets - 1;
  return (int) (normalised * steps + 0.5);
}

// ── MIDI controllers, which VST3 does not deliver as MIDI ────────────────────
//
// This is the part of VST3 that surprises everyone who has written for any
// other format. Note on and note off arrive as events. Control change, pitch
// bend and aftertouch DO NOT. Steinberg's design routes them as ordinary
// PARAMETER changes, on ids the plugin publishes through IMidiMapping, and a
// plugin that does not implement that interface never sees a single one of
// them. No mod wheel, no sustain pedal, no pitch bend, no aftertouch.
//
// So these are hidden parameters, one per (channel, controller), translated
// back into MidiMessages before the DSP ever sees them. The DSP reads
// ctx.midi exactly as it does in CLAP and LV2, and never learns that this
// format took the long way round.
//
// All sixteen channels, because MPE is channel-per-note: collapsing them onto
// one id would make every expressive controller bend every voice at once,
// which is precisely the bug MPE exists to avoid.
constexpr Steinberg_Vst_ParamID kMidiCcParamBase = 0x10000000u;
constexpr int kMidiCcCount = 130; // 0..127 CC, 128 aftertouch, 129 pitch bend
constexpr int kMidiChannels = 16;
// Program change is VST3's controller 130, and reaches a plugin the same way:
// as a parameter. It was refused, so a VST3 build never heard one while the
// CLAP, AU and LV2 builds of the same plugin did. Its sixteen ids come after
// the controllers' rather than among them: numbering it 130 inside each
// channel's block would have moved every id from channel 2 on, and a host
// that saved automation on one would have lost it.
constexpr int kMidiProgramSlot = Steinberg_Vst_ControllerNumbers_kCtrlProgramChange;
constexpr int kMidiSlots = kMidiCcCount + 1; // every controller, then program change
constexpr Steinberg_Vst_ParamID kMidiProgramParamBase =
    kMidiCcParamBase + (Steinberg_Vst_ParamID) (kMidiChannels * kMidiCcCount);
static_assert(kMidiProgramSlot == kMidiCcCount, "program change is the slot after the controllers");
// Four id ranges that must never meet: the table's indices, the MIDI
// controllers and program changes above 0x10000000, and the bypass and
// program ids above those.
static_assert((Steinberg_Vst_ParamID) kMaxParams < kMidiCcParamBase &&
                  kMidiProgramParamBase + (Steinberg_Vst_ParamID) kMidiChannels < kBypassParamId &&
                  kBypassParamId < kProgramParamId,
              "the VST3 parameter id ranges overlap");

inline bool wantsMidiMapping() { return clapwrap::wantsMidiIn(); }
inline int midiCcParamCount() { return wantsMidiMapping() ? kMidiChannels * kMidiSlots : 0; }
inline Steinberg_Vst_ParamID midiCcParamId(int channel, int cc) {
  if (cc == kMidiProgramSlot) return kMidiProgramParamBase + (Steinberg_Vst_ParamID) channel;
  return kMidiCcParamBase + (Steinberg_Vst_ParamID) (channel * kMidiCcCount + cc);
}
/** The number a person typed, with '.' or ',' as its point and whatever the
 *  host's locale is; false when the text does not start with one. */
inline bool typedNumber(const char* text, double* out) {
  while (*text == ' ' || *text == '\t') ++text;
  char number[64];
  size_t n = 0;
  for (; n < sizeof(number) && text[n]; ++n) number[n] = text[n] == ',' ? '.' : text[n];
  return numtext::parse(number, n, out) > 0 && std::isfinite(*out);
}

/** The (channel, controller) a hidden MIDI parameter stands for -- controller
 *  kMidiProgramSlot being program change -- or false for any other id. */
inline bool midiParamSlot(Steinberg_Vst_ParamID id, int* channel, int* cc) {
  if (!wantsMidiMapping()) return false;
  if (id >= kMidiCcParamBase && id < kMidiProgramParamBase) {
    const int n = (int) (id - kMidiCcParamBase);
    *channel = n / kMidiCcCount;
    *cc = n % kMidiCcCount;
    return true;
  }
  if (id >= kMidiProgramParamBase && id < kMidiProgramParamBase + (Steinberg_Vst_ParamID) kMidiChannels) {
    *channel = (int) (id - kMidiProgramParamBase);
    *cc = kMidiProgramSlot;
    return true;
  }
  return false;
}
/** The same for the n-th hidden MIDI parameter in getParameterInfo's order:
 *  every channel's controllers, then the sixteen program changes. */
inline void midiParamAt(int n, int* channel, int* cc) {
  if (n < kMidiChannels * kMidiCcCount) {
    *channel = n / kMidiCcCount;
    *cc = n % kMidiCcCount;
  } else {
    *channel = n - kMidiChannels * kMidiCcCount;
    *cc = kMidiProgramSlot;
  }
}
inline bool isMidiCcParam(Steinberg_Vst_ParamID id) {
  int channel = 0, cc = 0;
  return midiParamSlot(id, &channel, &cc);
}
/** What a hidden MIDI parameter's normalised 1.0 is in MIDI: 14-bit pitch
 *  bend, 7-bit everything else (a program number included). */
inline double midiSpan(int cc) {
  return cc == Steinberg_Vst_ControllerNumbers_kPitchBend ? 16383.0 : 127.0;
}
/** Pitch bend rests at CENTRE, not at zero: a host restoring defaults would
 *  otherwise bend every voice to the bottom of its range. */
inline double midiCcDefault(int cc) {
  return cc == Steinberg_Vst_ControllerNumbers_kPitchBend ? 0.5 : 0.0;
}
inline bool hasBypassParam() { return !kDesc.isInstrument; }

/** VST3 speaker arrangements are bitmasks; the CHANNEL COUNT is the popcount.
 *  Negotiation stores whatever mask the host proposed (and echoes it back in
 *  getBusArrangement) rather than second-guessing which 6-channel layout it
 *  meant -- the DSP only ever sees the count. */
inline uint32_t speakerCount(Steinberg_Vst_SpeakerArrangement arr) {
  uint32_t n = 0;
  while (arr) {
    n += (uint32_t) (arr & 1);
    arr >>= 1;
  }
  return n;
}

/**
 * Our role mask for a VST3 arrangement, one role per channel, in the same
 * order.
 *
 * The first eighteen speaker bits ARE our roles, value for value (both come
 * from WAVE_FORMAT_EXTENSIBLE). Past them they part: VST3's bit 18 is a
 * second LFE and bit 19 is MONO, where ours are the top side pair -- which
 * VST3 keeps at bits 24 and 25. The mask was the arrangement copied, so a
 * mono track (kMono, bit 19) told the DSP its one channel was top side
 * right, and a mono-to-stereo matrix built from that sent it nowhere.
 * Speakers with no role of ours still get a bit each, above the named ones,
 * so the role count always matches the channel count.
 */
inline uint64_t roleMaskFromArrangement(Steinberg_Vst_SpeakerArrangement arr) {
  uint64_t mask = (uint64_t) arr & 0x3FFFFull; // bits 0..17: identical
  uint32_t spare = 20;
  for (uint32_t b = 18; b < 64; ++b) {
    if (!((uint64_t) arr & ((uint64_t) 1 << b))) continue;
    int role = -1;
    if (b == 19) role = kChannelFC;       // kSpeakerM: mono is the centre
    else if (b == 18) role = kChannelLFE; // kSpeakerLfe2, if the first is absent
    else if (b == 24) role = kChannelTSL; // kSpeakerTsl
    else if (b == 25) role = kChannelTSR; // kSpeakerTsr
    if (role >= 0 && !(mask & ((uint64_t) 1 << role))) {
      mask |= (uint64_t) 1 << role;
      continue;
    }
    while (spare < 64 && (mask & ((uint64_t) 1 << spare))) ++spare;
    if (spare < 64) mask |= (uint64_t) 1 << spare++;
  }
  return mask;
}

inline Steinberg_Vst_SpeakerArrangement defaultArrangementFor(uint32_t channels) {
  switch (channels) {
    // kMono, the speaker a mono track is: what Cubase proposes, and what a
    // host checks a mono bus against.
    case 1: return Steinberg_Vst_kSpeakerM;
    case 2: return Steinberg_Vst_kSpeakerL | Steinberg_Vst_kSpeakerR;
    default:
      // The industry-standard layout for this width, in the shared vocabulary:
      // 6 channels means 5.1 (with an LFE), not "the first six speaker bits".
      return (Steinberg_Vst_SpeakerArrangement) defaultChannelMask(channels);
  }
}


// ── Interface shims ──────────────────────────────────────────────────────────
// Each interface the host holds must be a distinct address whose FIRST member is
// the vtable pointer. Carrying an owner pointer beside it is how we get back to
// the object without `offsetof` on a type that is not standard-layout.

struct Plugin;

/** How many VST3 units the parameter table implies. Declared here because
 *  queryInterface consults it before the definition. */
inline int unitCount();

/** IUnitInfo: how VST3 spells a parameter hierarchy. Hosts read it to build
 *  the folders their generic editor shows. */
struct UnitInfoIface {
  Steinberg_Vst_IUnitInfoVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** IMidiMapping: which parameter a MIDI controller, channel aftertouch or
 *  pitch bend drives, since VST3 delivers those as parameter changes rather
 *  than MIDI. Only handed out when wantsMidiMapping() says the plugin reads
 *  MIDI. */
struct MidiMappingIface {
  Steinberg_Vst_IMidiMappingVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** INoteExpressionController: the per-note expression types this plugin
 *  accepts (see NoteExpressionSpec). A host sends none until it has asked. */
struct NoteExpressionIface {
  Steinberg_Vst_INoteExpressionControllerVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** INoteExpressionPhysicalUIMapping: which of those types a finger's sideways
 *  movement, slide and pressure drive, for a host with an MPE controller. */
struct PhysicalMappingIface {
  Steinberg_Vst_INoteExpressionPhysicalUIMappingVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** IProcessContextRequirements: the process-context fields the plugin reads,
 *  which are exactly the ones readTransport() uses. */
struct ContextRequirementsIface {
  Steinberg_Vst_IProcessContextRequirementsVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** ChannelContext::IInfoListener: the host telling the plugin about its track
 *  (name, colour), passed on to the DSP as TrackInfo. */
struct InfoListenerIface {
  Steinberg_Vst_ChannelContext_IInfoListenerVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
struct View;

/** IComponent: the plugin's bus layout, activation and state, as the host
 *  sees the processing half. */
struct ComponentIface {
  Steinberg_Vst_IComponentVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** IAudioProcessor: setup, speaker arrangements, latency and tail, and
 *  process(), which is the call that arrives on the audio thread. */
struct ProcessorIface {
  Steinberg_Vst_IAudioProcessorVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** IEditController: parameters, their text, the controller's copy of the
 *  state, and the editor. The same Plugin answers it as answers the processor,
 *  so both halves read one set of values. */
struct ControllerIface {
  Steinberg_Vst_IEditControllerVtbl* lpVtbl = nullptr;
  Plugin* owner = nullptr;
};
/** IPlugView: the editor window as the host drives it. Points at the View,
 *  not the Plugin, because a view can outlive the plugin it came from. */
struct ViewIface {
  Steinberg_IPlugViewVtbl* lpVtbl = nullptr;
  View* owner = nullptr;
};
/** The scale interface is a SEPARATE object with its own vtable pointer,
 *  because a caller that queried for it will call through it as if it were an
 *  IPlugViewContentScaleSupport -- handing back the view itself would have it
 *  dispatch setContentScaleFactor into whatever IPlugView keeps at slot 3. */
struct ViewScaleIface {
  Steinberg_IPlugViewContentScaleSupportVtbl* lpVtbl = nullptr;
  View* owner = nullptr;
};

/** IParameterFinder: which parameter's control is under the pointer. */
struct ViewFinderIface {
  Steinberg_Vst_IParameterFinderVtbl* lpVtbl = nullptr;
  View* owner = nullptr;
};

/** What a Linux host's run loop calls: one object for the socket, one for the
 *  time. Separate for the same reason the scale interface is. */
struct ViewEventIface {
  Steinberg_Linux_IEventHandlerVtbl* lpVtbl = nullptr;
  View* owner = nullptr;
};
struct ViewTimerIface {
  Steinberg_Linux_ITimerHandlerVtbl* lpVtbl = nullptr;
  View* owner = nullptr;
};

/**
 * The editor. Its lifetime is INDEPENDENT of the plugin's: a host may create a
 * view, close the window, and release it much later, so it holds a plain
 * pointer back and is told when the plugin goes away.
 */
struct View {
  ViewIface iface;
  ViewScaleIface scaleIface;
  ViewFinderIface finderIface;
  /** Atomic: a host adds and drops references from its audio and UI threads
   *  at once, and a lost update frees an object still in use. */
  std::atomic<Steinberg_uint32> refs{1};
  /** How many of those are the host's run loop's, for the two objects it calls. */
  std::atomic<Steinberg_uint32> loopRefs{0};
  Plugin* plugin = nullptr;
  Steinberg_IPlugFrame* frame = nullptr;
  /** LOGICAL size: what the page is laid out in, whatever the monitor does. */
  uint32_t width = SONORE_UI_WIDTH;
  uint32_t height = SONORE_UI_HEIGHT;
  /** Device pixels per logical pixel, as the host reported it. One until a
   *  host says otherwise, which covers every 100% display and every host that
   *  never asks. */
  float contentScale = 1.0f;
  bool attached = false;
  /** Linux only: the host's loop while it is driving us, holding a reference,
   *  because the host may take its frame back before it closes the view. */
  ViewEventIface eventIface;
  ViewTimerIface timerIface;
  Steinberg_Linux_IRunLoop* runLoop = nullptr;
  bool watchingSocket = false, timing = false;
};

/** Logical pixels to device pixels, rounded rather than truncated: at 150% a
 *  620-pixel editor is 930 and at 125% it is 775, and truncation loses a
 *  pixel off the edge on every odd multiple. */
inline uint32_t scaled(uint32_t logical, float factor) {
  const double v = (double) logical * (double) factor;
  return (uint32_t) (v + 0.5);
}

/**
 * One object, three interfaces.
 */
struct Plugin {
  ComponentIface component;
  ProcessorIface processor;
  ControllerIface controller;
  UnitInfoIface units;
  MidiMappingIface midiMapping;
  NoteExpressionIface noteExpression;
  PhysicalMappingIface physicalMapping;
  ContextRequirementsIface contextRequirements;
  InfoListenerIface infoListener;

  /** Which factory preset the host is showing. Remembered rather than derived
   *  from the parameter values, which would guess wrong the moment a user
   *  turns one knob after loading a preset. */
  // The selected preset lives in the SHARED state, not here: it is saved with
  // everything else, and a copy in the VST3 half would be a second answer to
  // the same question that the state format does not know about.
  Steinberg_int32 currentProgram() const {
    return (Steinberg_int32) shared.selectedPreset.load(std::memory_order_relaxed);
  }
  void setCurrentProgram(Steinberg_int32 index) {
    shared.selectedPreset.store((int32_t) index, std::memory_order_relaxed);
  }
  /**
   * An edit made on the plugin's own face goes to the host (performEdit) and
   * comes back with a block. A preset, an undo or a session loaded in between
   * is newer, and the edit then came back over it: one control stood where
   * the user had left it before the preset, and the preset read "modified".
   * With the host's audio stopped the block may be minutes away.
   *
   * `sent` is what the host was last told and has not brought back; `old` is
   * one of those that a load has replaced, dropped when it comes. Normalised,
   * and -1 for none.
   */
  struct EditInHost {
    std::atomic<double> sent{-1.0}, old{-1.0};
    bool replaced = false; // main thread: the host is owed the value since
  };
  EditInHost editsInHost[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
  /** A host may keep it as a float. */
  static bool sameEdit(double a, double b) { return a >= 0.0 && b >= 0.0 && std::fabs(a - b) < 1e-6; }
  /** [main-thread] Edit `index`, on the plugin's own face, told to the host. */
  void tellHostEdit(int index, double normalised) {
    if (!handler) return;
    EditInHost& e = editsInHost[index];
    e.old.store(-1.0);
    e.sent.store(normalised);
    handler->lpVtbl->performEdit(handler, (Steinberg_Vst_ParamID) index, normalised);
  }
  /** [main-thread] Every value is about to be replaced. */
  void editsReplaced() {
    for (EditInHost& e : editsInHost) {
      const double sent = e.sent.load();
      if (sent < 0.0) continue;
      e.old.store(sent);
      e.replaced = true;
    }
  }
  /** [main-thread] After a load of the plugin's own: the host still has the
   *  edits it replaced, and plays them again to a plugin that forgot. It is
   *  told what those controls are now -- those alone, for which it was given
   *  an edit a moment ago. */
  void tellHostReplacedEdits() {
    for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
      EditInHost& e = editsInHost[i];
      if (!e.replaced) continue;
      e.replaced = false;
      const double now = toNormalised(kDesc.params[i], shared.params[i]);
      if (sameEdit(now, e.old.load())) e.old.store(-1.0); // the same after all
      if (!handler || sameEdit(now, e.sent.load())) continue;
      e.sent.store(now);
      handler->lpVtbl->beginEdit(handler, (Steinberg_Vst_ParamID) i);
      handler->lpVtbl->performEdit(handler, (Steinberg_Vst_ParamID) i, now);
      handler->lpVtbl->endEdit(handler, (Steinberg_Vst_ParamID) i);
    }
  }
  /** [audio-thread] The host's block brings a value. False for one that a load
   *  has replaced since it was sent. */
  bool isNews(Steinberg_Vst_ParamID id, double normalised) {
    EditInHost& e = editsInHost[id];
    double sent = e.sent.load(std::memory_order_relaxed);
    if (sent >= 0.0 && sameEdit(sent, normalised)) e.sent.compare_exchange_strong(sent, -1.0);
    double old = e.old.load();
    if (old < 0.0) return true;
    e.old.compare_exchange_strong(old, -1.0); // once: whatever comes after it is news
    return !sameEdit(old, normalised);
  }
  /** [audio-thread] Which of a block's values are dropped: `dropped` is the
   *  block it was. By the last point, and before the block is cut to follow
   *  the curve there, whose steps are nobody's edit. */
  void takeFromHost(Steinberg_Vst_IParameterChanges* changes) {
    ++blockNumber;
    const Steinberg_int32 count = changes ? changes->lpVtbl->getParameterCount(changes) : 0;
    for (Steinberg_int32 i = 0; i < count; ++i) {
      auto* queue = changes->lpVtbl->getParameterData(changes, i);
      const Steinberg_Vst_ParamID id = queue ? queue->lpVtbl->getParameterId(queue) : (Steinberg_Vst_ParamID) -1;
      if (id >= (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS) continue;
      const Steinberg_int32 points = queue->lpVtbl->getPointCount(queue);
      Steinberg_int32 at = 0;
      Steinberg_Vst_ParamValue value = 0.0;
      if (points > 0 && queue->lpVtbl->getPoint(queue, points - 1, &at, &value) == Steinberg_kResultOk &&
          !isNews(id, value))
        dropped[id] = blockNumber;
    }
  }
  uint64_t blockNumber = 0;
  uint64_t dropped[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1] = {};

  /** The programs process() was last given, and when: see programIsEcho().
   *  Each is the time in milliseconds over the index plus one; 0 is none. */
  std::atomic<uint64_t> recentPrograms[4]{};
  uint32_t recentNext = 0;
  static uint64_t nowMs() {
    return (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  /** [audio-thread] process() has set the parameters to this program's. */
  void programPlayed(int index) {
    if (index < 0 || index > 0xfffe) return;
    recentPrograms[recentNext++ % 4].store(nowMs() << 16 | (uint64_t) (index + 1), std::memory_order_relaxed);
  }
  /**
   * [main-thread] Is a program the controller is given one process() has set?
   *
   * A host playing an automated program tells both, the controller from its
   * interface's own clock, which is later. This is one object, so the
   * controller's program set every parameter again: whatever was automated
   * after the program went back to where the preset has it, and a flat lane
   * says nothing more to put it right. Within a second it is the same news;
   * past that somebody chose it, and process() is given it as well.
   */
  bool programIsEcho(int index) const {
    const uint64_t now = nowMs();
    for (const auto& at : recentPrograms) {
      const uint64_t v = at.load(std::memory_order_relaxed);
      if (v != 0 && (int) (v & 0xffff) == index + 1 && ((now - (v >> 16)) & 0xffffffffffffull) < 1000) return true;
    }
    return false;
  }
  // The same for a parameter. A host playing a lane gives process() its points
  // ahead of time and moves the controller from its interface's clock, a
  // tenth of a second behind or more. Written straight in, a fade that had
  // arrived was pulled back to where it had been, and a flat lane says
  // nothing more to put it right. So a value the controller is given within a
  // second of a point is held: the host reads it back, and the DSP keeps the
  // point's. If no other point comes the last one given was somebody's
  // choice, from a host that tells only the controller, and takes its place.
  // The bypass is a parameter like the others here, 0 or 1.

  /** One parameter's: when process() last had a point for it (0: never), and
   *  what the controller has been given since. */
  struct ControllerValue {
    std::atomic<uint64_t> playedMs{0};
    std::atomic<float> played{0.0f}; ///< and what it set
    std::atomic<float> value{0.0f};
    std::atomic<float> over{0.0f}; ///< what the parameter was then
    std::atomic<bool> held{false};
    /** A state or a preset has replaced the lane's value, and what that was. */
    std::atomic<bool> replaced{false};
    std::atomic<float> before{0.0f};

    bool playedLately(uint64_t now) const {
      const uint64_t at = playedMs.load(std::memory_order_relaxed);
      return at != 0 && (int64_t) (now - at) < 1000;
    }
    void pointPlayed(float set, uint64_t now) {
      held.store(false, std::memory_order_relaxed);
      replaced.store(false, std::memory_order_relaxed);
      played.store(set, std::memory_order_relaxed);
      playedMs.store(now, std::memory_order_relaxed);
    }
    void loaded(float set, uint64_t now) {
      held.store(false, std::memory_order_relaxed);
      if (!playedLately(now)) return;
      if (!replaced.load(std::memory_order_relaxed)) {
        before.store(played.load(std::memory_order_relaxed), std::memory_order_relaxed);
        replaced.store(true, std::memory_order_relaxed);
      }
      played.store(set, std::memory_order_relaxed);
      playedMs.store(now, std::memory_order_relaxed);
    }
    /** Nothing more is held, no block being there to play a point -- but for
     *  what a preset has replaced: the controller may still be on its way
     *  there, and a preset that moves the latency has the host stop. */
    void stopped(uint64_t now) {
      if (!replaced.load(std::memory_order_relaxed) || !playedLately(now)) playedMs.store(0, std::memory_order_relaxed);
    }
    float asHostHasIt(float now, float own) const {
      return held.load(std::memory_order_acquire) && now == over.load(std::memory_order_relaxed)
                 ? value.load(std::memory_order_relaxed)
                 : own;
    }
    /** In one step: a point may be played while the main thread does this. */
    template <typename T>
    void settle(std::atomic<T>& parameter) {
      if (!held.exchange(false, std::memory_order_acq_rel)) return;
      T was = static_cast<T>(over.load(std::memory_order_relaxed));
      parameter.compare_exchange_strong(was, static_cast<T>(value.load(std::memory_order_relaxed)),
                                        std::memory_order_relaxed);
    }
  };
  ControllerValue controllerValues[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
  ControllerValue controllerBypass;
  std::atomic<bool> anyHeld{false};

  /** [audio-thread] process() has set parameter `id` to a point of a lane. */
  void pointPlayed(Steinberg_Vst_ParamID id, uint64_t now) {
    controllerValues[id].pointPlayed(shared.params[id], now);
  }
  /** [main-thread] The controller is given `plain`. False when that is not for
   *  the DSP: held, or late news of what a preset has replaced since. */
  bool takeFromController(Steinberg_Vst_ParamID id, float plain) {
    const ParamInfo& p = kDesc.params[id];
    ControllerValue& c = controllerValues[id];
    return takeFromController(
        c, plain, shared.params[id],
        sameEdit(toNormalised(p, plain), toNormalised(p, c.before.load(std::memory_order_relaxed))));
  }
  bool takeBypassFromController(bool on) {
    return takeFromController(controllerBypass, on ? 1.0f : 0.0f, shared.bypass.engaged ? 1.0f : 0.0f,
                              on == (controllerBypass.before.load(std::memory_order_relaxed) != 0.0f));
  }
  bool takeFromController(ControllerValue& c, float plain, float now, bool isBefore) {
    if (c.playedLately(nowMs())) {
      // Where the lane had it when a program, a preset or a state set it.
      // Held, it went over the preset a second later.
      if (isBefore && c.replaced.load(std::memory_order_relaxed)) {
        c.held.store(false, std::memory_order_relaxed);
        return false;
      }
      // Not if something else has set it since -- a knob of the editor's,
      // which the host now takes back: news, at once.
      if (now == c.played.load(std::memory_order_relaxed)) {
        c.value.store(plain, std::memory_order_relaxed);
        c.over.store(now, std::memory_order_relaxed);
        c.held.store(true, std::memory_order_release);
        anyHeld.store(true, std::memory_order_release);
        return false;
      }
    }
    c.held.store(false, std::memory_order_relaxed);
    return true;
  }
  /** [any thread] Applies what has been held for its second; with `all`, when
   *  no block is coming to play a point in, what has not as well, and holds
   *  no more until one has (see stopped()). Not over a parameter something
   *  else has set since. */
  void settleHeld(bool all) {
    const uint64_t now = nowMs();
    if (all) {
      for (ControllerValue& c : controllerValues) c.stopped(now);
      controllerBypass.stopped(now);
    }
    if (!anyHeld.exchange(false, std::memory_order_acq_rel)) return;
    bool left = false;
    const auto due = [&](const ControllerValue& c) {
      if (!c.held.load(std::memory_order_acquire)) return false;
      if (!c.playedLately(now)) return true;
      left = true;
      return false;
    };
    for (int i = 0; i < SONORE_NUM_PARAMS; ++i)
      if (due(controllerValues[i])) controllerValues[i].settle(shared.params[i].v);
    if (due(controllerBypass)) controllerBypass.settle(shared.bypass.engaged.v);
    if (left) anyHeld.store(true, std::memory_order_release);
  }
  /** [main-thread] Parameter `id` as the host has it: what it gave the
   *  controller, while that is held, and else `own`. */
  float asHostHasIt(int id, float own) const {
    return controllerValues[id].asHostHasIt(shared.params[id], own);
  }
  bool bypassAsHostHasIt() const {
    const float own = shared.bypass.engaged ? 1.0f : 0.0f;
    return controllerBypass.asHostHasIt(own, own) != 0.0f;
  }
  /** [any thread] A state or a preset has set every parameter, and what the
   *  controller still says of the lanes before it is old. */
  void paramsLoaded() {
    const uint64_t now = nowMs();
    for (int i = 0; i < SONORE_NUM_PARAMS; ++i) controllerValues[i].loaded(shared.params[i], now);
  }
  /** [main-thread] What the controller was given before a program it is only
   *  now told of. */
  void forgetHeld() {
    for (ControllerValue& c : controllerValues) c.held.store(false, std::memory_order_relaxed);
  }

  /** Atomic: a host adds and drops references from its audio and UI threads
   *  at once, and a lost update frees an object still in use. */
  std::atomic<Steinberg_uint32> refs{1};
  /** Set when the DSP reports its own state moved; cleared once the host has
   *  been told. Set on the audio thread and read and cleared on the main one,
   *  so it IS an atomic: a SharedFlag, a relaxed std::atomic<bool> that reads
   *  and assigns like a plain bool. Relaxed is enough because nothing is
   *  published through it: it only says the host should be told, and the
   *  host then asks for the state the usual way. */
  clapwrap::SharedFlag stateDirty; // set on the audio thread, cleared on the main one
  /** A state was loaded, and the note names may be another kit's: looked at
   *  from the next poll, not from inside the host's own call. */
  clapwrap::SharedFlag lookAtNoteNames;
  /** The last state blob applied, as a hash, so the controller's copy of the
   *  same restore is recognised rather than loaded a second time. */
  uint64_t lastStateHash = 0;
  bool haveLastState = false;
  /** Last value the host set for each (channel, controller). Kept because a
   *  host reads parameters back for display and for its own automation lanes,
   *  and a parameter that forgets what it was told is a parameter that
   *  pluginval fails. Held here rather than in the shared DSP state: it is
   *  this format's private plumbing, not something the DSP or the other
   *  wrappers should carry. */
  // Atomic, relaxed: process() writes the value a host's block carried, the
  // controller writes what the host set and reads it back -- two threads on
  // one float, which is a data race however small the float.
  struct MidiCcValues {
    std::atomic<float> v[kMidiChannels][kMidiSlots];
    MidiCcValues() {
      for (int c = 0; c < kMidiChannels; ++c)
        for (int n = 0; n < kMidiSlots; ++n) v[c][n] = (float) midiCcDefault(n);
    }
  };
  MidiCcValues midiCc;

  /** Which note each noteId belongs to.
   *
   *  VST3 identifies a note expression event by its noteId ALONE: the event
   *  carries no key and no channel. The DSP finds the note by that id, and by
   *  key and channel where the event or its voice has none (see
   *  NoteExpressionBuffer), so this wrapper has to remember the association
   *  itself.
   *
   *  Leaving it out did not look like a bug: the fields simply stayed at their
   *  defaults and every expression event addressed key 0 on channel 0, so
   *  nothing matched and nothing moved. It went unseen because until
   *  INoteExpressionController existed no host would send one.
   *
   *  Fixed size and no allocation: this is touched from process(). */
  struct NoteIdMap {
    static constexpr int kSize = 128;
    Steinberg_int32 id[kSize];
    Steinberg_int16 key[kSize];
    Steinberg_int16 channel[kSize];
    /** Let go, and maybe still sounding: a host goes on bending a note in its
     *  release, and VST3 never says that one has ended. */
    bool released[kSize];
    uint32_t age[kSize]; // when it was last struck or let go, by a count of both
    uint32_t moves = 0;
    NoteIdMap() { clear(); }
    /** Every note forgotten: the host has stopped the plugin, and no note-off
     *  is coming for what was down. */
    void clear() {
      for (int i = 0; i < kSize; ++i) { id[i] = -1; key[i] = 0; channel[i] = 0; released[i] = false; age[i] = 0; }
      moves = 0;
    }
    void add(Steinberg_int32 nid, Steinberg_int16 k, Steinberg_int16 ch) {
      if (nid < 0) return; // a host that assigns no id cannot express per-note
      int freeSlot = -1, oldest = 0;
      const uint32_t now = ++moves;
      for (int i = 0; i < kSize; ++i) {
        if (id[i] == nid) { key[i] = k; channel[i] = ch; released[i] = false; age[i] = now; return; }
        if (id[i] < 0 && freeSlot < 0) freeSlot = i;
        if (released[i] != released[oldest] ? released[i] : now - age[i] > now - age[oldest]) oldest = i;
      }
      // Out of slots, the note let go longest ago makes room. With none let
      // go, 128 are sounding at once. Dropping the OLDEST
      // rather than refusing the newest matches how voice stealing behaves:
      // the note the player just pressed is the one they are listening to.
      // It was the first slot whatever was in it, which from the 130th note
      // on was the one struck a moment before.
      const int slot = freeSlot >= 0 ? freeSlot : oldest;
      id[slot] = nid;
      key[slot] = k;
      channel[slot] = ch;
      released[slot] = false;
      age[slot] = now;
    }
    void release(Steinberg_int32 nid) {
      if (nid < 0) return;
      for (int i = 0; i < kSize; ++i)
        if (id[i] == nid) {
          if (!released[i]) age[i] = ++moves;
          released[i] = true;
          return;
        }
    }
    /** `down` finds only a note not let go yet. */
    bool find(Steinberg_int32 nid, Steinberg_int16* k, Steinberg_int16* ch, bool down = false) const {
      if (nid < 0) return false;
      for (int i = 0; i < kSize; ++i)
        if (id[i] == nid) { *k = key[i]; *ch = channel[i]; return !down || !released[i]; }
      return false;
    }
    /** Has note `nid` been let go, while another holds its key down? What is
     *  still sent for it is then nothing MIDI can say: by the key alone it is
     *  the other note's. */
    bool keyIsAnothers(Steinberg_int32 nid) const {
      Steinberg_int16 k = 0, ch = 0;
      if (!find(nid, &k, &ch) || find(nid, &k, &ch, /*down=*/true)) return false;
      for (int i = 0; i < kSize; ++i)
        if (id[i] >= 0 && !released[i] && key[i] == k && channel[i] == ch) return true;
      return false;
    }
  };
  NoteIdMap noteIds;
  Steinberg_Vst_IComponentHandler* handler = nullptr;
  View* view = nullptr;

  /** Everything the formats share: DSP, parameters, meters, the UI queue. */
  Instance shared;

  double sampleRate = 48000.0;
  int32_t maxBlock = 512;
  /** [audio-thread] The SysEx a block sends when it is played in pieces, all
   *  of it (sliceEventAdd): sized as the plugin is activated, for one that
   *  sends MIDI. */
  std::vector<uint8_t> sysexOut;
  size_t sysexOutUsed = 0;
  bool active = false;
  /** Has it played anything since it was last made ready? What a stop has to
   *  forget (processorSetProcessing). */
  bool played = false;
  /** [audio-thread] Sample-accurate automation (AutomationCurve): what each
   *  parameter was as the host's block began, and the last block in which its
   *  automation was still on the move at the end. */
  double curveFrom[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1] = {};
  uint64_t curveMoving[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1] = {};
  uint64_t curveBlock = 1;
  /** Negotiated main-bus arrangement; sidechain stays mono/stereo. */
  Steinberg_Vst_SpeakerArrangement mainArr = 0;
  Steinberg_Vst_SpeakerArrangement scArr = 0;
};

void destroyPlugin(Plugin* self);

// ── FUnknown, shared by all three interfaces ─────────────────────────────────

inline Steinberg_tresult queryPlugin(Plugin* self, const Steinberg_TUID iid, void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  *obj = nullptr;
  if (sameUid(iid, Steinberg_FUnknown_iid) || sameUid(iid, Steinberg_IPluginBase_iid) ||
      sameUid(iid, Steinberg_Vst_IComponent_iid)) {
    *obj = &self->component;
  } else if (sameUid(iid, Steinberg_Vst_IAudioProcessor_iid)) {
    *obj = &self->processor;
  } else if (sameUid(iid, Steinberg_Vst_IEditController_iid)) {
    *obj = &self->controller;
  } else if (sameUid(iid, Steinberg_Vst_IProcessContextRequirements_iid)) {
    *obj = &self->contextRequirements;
  } else if (sameUid(iid, Steinberg_Vst_INoteExpressionController_iid) && kDesc.supportsMpe) {
    // Only a DSP that actually plays expressively. Declaring expression types
    // a plugin then ignores is how a host ends up routing a whole controller
    // into something that hears none of it.
    *obj = &self->noteExpression;
  } else if (sameUid(iid, Steinberg_Vst_INoteExpressionPhysicalUIMapping_iid) &&
             kDesc.supportsMpe) {
    *obj = &self->physicalMapping;
  } else if (sameUid(iid, Steinberg_Vst_ChannelContext_IInfoListener_iid) &&
             clapwrap::WantsTrackInfo<SonoreDsp>::value) {
    // Only a DSP that asked. A host gathers the track's name and colour to
    // hand over here; doing that for a plugin which drops it is work done for
    // nobody.
    *obj = &self->infoListener;
  } else if (sameUid(iid, Steinberg_Vst_IMidiMapping_iid) && wantsMidiMapping()) {
    // Only a plugin that takes MIDI. Offering this on an effect would have a
    // host publishing 2080 hidden parameters that nothing will ever read.
    *obj = &self->midiMapping;
  } else if (sameUid(iid, Steinberg_Vst_IUnitInfo_iid) && (unitCount() > 0 || hasPrograms())) {
    // Offered when there is a hierarchy to describe -- OR a program list,
    // which lives on a unit and is unreachable without this interface.
    //
    // That second clause was missing and it made the factory presets
    // invisible on exactly the plugins most likely to have them: the
    // saturator declares three presets and no parameter groups, so unitCount
    // was zero, IUnitInfo was refused, and the list nobody could reach may as
    // well not have existed.
    *obj = &self->units;
  } else {
    return Steinberg_kNoInterface;
  }
  ++self->refs;
  return Steinberg_kResultOk;
}

inline Steinberg_uint32 addRefPlugin(Plugin* self) { return ++self->refs; }

inline Steinberg_uint32 releasePlugin(Plugin* self) {
  const Steinberg_uint32 n = --self->refs;
  if (n == 0) destroyPlugin(self);
  return n;
}

#define SONORE_VST3_UNKNOWN(Shim, recover)                                                    \
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE Shim##QueryInterface(                       \
      void* self, const Steinberg_TUID iid, void** obj) {                                     \
    return queryPlugin(recover(self), iid, obj);                                              \
  }                                                                                           \
  static Steinberg_uint32 SMTG_STDMETHODCALLTYPE Shim##AddRef(void* self) {                   \
    return addRefPlugin(recover(self));                                                       \
  }                                                                                           \
  static Steinberg_uint32 SMTG_STDMETHODCALLTYPE Shim##Release(void* self) {                  \
    return releasePlugin(recover(self));                                                      \
  }

/** Per-note pressure as a note expression. VST3 has no standard id for it and
 *  carries it as poly pressure, which a host cannot draw, edit or map as it can
 *  an expression, so this is the first of the ids VST3 leaves to the plugin.
 *  Saved in a host's projects: never renumbered. */
constexpr Steinberg_Vst_NoteExpressionTypeID kPressureExpressionId =
    Steinberg_Vst_NoteExpressionTypeIDs_kCustomStart;

/** Units: one per declared group, plus the mandatory root. */
inline int unitCount() { // NOLINT: forward-declared above
  const GroupTable& groups = clapwrap::descriptorGroups();
  if (groups.count > 0) return groups.count + 1; // root plus one per group
  // A plugin with no groups still needs a ROOT unit when it has programs: a
  // program list belongs to a unit, and a host looks for it by asking a unit
  // which list it owns. Offering the list with no unit to hang it on is a
  // list nothing can reach -- which is what the saturator had for one build.
  return hasPrograms() ? 1 : 0;
}

inline Steinberg_Vst_UnitID unitIdFor(const ParamInfo& p) {
  const GroupTable& groups = clapwrap::descriptorGroups();
  const int g = groups.indexOf(p.group);
  return g >= 0 ? (Steinberg_Vst_UnitID) (g + 1) : 0; // 0 is the root unit
}

inline Plugin* ownerOfUnits(void* p) { return ((UnitInfoIface*) p)->owner; }

inline Plugin* ownerOfComponent(void* p) { return ((ComponentIface*) p)->owner; }
inline Plugin* ownerOfProcessor(void* p) { return ((ProcessorIface*) p)->owner; }
inline Plugin* ownerOfController(void* p) { return ((ControllerIface*) p)->owner; }
inline Plugin* ownerOfMidiMapping(void* p) { return ((MidiMappingIface*) p)->owner; }
inline Plugin* ownerOfNoteExpression(void* p) { return ((NoteExpressionIface*) p)->owner; }
inline Plugin* ownerOfPhysicalMapping(void* p) { return ((PhysicalMappingIface*) p)->owner; }
inline Plugin* ownerOfContextReq(void* p) { return ((ContextRequirementsIface*) p)->owner; }
inline Plugin* ownerOfInfoListener(void* p) { return ((InfoListenerIface*) p)->owner; }

SONORE_VST3_UNKNOWN(component, ownerOfComponent)
SONORE_VST3_UNKNOWN(processor, ownerOfProcessor)
SONORE_VST3_UNKNOWN(controller, ownerOfController)
SONORE_VST3_UNKNOWN(units, ownerOfUnits)
SONORE_VST3_UNKNOWN(midiMapping, ownerOfMidiMapping)
SONORE_VST3_UNKNOWN(noteExpression, ownerOfNoteExpression)
SONORE_VST3_UNKNOWN(physicalMapping, ownerOfPhysicalMapping)
SONORE_VST3_UNKNOWN(contextReq, ownerOfContextReq)
SONORE_VST3_UNKNOWN(infoListener, ownerOfInfoListener)

#undef SONORE_VST3_UNKNOWN

// ── State, shared with the CLAP wrapper ──────────────────────────────────────
// The SAME versioned `SNRS` blob, so a session saved by the VST3 build loads in
// the CLAP build and vice versa: one product, one state format.

inline Steinberg_tresult writeState(Plugin* self, Steinberg_IBStream* stream) {
  if (!stream) return Steinberg_kInvalidArgument;
  self->settleHeld(false);
  // What the host reads back is what it saves: a knob it moved within a second
  // of playing a lane is still held from the DSP, and was not in the project.
  float settings[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
  for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
    const float own = clapwrap::settingOf(self->shared, i);
    settings[i] = clapwrap::isReadout(i) ? own : self->asHostHasIt(i, own);
  }
  const bool bypassed = self->bypassAsHostHasIt();
  // The FORMAT lives in clap_wrapper.h and is written once. This file used to
  // carry its own copy, and the two drifted: the shared one learned to reset
  // unknown parameters to their defaults, to read a v1 blob's bypass as off,
  // and to hand an empty bag to a DSP whose blob predates bags, and this one
  // learned none of it. The same session file restored differently depending
  // on which build of the same plugin opened it.
  return clapwrap::saveStateBody(&self->shared,
                                 [stream](const void* data, size_t size) -> size_t {
                                   Steinberg_int32 wrote = 0;
                                   constexpr size_t kMost = (size_t) 1 << 30; // it counts in int32
                                   if (stream->lpVtbl->write(stream, (void*) data,
                                                             (Steinberg_int32) (size < kMost ? size : kMost),
                                                             &wrote) != Steinberg_kResultOk)
                                     return 0;
                                   return wrote > 0 ? (size_t) wrote : 0;
                                 },
                                 clapwrap::StateScope::Session, nullptr, settings, &bypassed)
             ? Steinberg_kResultOk
             : Steinberg_kResultFalse;
}

/** The whole stream, read to its end. A state blob is small; holding it is
 *  what lets the same restore be recognised when it arrives twice.
 *
 *  What a read returned is kept whatever the call answered. IBStream does
 *  not say what a short read returns, and the VST3 SDK's own FileStream
 *  answers one with the bytes it had and kResultFalse, which a host's
 *  stream built the same way does too. That piece was dropped and the read
 *  stopped: for a state under 4 KB, the whole of it, so the session
 *  reopened at its defaults and the host was told the load had failed.
 *
 *  Past 256 MB the stream is asked where it ends, and one that cannot say is
 *  read no further: it may have no end. The reading used to stop there
 *  whatever the stream was, so a sampler holding more than that in its
 *  session saved all of it and could not open it again. */
inline void readWholeStream(Steinberg_IBStream* stream, std::vector<uint8_t>& out) {
  out.clear();
  uint8_t chunk[4096];
  constexpr Steinberg_int32 kChunk = (Steinberg_int32) sizeof(chunk);
  uint64_t most = (uint64_t) 256 << 20;
  for (;;) {
    Steinberg_int32 got = 0;
    const Steinberg_tresult result = stream->lpVtbl->read(stream, chunk, kChunk, &got);
    if (got > 0) out.insert(out.end(), chunk, chunk + (got < kChunk ? got : kChunk));
    if (result != Steinberg_kResultOk || got <= 0) break;
    if ((uint64_t) out.size() < most) continue;
    Steinberg_int64 here = -1, end = -1, back = -1;
    if (stream->lpVtbl->tell(stream, &here) != Steinberg_kResultOk || here < 0 ||
        stream->lpVtbl->seek(stream, 0, Steinberg_IBStream_IStreamSeekMode_kIBSeekEnd, &end) !=
            Steinberg_kResultOk ||
        stream->lpVtbl->seek(stream, here, Steinberg_IBStream_IStreamSeekMode_kIBSeekSet, &back) !=
            Steinberg_kResultOk ||
        end <= here)
      break;
    most = (uint64_t) out.size() + (uint64_t) (end - here);
  }
}

inline uint64_t stateHash(const std::vector<uint8_t>& bytes) {
  uint64_t h = 1469598103934665603ull; // FNV-1a
  for (uint8_t b : bytes) h = (h ^ b) * 1099511628211ull;
  return h ^ (uint64_t) bytes.size();
}

/** Which preset file the host is reading this state from, UTF-8, or empty:
 *  what a host that knows says through IStreamAttributes. A project's state
 *  and a track preset's are not a preset of this plugin, and a host may name
 *  their file without saying what it is: only a .vstpreset counts. */
inline std::string presetFileOf(Steinberg_IBStream* stream) {
  Steinberg_Vst_IStreamAttributes* about = nullptr;
  if (stream->lpVtbl->queryInterface(stream, Steinberg_Vst_IStreamAttributes_iid, (void**) &about) !=
          Steinberg_kResultOk ||
      !about)
    return std::string();
  std::string path;
  // The stream's own, and not ours to release.
  if (Steinberg_Vst_IAttributeList* list = about->lpVtbl->getAttributes(about)) {
    const auto text = [list](Steinberg_Vst_CString key) {
      std::vector<Steinberg_Vst_TChar> wide(4097, 0);
      if (list->lpVtbl->getString(list, key, wide.data(), (Steinberg_uint32) (4096 * sizeof(wide[0]))) !=
          Steinberg_kResultOk)
        return std::string();
      return utf16ToUtf8(wide.data(), 4096);
    };
    const std::string kind = text(Steinberg_Vst_PresetAttributes_kStateType);
    if (kind != Steinberg_Vst_StateType_kProject && kind != Steinberg_Vst_StateType_kTrackPreset)
      path = text(Steinberg_Vst_PresetAttributes_kFilePathStringType);
  }
  about->lpVtbl->release(about);
  return fileExtension(path) == ".vstpreset" ? path : std::string();
}

/** `preset` is presetFileOf(). A preset brings its sound: the samples beside it
 *  are found, and it neither bypasses the track nor resizes the editor, as in
 *  the plugin's own preset bar and in CLAP. */
inline Steinberg_tresult applyStateBytes(Plugin* self, const std::vector<uint8_t>& bytes,
                                         const std::string& preset = std::string()) {
  std::vector<uint8_t> found = bytes;
  if (!preset.empty()) clapwrap::findStateFilesIn(found, parentPath(preset));
  size_t pos = 0;
  const bool ok = clapwrap::loadStateBody(
      &self->shared,
      [&](void* data, size_t size) -> size_t {
        const size_t take = size < found.size() - pos ? size : found.size() - pos;
        if (take) std::memcpy(data, found.data() + pos, take);
        pos += take;
        return take;
      },
      preset.empty() ? clapwrap::StateScope::Session : clapwrap::StateScope::Restore);
  if (!ok) return Steinberg_kResultFalse;
  self->paramsLoaded();
  if (preset.empty()) // which leaves the bypass as it is
    self->controllerBypass.loaded(self->shared.bypass.engaged ? 1.0f : 0.0f, Plugin::nowMs());
  self->lastStateHash = stateHash(bytes);
  self->haveLastState = true;
  self->lookAtNoteNames = true;
  return Steinberg_kResultOk;
}

inline Steinberg_tresult readState(Plugin* self, Steinberg_IBStream* stream) {
  if (!stream) return Steinberg_kInvalidArgument;
  // Held whole and copied, before loadStateBody() is there to catch anything.
  return clapwrap::unlessThrown((Steinberg_tresult) Steinberg_kResultFalse, [&] {
    std::vector<uint8_t> bytes;
    readWholeStream(stream, bytes);
    return applyStateBytes(self, bytes, presetFileOf(stream));
  });
}

// ── IComponent ───────────────────────────────────────────────────────────────

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentInitialize(
    void* self, Steinberg_FUnknown* context) {
  Plugin* plugin = ownerOfComponent(self);

  // VST3 makes you ask. The context handed to initialize is an FUnknown that
  // MAY be an IHostApplication, and that is the only place a host names
  // itself -- there is no version or vendor in it, unlike CLAP, so those stay
  // empty rather than being invented.
  //
  // The parameter used to be discarded entirely, which is why a plugin could
  // not tell Cubase from Reaper and had to apply every host workaround to
  // everybody.
  if (context) {
    Steinberg_Vst_IHostApplication* app = nullptr;
    if (context->lpVtbl->queryInterface(context, Steinberg_Vst_IHostApplication_iid,
                                        (void**) &app) == Steinberg_kResultOk &&
        app) {
      Steinberg_Vst_String128 wide{};
      if (app->lpVtbl->getName(app, wide) == Steinberg_kResultOk)
        plugin->shared.hostInfo.name = utf16ToUtf8(wide, 128);
      app->lpVtbl->release(app);
    }
  }
  clapwrap::sendHostInfo(plugin->shared.dsp, plugin->shared.hostInfo);

  plugin->shared.mainChannels = clapwrap::defaultMainChannels();
  plugin->mainArr = defaultArrangementFor(plugin->shared.mainChannels);
  plugin->shared.mainChannelMask = roleMaskFromArrangement(plugin->mainArr);
  plugin->scArr = defaultArrangementFor(2);
  for (int i = 0; i < SONORE_NUM_PARAMS && i < kDesc.numParams; ++i)
    plugin->shared.params[i] = kDesc.params[i].defaultValue;
  return Steinberg_kResultOk;
}

/** Keep the host's component handler as COM says: a reference held while it
 *  is kept, given back when it is replaced or the controller terminates. A
 *  bare pointer left the plugin calling performEdit into whatever a host had
 *  freed after letting go of its own reference. */
inline void keepHandler(Plugin* plugin, Steinberg_Vst_IComponentHandler* handler) {
  if (handler == plugin->handler) return;
  if (handler) handler->lpVtbl->addRef(handler);
  Steinberg_Vst_IComponentHandler* previous = plugin->handler;
  plugin->handler = handler;
  if (previous) previous->lpVtbl->release(previous);
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentTerminate(void* self) {
  // One object is both component and controller, and a host terminates it
  // once, through either: both let the handler go.
  keepHandler(ownerOfComponent(self), nullptr);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentGetControllerClassId(
    void*, Steinberg_TUID classId) {
  // Same class: this is a single-component effect, and saying so is what tells
  // the host not to go looking for a separate controller object.
  std::memcpy(classId, componentUid(), sizeof(Steinberg_TUID));
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentSetIoMode(void*, Steinberg_Vst_IoMode) {
  return Steinberg_kResultOk;
}

static Steinberg_int32 SMTG_STDMETHODCALLTYPE componentGetBusCount(void*,
                                                                   Steinberg_Vst_MediaType type,
                                                                   Steinberg_Vst_BusDirection dir) {
  if (type == Steinberg_Vst_MediaTypes_kAudio) {
    // A synth has no audio input: declaring one makes hosts feed it silence and
    // show a meaningless input meter.
    if (dir == Steinberg_Vst_BusDirections_kInput && kDesc.isInstrument) return 0;
    if (dir == Steinberg_Vst_BusDirections_kInput && clapwrap::TakesSidechain<SonoreDsp>::value)
      return 2;
    if (dir == Steinberg_Vst_BusDirections_kOutput)
      return 1 + (Steinberg_int32) clapwrap::numAuxOutputs();
    return 1;
  }
  if (type == Steinberg_Vst_MediaTypes_kEvent) {
    if (dir == Steinberg_Vst_BusDirections_kInput)
      return clapwrap::wantsMidiIn() ? 1 : 0;
    return kDesc.producesMidi ? 1 : 0;
  }
  return 0;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentGetBusInfo(
    void* self, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir,
    Steinberg_int32 index, Steinberg_Vst_BusInfo* bus) {
  if (!bus || index < 0) return Steinberg_kInvalidArgument;
  if (index >= componentGetBusCount(self, type, dir)) return Steinberg_kInvalidArgument;
  std::memset(bus, 0, sizeof(*bus));
  bus->mediaType = type;
  bus->direction = dir;
  const bool sidechain = type == Steinberg_Vst_MediaTypes_kAudio &&
                         dir == Steinberg_Vst_BusDirections_kInput && index == 1;
  const bool auxOut = type == Steinberg_Vst_MediaTypes_kAudio &&
                      dir == Steinberg_Vst_BusDirections_kOutput && index >= 1;
  // The sidechain is an AUX bus: hosts show it as a routable key input rather
  // than wiring the track's own signal into it.
  bus->busType =
      (sidechain || auxOut) ? Steinberg_Vst_BusTypes_kAux : Steinberg_Vst_BusTypes_kMain;
  bus->flags = 1; // kDefaultActive
  if (type == Steinberg_Vst_MediaTypes_kAudio) {
    Plugin* plugin = ownerOfComponent(self);
    const uint32_t width =
        sidechain  ? (plugin->scArr ? speakerCount(plugin->scArr) : 2)
        : auxOut   ? clapwrap::auxBusChannels((uint32_t) index - 1)
                   : (plugin->mainArr ? speakerCount(plugin->mainArr)
                                      : clapwrap::defaultMainChannels());
    bus->channelCount = (Steinberg_int32) width;
    toString128(sidechain ? "Sidechain"
                : auxOut  ? kDesc.auxOutputs[index - 1].name
                : (dir == Steinberg_Vst_BusDirections_kInput ? "Input" : "Output"),
                bus->name);
  } else {
    // An event bus's channelCount is its number of MIDI CHANNELS. It said 1,
    // and hosts take that at its word: some route or map only channel 1, which
    // is the end of the 16-channel IMidiMapping below and of MPE, whose whole
    // design is one channel per note.
    bus->channelCount = 16;
    toString128(dir == Steinberg_Vst_BusDirections_kInput ? "MIDI In" : "MIDI Out", bus->name);
  }
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentGetRoutingInfo(
    void*, Steinberg_Vst_RoutingInfo*, Steinberg_Vst_RoutingInfo*) {
  return Steinberg_kResultFalse;
}

/** Which buses the host uses, for ctx.sidechainActive and ctx.isAuxActive().
 *  The answer was dropped, so a compressor never heard that nothing was
 *  plugged into its key. One the host never mentions counts as in use. */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentActivateBus(void* self,
                                                                     Steinberg_Vst_MediaType type,
                                                                     Steinberg_Vst_BusDirection dir,
                                                                     Steinberg_int32 index,
                                                                     Steinberg_TBool state) {
  if (type != Steinberg_Vst_MediaTypes_kAudio || index < 0 ||
      (uint32_t) index > clapwrap::kMaxAuxOutputs)
    return Steinberg_kResultOk;
  Plugin* plugin = ownerOfComponent(self);
  if (dir == Steinberg_Vst_BusDirections_kInput)
    plugin->shared.inputPortActive[(uint32_t) index] = state != 0;
  else
    plugin->shared.outputPortActive[(uint32_t) index] = state != 0;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentSetActive(void* self,
                                                                   Steinberg_TBool state) {
  Plugin* plugin = ownerOfComponent(self);
  plugin->active = state != 0;
  plugin->settleHeld(true);
  // A main-thread call every host makes, for one that never polls a
  // parameter: the output guard's report, if one is still owed.
  clapwrap::reportOutputGuard(&plugin->shared);
  if (plugin->active) {
    // Through the shared prepare, not around it: it also releases every key
    // the editor's keyboard shows held (the DSP is about to forget its voices)
    // and gives a licensed build's gate the real rate. This wrapper called
    // dsp.prepare itself and got neither. The maximum block is setup's, with
    // the same fallback setupProcessing applied, rather than a raw zero.
    plugin->shared.sampleRate = plugin->sampleRate;
    // Whatever was queued for a block before this activation is not for one
    // after it.
    clapwrap::discardEvents(&plugin->shared);
    const bool ready = clapwrap::makeReady(&plugin->shared, [plugin] {
      clapwrap::prepareDsp(&plugin->shared); // the one place allocation is allowed
      plugin->noteIds.clear();
      plugin->played = false;
      // The host reads getLatencySamples after activating, so whatever the DSP
      // says now is what the host already knows. Unseeded, the first parameter
      // poll compared it with zero and sent restartComponent(kLatencyChanged)
      // for every plugin with latency -- an engine restart per instance at
      // project load, for nothing.
      plugin->shared.reportedLatency = clapwrap::dspLatency(plugin->shared.dsp);
      // Sized to the block the DSP was prepared for, which is the most process()
      // hands it. A host that set up with no maximum got a one-sample silence
      // here and a 128-frame DSP.
      plugin->shared.bypass.prepare(plugin->sampleRate, plugin->shared.maxFrames,
                                    plugin->shared.reportedLatency, plugin->shared.mainChannels,
                                    clapwrap::HasLatency<SonoreDsp>::value
                                        ? clapwrap::BypassState::roomFor(plugin->shared.reportedLatency,
                                                                         plugin->sampleRate)
                                        : 0);
      if (clapwrap::TakesSidechain<SonoreDsp>::value) {
        const size_t n = (size_t) plugin->shared.maxFrames;
        plugin->shared.scSilence.assign(n, 0.0f);
        if (clapwrap::supportsDouble()) plugin->shared.scSilence64.assign(n, 0.0);
      }
      clapwrap::prepareSpareOutput(&plugin->shared);
      // As much as sixteen full pieces send.
      if (kDesc.producesMidi) plugin->sysexOut.assign((size_t) MidiBuffer::kSysexCapacity * 16, 0);
    });
    if (!ready) {
      plugin->active = false;
      return Steinberg_kResultFalse;
    }
  }
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentSetState(void* self,
                                                                  Steinberg_IBStream* stream) {
  return readState(ownerOfComponent(self), stream);
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE componentGetState(void* self,
                                                                  Steinberg_IBStream* stream) {
  return writeState(ownerOfComponent(self), stream);
}

// ── IAudioProcessor ──────────────────────────────────────────────────────────

static Steinberg_tresult SMTG_STDMETHODCALLTYPE processorSetBusArrangements(
    void* self, Steinberg_Vst_SpeakerArrangement* inputs, Steinberg_int32 numIns,
    Steinberg_Vst_SpeakerArrangement* outputs, Steinberg_int32 numOuts) {
  Plugin* plugin = ownerOfProcessor(self);
  const Steinberg_int32 wantIns =
      kDesc.isInstrument ? 0 : (clapwrap::TakesSidechain<SonoreDsp>::value ? 2 : 1);
  const Steinberg_int32 wantOuts = 1 + (Steinberg_int32) clapwrap::numAuxOutputs();
  if (numOuts != wantOuts || !outputs) return Steinberg_kResultFalse;
  if (numIns != wantIns) return Steinberg_kResultFalse;
  // Each aux output keeps the width the descriptor declared for it.
  for (Steinberg_int32 i = 1; i < wantOuts; ++i)
    if (speakerCount(outputs[i]) != clapwrap::auxBusChannels((uint32_t) i - 1))
      return Steinberg_kResultFalse;
  const uint32_t outCount = speakerCount(outputs[0]);
  if (!clapwrap::channelCountAllowed(outCount)) return Steinberg_kResultFalse;
  // Effects are symmetric by contract: the main input must match the output.
  if (wantIns >= 1) {
    if (!inputs || inputs[0] != outputs[0]) return Steinberg_kResultFalse;
  }
  if (wantIns >= 2) {
    const uint32_t scCount = speakerCount(inputs[1]);
    if (scCount < 1 || scCount > 2) return Steinberg_kResultFalse;
    plugin->scArr = inputs[1];
  }
  plugin->mainArr = outputs[0];
  plugin->shared.mainChannels = outCount;
  // Translated, not copied: the speaker bits match our roles only up to 17,
  // and a mono track's kMono is bit 19 -- our top side right.
  plugin->shared.mainChannelMask = roleMaskFromArrangement(outputs[0]);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE processorGetBusArrangement(
    void* self, Steinberg_Vst_BusDirection dir, Steinberg_int32 index,
    Steinberg_Vst_SpeakerArrangement* arr) {
  if (!arr) return Steinberg_kInvalidArgument;
  Plugin* plugin = ownerOfProcessor(self);
  const Steinberg_Vst_SpeakerArrangement main =
      plugin->mainArr ? plugin->mainArr
                      : defaultArrangementFor(clapwrap::defaultMainChannels());
  if (dir == Steinberg_Vst_BusDirections_kOutput) {
    if (index == 0) {
      *arr = main;
      return Steinberg_kResultOk;
    }
    if ((uint32_t) index <= clapwrap::numAuxOutputs()) {
      *arr = defaultArrangementFor(clapwrap::auxBusChannels((uint32_t) index - 1));
      return Steinberg_kResultOk;
    }
  }
  if (dir == Steinberg_Vst_BusDirections_kInput && !kDesc.isInstrument) {
    if (index == 0) {
      *arr = main;
      return Steinberg_kResultOk;
    }
    if (index == 1 && clapwrap::TakesSidechain<SonoreDsp>::value) {
      *arr = plugin->scArr ? plugin->scArr : defaultArrangementFor(2);
      return Steinberg_kResultOk;
    }
  }
  return Steinberg_kInvalidArgument;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE processorCanProcessSampleSize(
    void*, Steinberg_int32 symbolicSampleSize) {
  // 64-bit is accepted only by a DSP that genuinely speaks it; for a float-only
  // DSP we decline rather than silently downcasting the host's 64-bit path.
  if (symbolicSampleSize == Steinberg_Vst_SymbolicSampleSizes_kSample32)
    return Steinberg_kResultTrue;
  if (symbolicSampleSize == Steinberg_Vst_SymbolicSampleSizes_kSample64 &&
      clapwrap::supportsDouble())
    return Steinberg_kResultTrue;
  return Steinberg_kResultFalse;
}

static Steinberg_uint32 SMTG_STDMETHODCALLTYPE processorGetLatencySamples(void* self) {
  return clapwrap::askLatency(ownerOfProcessor(self)->shared.dsp);
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE processorSetupProcessing(
    void* self, Steinberg_Vst_ProcessSetup* setup) {
  if (!setup) return Steinberg_kInvalidArgument;
  Plugin* plugin = ownerOfProcessor(self);
  // A host that does not know the block size says so with zero or less; one
  // that names a rate or a block nothing can be prepared for is refused, and
  // keeps what it had.
  const Steinberg_int32 block = setup->maxSamplesPerBlock > 0 ? setup->maxSamplesPerBlock : 128;
  if (!clapwrap::canPrepareFor(setup->sampleRate, (uint32_t) block))
    return Steinberg_kInvalidArgument;
  plugin->sampleRate = setup->sampleRate;
  plugin->maxBlock = block;
  // VST3 says which kind of render this is here rather than through an
  // extension. kPrefetch is disk streaming ahead of playback -- still driven
  // by a clock, so it counts as real time; only kOffline is a bounce.
  plugin->shared.offline = setup->processMode == Steinberg_Vst_ProcessModes_kOffline;
  plugin->shared.maxFrames = (uint32_t) block;
  return Steinberg_kResultOk;
}

/** The only word VST3 has for "forget what you were playing": a host says it by
 *  stopping the processing and starting it again. Ignored, the song started
 *  over inside the last one's reverb, and a note held at the stop was held.
 *  Only what has played since it was last made ready is reset: a host also
 *  says this right after activating, when there is nothing to forget. */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE processorSetProcessing(void* self,
                                                                       Steinberg_TBool state) {
  Plugin* plugin = ownerOfProcessor(self);
  if (!state) plugin->settleHeld(true);
  if (!state && plugin->active && plugin->played) {
    clapwrap::resetInstance(&plugin->shared);
    plugin->noteIds.clear();
    plugin->played = false;
  }
  return Steinberg_kResultOk;
}

static Steinberg_uint32 SMTG_STDMETHODCALLTYPE processorGetTailSamples(void* self) {
  const uint32_t tail = clapwrap::askTail(ownerOfProcessor(self)->shared.dsp);
  return tail >= 2147483647u ? 0xFFFFFFFFu : tail; // Vst::kInfiniteTail
}

/** Musical time, VST3's spelling of it. Unlike CLAP's fixed-point beats these
 *  are already doubles in quarter notes, so the conversion is only about which
 *  validity flags the host set. */
inline TransportInfo readTransport(const Steinberg_Vst_ProcessContext* ctx) {
  TransportInfo info;
  if (!ctx) return info;
  info.isPlaying = (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying) != 0;
  info.isRecording = (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kRecording) != 0;
  info.isLooping = (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kCycleActive) != 0;
  if (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid) {
    info.tempo = ctx->tempo;
    info.hasTempo = true;
  }
  if (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid) {
    info.positionBeats = ctx->projectTimeMusic;
    info.hasBeats = true;
  }
  if (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kBarPositionValid)
    info.barStartBeats = ctx->barPositionMusic;
  if (ctx->sampleRate > 0.0) {
    info.positionSeconds = (double) ctx->projectTimeSamples / ctx->sampleRate;
    info.hasSeconds = true;
  }
  if (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kTimeSigValid) {
    info.timeSigNumerator = ctx->timeSigNumerator;
    info.timeSigDenominator = ctx->timeSigDenominator;
  }
  // VST3 gives where the bar began but not which bar it is: counted from the
  // song's start in bars of the current signature. It was left at 0, so a
  // DSP counting bars saw the first bar for ever.
  if (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kBarPositionValid)
    info.barNumber = transportdetail::barAt(ctx->barPositionMusic, info.beatsPerBar());
  // The cycle's ends, which a DSP never saw.
  if (ctx->state & Steinberg_Vst_ProcessContext_StatesAndFlags_kCycleValid) {
    info.loopStartBeats = ctx->cycleStartMusic;
    info.loopEndBeats = ctx->cycleEndMusic;
    info.hasLoop = info.loopEndBeats > info.loopStartBeats;
  }
  transportdetail::keepFinite(info); // a number that is not finite is not sent
  return info;
}

/** Apply what the user did to the interface. Values were already sent to the
 *  host from the main thread (viewOnMessage for the page, makeVst3EditorHost
 *  for the native editor), so here they only have to land on the DSP; this
 *  must not call back into the host. */
inline void drainUiEvents(Plugin* plugin) {
  UiEventQueue::Event e;
  while (plugin->shared.uiEvents.pop(&e)) {
    switch (e.kind) {
      case UiEventQueue::Event::Kind::ParamSet:
        // Written on the main thread already, before it was queued. Written
        // again here it went over whatever the host had set since: a knob
        // turned while stopped, undone in the host, came back at the next
        // block.
        break;
      case UiEventQueue::Event::Kind::NoteOn: {
        const int vel = (int) e.value;
        plugin->shared.midi.addEvent(MidiMessage::noteOn(0, e.index, vel < 1 ? 1 : vel), 0);
        break;
      }
      case UiEventQueue::Event::Kind::NoteOff:
        plugin->shared.midi.addEvent(MidiMessage::noteOff(0, e.index), 0);
        break;
      case UiEventQueue::Event::Kind::Midi:
        plugin->shared.midi.addEvent(e.message(), 0);
        break;
      case UiEventQueue::Event::Kind::GestureBegin:
      case UiEventQueue::Event::Kind::GestureEnd:
        break; // gestures already went to the host on the main thread
    }
  }
}

/**
 * Translate the DSP's MIDI-out back into VST3 events. Format-agnostic (it reads
 * shared.midiOut, not the audio buffer), so BOTH the float and the double
 * process paths call it -- the 64-bit path used to skip it entirely, so an
 * arpeggiator went mute the moment a host switched to 64-bit processing.
 *
 * Note on/off map exactly; anything else (CC, bend) has no VST3 event
 * equivalent in this direction and travels as parameters in this format, so
 * passing it would invent a channel the host does not have.
 */
static void emitVst3MidiOut(Plugin* plugin, struct Steinberg_Vst_ProcessData* data,
                            Steinberg_int32 frames) {
  if (!kDesc.producesMidi || !data->outputEvents) return;
  const MidiBuffer& out = plugin->shared.midiOut;
  auto stamp = [&](Steinberg_Vst_Event& ev, int position) {
    ev.busIndex = 0;
    ev.sampleOffset = position < 0 ? 0 : position;
    if (ev.sampleOffset >= frames) ev.sampleOffset = frames - 1;
    ev.flags = Steinberg_Vst_Event_EventFlags_kIsLive;
  };
  // Short messages and SysEx MERGED by time: an event list is read in
  // order, and every SysEx used to be appended after every short message.
  const auto* e = out.begin();
  const auto* x = out.sysexBegin();
  while (e != out.end() || x != out.sysexEnd()) {
    Steinberg_Vst_Event ev{};
    if (x != out.sysexEnd() && (e == out.end() || x->samplePosition < e->samplePosition)) {
      stamp(ev, x->samplePosition);
      ev.type = Steinberg_Vst_Event_EventTypes_kDataEvent;
      ev.Steinberg_Vst_Event_data.type = Steinberg_Vst_DataEvent_DataTypes_kMidiSysEx;
      ev.Steinberg_Vst_Event_data.size = x->length;
      ev.Steinberg_Vst_Event_data.bytes = out.sysexData(*x);
      ++x;
      data->outputEvents->lpVtbl->addEvent(data->outputEvents, &ev);
      continue;
    }
    const MidiMessage& m = e->message;
    stamp(ev, e->samplePosition);
    ++e;
    const int kind = m.getRawStatus() & 0xF0;
    const Steinberg_int16 channel = (Steinberg_int16) (m.getChannel() - 1);
    if (m.isNoteOn()) {
      ev.type = Steinberg_Vst_Event_EventTypes_kNoteOnEvent;
      ev.Steinberg_Vst_Event_noteOn.channel = channel;
      ev.Steinberg_Vst_Event_noteOn.pitch = (Steinberg_int16) m.getNoteNumber();
      ev.Steinberg_Vst_Event_noteOn.velocity = m.getFloatVelocity();
      ev.Steinberg_Vst_Event_noteOn.noteId = -1;
    } else if (m.isNoteOff()) {
      ev.type = Steinberg_Vst_Event_EventTypes_kNoteOffEvent;
      ev.Steinberg_Vst_Event_noteOff.channel = channel;
      ev.Steinberg_Vst_Event_noteOff.pitch = (Steinberg_int16) m.getNoteNumber();
      ev.Steinberg_Vst_Event_noteOff.velocity = m.getFloatVelocity();
      ev.Steinberg_Vst_Event_noteOff.noteId = -1;
    } else if (kind == 0xA0) {
      ev.type = Steinberg_Vst_Event_EventTypes_kPolyPressureEvent;
      ev.Steinberg_Vst_Event_polyPressure.channel = channel;
      ev.Steinberg_Vst_Event_polyPressure.pitch = (Steinberg_int16) m.getRawData1();
      ev.Steinberg_Vst_Event_polyPressure.pressure = (float) m.getRawData2() / 127.0f;
      ev.Steinberg_Vst_Event_polyPressure.noteId = -1;
    } else if (kind == 0xB0 || kind == 0xC0 || kind == 0xD0 || kind == 0xE0) {
      // kLegacyMIDICCOutEvent: the type VST3 defines for exactly these.
      // Controllers by number, and the three that are not controllers by the
      // numbers ControllerNumbers reserves for them. These were dropped, on
      // the belief that they had no VST3 event equivalent.
      ev.type = Steinberg_Vst_Event_EventTypes_kLegacyMIDICCOutEvent;
      auto& cc = ev.Steinberg_Vst_Event_midiCCOut;
      cc.channel = (Steinberg_int8) channel;
      if (kind == 0xB0) {
        cc.controlNumber = (Steinberg_uint8) m.getRawData1();
        cc.value = (Steinberg_int8) m.getRawData2();
      } else if (kind == 0xC0) {
        cc.controlNumber = (Steinberg_uint8) Steinberg_Vst_ControllerNumbers_kCtrlProgramChange;
        cc.value = (Steinberg_int8) m.getRawData1();
      } else if (kind == 0xD0) {
        cc.controlNumber = (Steinberg_uint8) Steinberg_Vst_ControllerNumbers_kAfterTouch;
        cc.value = (Steinberg_int8) m.getRawData1();
      } else {
        cc.controlNumber = (Steinberg_uint8) Steinberg_Vst_ControllerNumbers_kPitchBend;
        cc.value = (Steinberg_int8) m.getRawData1();  // LSB
        cc.value2 = (Steinberg_int8) m.getRawData2(); // MSB
      }
    } else {
      continue; // system messages have no VST3 event
    }
    data->outputEvents->lpVtbl->addEvent(data->outputEvents, &ev);
  }
}

/** The readings this block ended on (see clapwrap::HasReadout), through the
 *  host although the controller is this same object and could be asked:
 *  outputParameterChanges is how a VST3 host learns that a read-only parameter
 *  moved at all. */
static void emitVst3Readouts(Plugin* plugin, struct Steinberg_Vst_ProcessData* data,
                             Steinberg_int32 frames) {
  Steinberg_Vst_IParameterChanges* const changes = data->outputParameterChanges;
  clapwrap::publishReadouts(&plugin->shared, [changes, frames](int index, float value) {
    if (!changes) return false; // offered again next block
    const auto id = (Steinberg_Vst_ParamID) index;
    Steinberg_int32 at = 0;
    Steinberg_Vst_IParamValueQueue* const queue = changes->lpVtbl->addParameterData(changes, &id, &at);
    return queue && queue->lpVtbl->addPoint(queue, frames - 1, toNormalised(kDesc.params[index], value),
                                            &at) == Steinberg_kResultOk;
  });
}

/** What every block owes at its end, in either precision: no output claims
 *  to be silent, and a state change the DSP reported marks the session dirty.
 *  One function because the 64-bit path returned before reaching the lines
 *  the float path ended with, and a 64-bit host's session was never marked. */
static inline void finishVst3Block(Plugin* plugin, Steinberg_Vst_ProcessData* data, uint32_t nAux) {
  // The DSP has had this block's events.
  clapwrap::discardEvents(&plugin->shared);
  if (data->outputs && data->numOutputs > 0) data->outputs[0].silenceFlags = 0;
  for (uint32_t b = 0; b < nAux; ++b) {
    const Steinberg_int32 busIndex = (Steinberg_int32) (1 + b);
    if (busIndex < data->numOutputs && data->outputs) data->outputs[busIndex].silenceFlags = 0;
  }
  // The DSP may have changed state the host has no other way to learn about.
  // Recorded, not announced: setDirty is a main-thread call and this is not,
  // and VST3 offers no way to ask to be called there. The parameter poll
  // delivers it, same as the latency.
  if (clapwrap::dspConsumeStateDirty(plugin->shared.dsp)) plugin->stateDirty = true;
}

/** A host's sample offset, clamped into a block of `frames`: at or past the
 *  end a note-off was never reached and the note hung (see
 *  clapwrap::eventTime). */
static inline int offsetInBlock(Steinberg_int32 offset, Steinberg_int32 frames) {
  if (frames <= 0 || offset < 0) return 0;
  return offset < frames ? (int) offset : (int) frames - 1;
}

/** One block of at most maxFrames: the whole of process() for a host that
 *  keeps to setupProcessing, and one piece of it otherwise (see
 *  processorProcess). */
static Steinberg_tresult processVst3Block(Plugin* plugin, Steinberg_Vst_ProcessData* data) {
  const Steinberg_int32 frames = data->numSamples;
  // The load meter's clock, from the top as in CLAP: parameter and event
  // handling is part of what the block costs.
  const auto blockStart = std::chrono::steady_clock::now();
  const uint64_t blockMs =
      (uint64_t) std::chrono::duration_cast<std::chrono::milliseconds>(blockStart.time_since_epoch()).count();
  plugin->settleHeld(false);

  // The MIDI and expression below are ADDED to what is already waiting, and
  // cleared once a DSP has had them (finishVst3Block). They were cleared
  // here, and a zero-sample call -- a host flushing parameters with the
  // transport stopped -- decodes notes and controllers and returns: the next
  // call threw them away unplayed, and a note-off among them left the note
  // sounding. Nothing may be cleared between the parameter loop and the note
  // events either, since some of the MIDI arrives as parameters;
  // MidiBuffer::addEvent inserts by sample offset, so it all lands in order.

  // Parameter automation. VST3 delivers a queue per parameter with points at
  // sample offsets; we take the LAST point of each, which is block-granular:
  // what the smoothers in the toolkit exist to make inaudible. The MIDI
  // controllers VST3 sends as parameters are the exception: each point is a
  // message, and every one is passed on.
  if (data->inputParameterChanges) {
    auto* changes = data->inputParameterChanges;
    const Steinberg_int32 count = changes->lpVtbl->getParameterCount(changes);
    // A program first, whatever its place in the list: it sets every
    // parameter, and a knob the host sent in the same block -- automation
    // at the top of a song, a control turned as a preset loads -- was said
    // in so many words. Listed before it, the knob was overwritten, and a
    // flat automation lane sends nothing again to put it back.
    if (hasPrograms()) {
      for (Steinberg_int32 i = 0; i < count; ++i) {
        auto* queue = changes->lpVtbl->getParameterData(changes, i);
        if (!queue || queue->lpVtbl->getParameterId(queue) != kProgramParamId) continue;
        const Steinberg_int32 points = queue->lpVtbl->getPointCount(queue);
        Steinberg_int32 offset = 0;
        Steinberg_Vst_ParamValue value = 0.0;
        if (points <= 0 || queue->lpVtbl->getPoint(queue, points - 1, &offset, &value) != Steinberg_kResultOk)
          continue;
        if (value != value) continue; // not a position: whatever it was stays
        const int index = programIndexFromNormalised(value);
        plugin->setCurrentProgram((Steinberg_int32) index);
        float presetValues[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
        // Bounded by the array, not only by the descriptor: see
        // clapwrap::factoryPresetValues.
        if (clapwrap::factoryPresetValues(kDesc, index, presetValues, SONORE_NUM_PARAMS)) {
          for (int p = 0; p < kDesc.numParams; ++p) plugin->shared.params[p] = presetValues[p];
          plugin->shared.presets.noteStateLoaded();
        }
        plugin->programPlayed(index);
        plugin->paramsLoaded();
      }
    }
    for (Steinberg_int32 i = 0; i < count; ++i) {
      auto* queue = changes->lpVtbl->getParameterData(changes, i);
      if (!queue) continue;
      const Steinberg_Vst_ParamID id = queue->lpVtbl->getParameterId(queue);
      if (hasPrograms() && id == kProgramParamId) continue; // above
      const Steinberg_int32 points = queue->lpVtbl->getPointCount(queue);
      if (points <= 0) continue;
      int channel = 0, cc = 0;
      if (midiParamSlot(id, &channel, &cc)) {
        // Back into the MIDI the DSP expects -- EVERY point, each at its own
        // offset, because a host puts one point in the queue per message it
        // received. A controller is not a value that settles: a sustain pedal
        // lifted and pressed again within one block (a pedal change, how a
        // piano part lets go of what it held) was handed over as its last
        // point alone, so the DSP saw the pedal go down while already down,
        // never up, and every note it held rang on. CLAP, LV2 and AU hand
        // over each message. One point per block was chosen when the buffer
        // held 64 events; it holds 1024, and a full one gives a controller's
        // slot to a note-off (MidiBuffer::addEvent).
        for (Steinberg_int32 p = 0; p < points; ++p) {
          Steinberg_int32 offset = 0;
          Steinberg_Vst_ParamValue value = 0.0;
          if (queue->lpVtbl->getPoint(queue, p, &offset, &value) != Steinberg_kResultOk) continue;
          if (value != value) continue; // not a position, and clamping keeps it
          const double v = value < 0.0 ? 0.0 : (value > 1.0 ? 1.0 : value);
          plugin->midiCc.v[channel][cc].store((float) v, std::memory_order_relaxed);
          const int at = offsetInBlock(offset, frames);
          if (cc == kMidiProgramSlot)
            plugin->shared.midi.addEvent(MidiMessage(0xC0 | channel, (int) (v * 127.0 + 0.5), 0), at);
          else if (cc == Steinberg_Vst_ControllerNumbers_kPitchBend)
            plugin->shared.midi.addEvent(MidiMessage::pitchBend(channel, (int) (v * 16383.0 + 0.5)), at);
          else if (cc == Steinberg_Vst_ControllerNumbers_kAfterTouch)
            plugin->shared.midi.addEvent(MidiMessage::channelPressure(channel, (int) (v * 127.0 + 0.5)), at);
          else
            plugin->shared.midi.addEvent(MidiMessage::controlChange(channel, cc, (int) (v * 127.0 + 0.5)), at);
        }
        continue;
      }
      Steinberg_int32 offset = 0;
      Steinberg_Vst_ParamValue value = 0.0;
      if (queue->lpVtbl->getPoint(queue, points - 1, &offset, &value) != Steinberg_kResultOk)
        continue;
      if (value != value) continue; // not a position: whatever it was stays
      if (id == kBypassParamId) {
        if (hasBypassParam()) {
          plugin->shared.bypass.engaged = value >= 0.5;
          plugin->controllerBypass.pointPlayed(value >= 0.5 ? 1.0f : 0.0f, blockMs);
        }
      } else if (id < (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS) {
        if (plugin->dropped[id] != plugin->blockNumber) {
          plugin->shared.params[id] = (float) toPlain(kDesc.params[id], value);
          plugin->pointPlayed(id, blockMs);
        }
      } // anything else is not ours
    }
  }

  // Notes. VST3 gives them their own event list, already sample-ordered.
  if (data->inputEvents) {
    auto* events = data->inputEvents;
    const Steinberg_int32 count = events->lpVtbl->getEventCount(events);
    for (Steinberg_int32 i = 0; i < count; ++i) {
      Steinberg_Vst_Event e{};
      if (events->lpVtbl->getEvent(events, i, &e) != Steinberg_kResultOk) continue;
      const int offset = offsetInBlock(e.sampleOffset, frames);
      if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOnEvent &&
          (e.Steinberg_Vst_Event_noteOn.pitch < 0 || e.Steinberg_Vst_Event_noteOn.pitch > 127 ||
           e.Steinberg_Vst_Event_noteOn.channel > 15)) {
        // A key no keyboard has, or a channel no port has. MIDI keeps seven
        // and four bits of them, so key 300 played key 44, -1 key 127 and
        // channel 40 channel 8: another note, which the note-off meant for
        // this one would then never end.
        continue;
      } else if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOnEvent) {
        const auto& on = e.Steinberg_Vst_Event_noteOn;
        const int vel = MidiMessage::velocityFrom(on.velocity, 1);
        plugin->shared.midi.addEvent(
            MidiMessage::noteOn(on.channel < 0 ? 0 : on.channel, on.pitch, vel), offset);
        plugin->noteIds.add(on.noteId, on.pitch, on.channel);
        // And beside the note-on for the DSP, which pairs them up
        // (ProcessContext::noteIds): a voice found by the host's id.
        plugin->shared.noteIdsIn.add(offset, on.pitch, on.channel < 0 ? 0 : on.channel, on.noteId);
        if (on.noteId < 0) plugin->shared.expression.noteStarted(on.pitch, on.channel < 0 ? 0 : on.channel);
        // The note's own TUNING, in cents: how a microtonal host, or Cubase's
        // per-note expression, says "this C, a quarter tone sharp" in one
        // event. It was dropped, and every such note played at its twelve-
        // tone pitch. A DSP that plays per-note expression gets it as a
        // tuning expression at the note's own frame, which DSPs apply after
        // the note-on at that frame (the synth example does). Plain MIDI has
        // no way to say it.
        if (kDesc.supportsMpe && on.tuning != 0.0f && std::isfinite(on.tuning)) {
          NoteExpressionBuffer::Entry entry;
          entry.noteId = on.noteId;
          entry.key = (int16_t) on.pitch;
          entry.channel = (int16_t) (on.channel < 0 ? 0 : (on.channel > 15 ? 15 : on.channel));
          entry.samplePosition = offset;
          entry.expression = kExprTuning;
          entry.value = on.tuning / 100.0f;
          plugin->shared.expression.addEvent(entry);
        }
      } else if (e.type == Steinberg_Vst_Event_EventTypes_kDataEvent &&
                 e.Steinberg_Vst_Event_data.type ==
                     Steinberg_Vst_DataEvent_DataTypes_kMidiSysEx) {
        // VST3 has no SysEx EVENT; it has a generic data event whose type
        // says what the bytes are. The pointer belongs to the host and is
        // valid only for this call, so addSysex copies.
        const auto& d = e.Steinberg_Vst_Event_data;
        if (d.bytes && d.size >= 2)
          plugin->shared.midi.addSysex(d.bytes, (size_t) d.size, offset);
      } else if (e.type == Steinberg_Vst_Event_EventTypes_kNoteOffEvent) {
        const auto& off = e.Steinberg_Vst_Event_noteOff;
        // The note the host means, which a note-off can say by its id alone:
        // a pitch of -1 was sent as key 127, and the note it ended rang on.
        // A channel past 15 is no channel either: masked to four bits, a
        // note-off on channel 40 ended the note held on channel 8.
        Steinberg_int16 key = off.pitch, channel = off.channel;
        if (key < 0 || key > 127 || channel > 15) {
          Steinberg_int16 k = 0, ch = 0;
          if (plugin->noteIds.find(off.noteId, &k, &ch, /*down=*/true)) {
            key = k;
            channel = ch;
          }
        }
        if (key >= 0 && key <= 127 && channel <= 15)
          plugin->shared.midi.addEvent(
              MidiMessage::noteOff(channel < 0 ? 0 : channel, key, MidiMessage::velocityFrom(off.velocity)),
              offset);
        plugin->noteIds.release(off.noteId);
      } else if (e.type == Steinberg_Vst_Event_EventTypes_kPolyPressureEvent) {
        // Per-note pressure is a TYPED event in VST3, not raw MIDI. There was
        // no case for it -- the comment in the expression switch below said
        // it would arrive as MIDI and be decoded there, and it never did -- so
        // every MPE controller's pressure was dropped on the floor.
        //
        // Both forms, as the CLAP wrapper gives a pressure expression: poly
        // aftertouch for a DSP that reads MIDI, and a pressure expression for
        // one that plays per-note expression -- by the event's own note id,
        // key and channel. The other formats bring poly aftertouch as MIDI,
        // and MpeDecoder makes the expression; here it is told not to. No
        // aftertouch for a note in its release whose key is another's by now:
        // that one would be given it.
        const auto& pp = e.Steinberg_Vst_Event_polyPressure;
        const int ch = pp.channel < 0 ? 0 : (pp.channel > 15 ? 15 : pp.channel);
        // NaN is 0, as the CLAP wrapper has it: it was cast to an int.
        const float pressure = pp.pressure > 0.0f ? (pp.pressure < 1.0f ? pp.pressure : 1.0f) : 0.0f;
        const bool asMidi = !plugin->noteIds.keyIsAnothers(pp.noteId);
        if (asMidi)
          plugin->shared.midi.addEvent(
              MidiMessage::polyPressure(ch, pp.pitch, (int) (pressure * 127.0f + 0.5f)), offset);
        if (kDesc.supportsMpe) {
          if (asMidi) plugin->shared.mpe.hostPressed(ch, pp.pitch);
          NoteExpressionBuffer::Entry entry;
          entry.noteId = pp.noteId;
          entry.key = (int16_t) pp.pitch;
          entry.channel = (int16_t) ch;
          entry.samplePosition = offset;
          entry.expression = kExprPressure;
          entry.value = std::isnan(pp.pressure) ? pp.pressure : pressure; // which addEvent() drops, as CLAP's
          plugin->shared.expression.addEvent(entry);
        }
      } else if (kDesc.supportsMpe &&
                 e.type == Steinberg_Vst_Event_EventTypes_kNoteExpressionValueEvent) {
        // VST3's own per-note expression. Its ids and RANGES differ from
        // ours: tuning arrives as a normalised 0..1 around centre with a
        // ±120 semitone span, so it is converted rather than passed through.
        const auto& ne = e.Steinberg_Vst_Event_noteExpressionValue;
        NoteExpressionBuffer::Entry entry;
        entry.noteId = ne.noteId;
        entry.samplePosition = offset;
        // The key and channel this id refers to. Without them the DSP has
        // nothing to match against and the expression is silently discarded,
        // which is exactly what happened before this lookup existed.
        Steinberg_int16 exprKey = 0, exprChannel = 0;
        if (plugin->noteIds.find(ne.noteId, &exprKey, &exprChannel)) {
          entry.key = (int16_t) exprKey;
          entry.channel = (int16_t) exprChannel;
        } else {
          // An id we never saw a note-on for. Dropped rather than aimed at
          // whatever key 0 happens to be playing.
          continue;
        }
        switch (ne.typeId) {
          case Steinberg_Vst_NoteExpressionTypeIDs_kVolumeTypeID:
            entry.expression = kExprVolume;
            // TIMES FOUR, and this was missing.
            //
            // NoteExpression in audio.h documents kExprVolume as a linear gain
            // 0..4 with 1 at unity, which is CLAP's scale: the SDK's
            // expression enum matches CLAP's ids and ranges exactly, so every
            // other format has to convert INTO it. VST3's normalised volume
            // runs 0 = silence, 0.25 = 0 dB, 0.5 = +6 dB, 1 = +12 dB, which is
            // that same gain divided by four. Passing it through raw handed
            // the DSP 0.25 where the host meant unity: every note 12 dB down.
            //
            // It went unnoticed because nothing could send it. Without
            // INoteExpressionController, added below, a VST3 host has no way
            // to know this plugin accepts note expression at all.
            entry.value = (float) (ne.value * 4.0);
            break;
          case Steinberg_Vst_NoteExpressionTypeIDs_kPanTypeID:
            entry.expression = kExprPan;
            entry.value = (float) ne.value;
            break;
          case Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID:
            entry.expression = kExprTuning;
            entry.value = (float) ((ne.value - 0.5) * 240.0);
            break;
          case Steinberg_Vst_NoteExpressionTypeIDs_kVibratoTypeID:
            entry.expression = kExprVibrato;
            entry.value = (float) ne.value;
            break;
          case Steinberg_Vst_NoteExpressionTypeIDs_kExpressionTypeID:
            entry.expression = kExprExpression;
            entry.value = (float) ne.value;
            break;
          case Steinberg_Vst_NoteExpressionTypeIDs_kBrightnessTypeID:
            entry.expression = kExprBrightness;
            entry.value = (float) ne.value;
            break;
          case kPressureExpressionId: // ours; see its declaration
            entry.expression = kExprPressure;
            entry.value = (float) ne.value;
            break;
          default:
            // An id we do not model is dropped rather than guessed at.
            continue;
        }
        plugin->shared.expression.addEvent(entry);
      }
    }
  }

  // No block to play them in: they wait, at offset 0, for the next one.
  if (frames <= 0) return Steinberg_kResultOk;

  if (data->numOutputs < 1 || !data->outputs) {
    clapwrap::discardEvents(&plugin->shared);
    return Steinberg_kResultOk;
  }

  // After the early returns: the editor's notes play in the block they are
  // drained into, and its values lose nothing by waiting -- the main thread
  // already wrote them.
  drainUiEvents(plugin);

  // The block's parameters, once, and then the MPE decode against them --
  // after the editor's keys, so the decoder knows a note played there.
  clapwrap::snapshotParams(&plugin->shared);
  clapwrap::decodeMpe(&plugin->shared, plugin->shared.midi, plugin->shared.paramsBlock);

  auto& out = data->outputs[0];

  // Every bus as the DSP gets it: clapwrap::processdetail, as in CLAP.
  const auto* const mainIn = !kDesc.isInstrument && data->numInputs > 0 && data->inputs ? &data->inputs[0] : nullptr;
  const auto* const scIn = data->numInputs > 1 && data->inputs ? &data->inputs[1] : nullptr;
  const auto channelsOf = [](const Steinberg_Vst_AudioBusBuffers* bus) {
    return bus && bus->numChannels > 0 ? (uint32_t) bus->numChannels : 0u;
  };

  // ── 64-bit path ───────────────────────────────────────────────────────────
  if constexpr (clapwrap::supportsDouble()) {
    if (data->symbolicSampleSize == Steinberg_Vst_SymbolicSampleSizes_kSample64) {
      double* chans64[clapwrap::kMaxAudioChannels];
      const uint32_t nch64 = clapwrap::processdetail::mainOutputRows(
          out.Steinberg_Vst_AudioBusBuffers_channelBuffers64, channelsOf(&out), plugin->shared.mainChannels,
          (uint32_t) frames, plugin->shared.spareOut64, chans64);
      if (nch64 == 0) {
        clapwrap::discardEvents(&plugin->shared);
        return Steinberg_kResultOk;
      }
      clapwrap::processdetail::mainInputRows(
          mainIn ? mainIn->Steinberg_Vst_AudioBusBuffers_channelBuffers64 : nullptr, channelsOf(mainIn), chans64,
          nch64, (uint32_t) frames);

      clapwrap::sendTransport(plugin->shared.dsp, readTransport(data->processContext));

      // Sidechain, aux outputs and MIDI-out -- the same wiring the float path
      // has, which the 64-bit path used to skip: a ducker's key input was
      // silently ignored, a splitter's aux buses were never written (and never
      // cleared, so the host played stale memory), and an arpeggiator went mute
      // the moment a host used 64-bit processing.
      double* scChans64[2];
      AudioBlock<double> scBlock64 = clapwrap::processdetail::sidechainBlock(
          scIn ? scIn->Steinberg_Vst_AudioBusBuffers_channelBuffers64 : nullptr, channelsOf(scIn),
          plugin->shared.scSilence64, scChans64, (uint32_t) frames);

      // Held in the instance (clapwrap::processdetail::AuxScratch).
      AudioBlock<double>* const auxBlocks64 = plugin->shared.aux64.blocks;
      const uint32_t nAux64 = clapwrap::numAuxOutputs();
      for (uint32_t b = 0; b < nAux64; ++b) {
        const auto* const ab = (Steinberg_int32) (1 + b) < data->numOutputs ? &data->outputs[1 + b] : nullptr;
        auxBlocks64[b] = clapwrap::processdetail::auxOutputBlock(
            ab ? ab->Steinberg_Vst_AudioBusBuffers_channelBuffers64 : nullptr, channelsOf(ab), clapwrap::auxBusChannels(b),
            plugin->shared.aux64.row(b), (uint32_t) frames);
      }

      uint8_t roles64[clapwrap::kMaxAudioChannels];
      const uint32_t numRoles64 = rolesFromMask(plugin->shared.mainChannelMask, roles64,
                                                clapwrap::kMaxAudioChannels);
      AudioBlock<double> block64(chans64, nch64, (size_t) frames);
      plugin->shared.midiOut.clear();
      ProcessContextT<double> ctx64{block64,
                                    auxBlocks64,
                                    nAux64,
                                    scBlock64,
                                    plugin->shared.midi,
                                    plugin->shared.midiOut,
                                    numRoles64 ? roles64 : nullptr,
                                    &plugin->shared.expression,
                                    &plugin->shared.outputPortActive.flags[1],
                                    plugin->shared.inputPortActive[1],
                                    plugin->shared.offline,
                                    &plugin->shared.noteIdsIn,
                                    nullptr, // no event for a note's end
                                    nullptr}; // nor for modulating one
      if (clapwrap::HasLatency<SonoreDsp>::value)
        plugin->shared.bypass.follow(clapwrap::dspLatency(plugin->shared.dsp));
      clapwrap::bypassCapture(plugin->shared.bypass, chans64, nch64, (uint32_t) frames);
      plugin->shared.spectrumIn.push(chans64, nch64, (uint32_t) frames);
      trackNotes(plugin->shared.notes, ctx64.midi);
      if (clapwrap::canRunDsp(&plugin->shared, ctx64))
        clapwrap::runDspCtx64(plugin->shared.dsp, ctx64, plugin->shared.paramsBlock,
                              clapwrap::demoClockOf(plugin->shared));
      emitVst3Readouts(plugin, data, frames);
      emitVst3MidiOut(plugin, data, frames);
      clapwrap::bypassApply(plugin->shared.bypass, chans64, nch64, (uint32_t) frames);
      // Before the meters, as in CLAP. The report comes from the parameter
      // poll: VST3 has no way to ask for the main thread.
      clapwrap::guardOutputs(&plugin->shared, chans64, nch64, auxBlocks64, nAux64,
                             (uint32_t) frames);
      plugin->shared.spectrumOut.push(chans64, nch64, (uint32_t) frames);

      // measureBlock, as every other path: this was a copy of its 64-bit loop.
      plugin->shared.meter.push(measureBlock(chans64[0], (size_t) frames));
      // The scope and the load meter, as on the float path below.
      plugin->shared.scope.push(chans64, 1, (uint32_t) frames);
      plugin->shared.load.record(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - blockStart).count(),
          (uint32_t) frames);
      finishVst3Block(plugin, data, nAux64);
      return Steinberg_kResultOk;
    }
  }

  float* chans[clapwrap::kMaxAudioChannels];
  const uint32_t nch = clapwrap::processdetail::mainOutputRows(
      out.Steinberg_Vst_AudioBusBuffers_channelBuffers32, channelsOf(&out), plugin->shared.mainChannels, (uint32_t) frames,
      plugin->shared.spareOut, chans);
  if (nch == 0) {
    clapwrap::discardEvents(&plugin->shared);
    return Steinberg_kResultOk;
  }
  clapwrap::processdetail::mainInputRows(
      mainIn ? mainIn->Steinberg_Vst_AudioBusBuffers_channelBuffers32 : nullptr, channelsOf(mainIn), chans, nch,
      (uint32_t) frames);

  clapwrap::sendTransport(plugin->shared.dsp, readTransport(data->processContext));

  float* scChans[2];
  AudioBlock<float> scBlock = clapwrap::processdetail::sidechainBlock(
      scIn ? scIn->Steinberg_Vst_AudioBusBuffers_channelBuffers32 : nullptr, channelsOf(scIn), plugin->shared.scSilence,
      scChans, (uint32_t) frames);

  // Aux output buses; a bus the host left unconnected arrives zero-width.
  // Held in the instance (clapwrap::processdetail::AuxScratch).
  AudioBlock<float>* const auxBlocks = plugin->shared.aux32.blocks;
  const uint32_t nAux = clapwrap::numAuxOutputs();
  for (uint32_t b = 0; b < nAux; ++b) {
    const auto* const ab = (Steinberg_int32) (1 + b) < data->numOutputs ? &data->outputs[1 + b] : nullptr;
    auxBlocks[b] = clapwrap::processdetail::auxOutputBlock(
        ab ? ab->Steinberg_Vst_AudioBusBuffers_channelBuffers32 : nullptr, channelsOf(ab), clapwrap::auxBusChannels(b),
        plugin->shared.aux32.row(b), (uint32_t) frames);
  }

  if (clapwrap::HasLatency<SonoreDsp>::value)
    plugin->shared.bypass.follow(clapwrap::dspLatency(plugin->shared.dsp));
  clapwrap::bypassCapture(plugin->shared.bypass, chans, nch, (uint32_t) frames);
  plugin->shared.spectrumIn.push(chans, nch, (uint32_t) frames);
  AudioBlock<float> block(chans, nch, (size_t) frames);
  plugin->shared.midiOut.clear();
  uint8_t roles[clapwrap::kMaxAudioChannels];
  const uint32_t numRoles =
      rolesFromMask(plugin->shared.mainChannelMask, roles, clapwrap::kMaxAudioChannels);
  ProcessContext ctx{block,
                     auxBlocks,
                     nAux,
                     scBlock,
                     plugin->shared.midi,
                     plugin->shared.midiOut,
                     numRoles ? roles : nullptr,
                     &plugin->shared.expression,
                     &plugin->shared.outputPortActive.flags[1],
                     plugin->shared.inputPortActive[1],
                     plugin->shared.offline,
                     &plugin->shared.noteIdsIn,
                     nullptr, // no event for a note's end
                     nullptr}; // nor for modulating one
  trackNotes(plugin->shared.notes, ctx.midi);
  if (clapwrap::canRunDsp(&plugin->shared, ctx))
    clapwrap::runDspCtx(plugin->shared.dsp, ctx, plugin->shared.paramsBlock, clapwrap::demoClockOf(plugin->shared));

  emitVst3Readouts(plugin, data, frames);
  emitVst3MidiOut(plugin, data, frames);
  clapwrap::bypassApply(plugin->shared.bypass, chans, nch, (uint32_t) frames);
  // NaN or infinity on any port leaves as silence (output_guard.h). A block
  // past the promised maximum comes through here piece by piece, so it is
  // guarded too.
  clapwrap::guardOutputs(&plugin->shared, chans, nch, auxBlocks, nAux, (uint32_t) frames);
  plugin->shared.spectrumOut.push(chans, nch, (uint32_t) frames);

  // Meters for the editor: two atomic stores, the same as every other format.
  {
    // Vectorised, peak and energy in one pass (measureBlock), and the meters
    // run on every block whether or not an editor is open.
    plugin->shared.meter.push(measureBlock(chans[0], (size_t) frames));
    // The scope and the load meter the editor shows. CLAP fed both and this
    // fed neither, so a VST3 editor's scope never moved and its CPU read 0.
    plugin->shared.scope.push(chans, 1, (uint32_t) frames);
    plugin->shared.load.record(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - blockStart).count(),
        (uint32_t) frames);
  }

  finishVst3Block(plugin, data, nAux);
  return Steinberg_kResultOk;
}

// ── A block longer than setupProcessing allowed ─────────────────────────────
//
// maxSamplesPerBlock is the host's promise, and the DSP was prepared to it,
// as were the sidechain's silence and the bypass ring. A host that broke it
// had the wrapper and the DSP write past the end of each. Such a block is run
// as several that keep it, as in CLAP: each with the events and parameter
// points that fall in it at offsets within it, the host's buffers from where
// it starts, and the transport moved on to there.

/** An event list seen from one piece of a block: the host's events that fall
 *  in it, at offsets within it -- and, as the output list, what the DSP sends
 *  back, moved from the piece's time to the host's. */
struct SliceEventList {
  Steinberg_Vst_IEventListVtbl* lpVtbl = nullptr;
  Steinberg_Vst_IEventList* host = nullptr;
  Steinberg_int32 first = 0, count = 0, offset = 0;
  Plugin* sender = nullptr; // of the output list
};

static Steinberg_tresult SMTG_STDMETHODCALLTYPE sliceNoInterface(void*, const Steinberg_TUID,
                                                                 void** obj) {
  if (obj) *obj = nullptr;
  return Steinberg_kNoInterface;
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE sliceRef(void*) { return 1; }

static Steinberg_int32 SMTG_STDMETHODCALLTYPE sliceEventCount(void* self) {
  return static_cast<SliceEventList*>(self)->count;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE sliceEventGet(void* self, Steinberg_int32 index,
                                                              Steinberg_Vst_Event* e) {
  auto* s = static_cast<SliceEventList*>(self);
  if (index < 0 || index >= s->count || !e) return Steinberg_kInvalidArgument;
  const Steinberg_tresult result = s->host->lpVtbl->getEvent(s->host, s->first + index, e);
  if (result == Steinberg_kResultOk)
    e->sampleOffset = e->sampleOffset > s->offset ? e->sampleOffset - s->offset : 0;
  return result;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE sliceEventAdd(void* self, Steinberg_Vst_Event* e) {
  auto* s = static_cast<SliceEventList*>(self);
  if (!e) return Steinberg_kInvalidArgument;
  Steinberg_Vst_Event moved = *e;
  moved.sampleOffset += s->offset;
  // A data event is a pointer to its bytes, which a host may follow after
  // process() has returned. The DSP's own buffer is by then the last piece's:
  // each earlier message read as that one.
  if (moved.type == Steinberg_Vst_Event_EventTypes_kDataEvent && s->sender) {
    auto& d = moved.Steinberg_Vst_Event_data;
    Plugin& p = *s->sender;
    if (!d.bytes || d.size > p.sysexOut.size() - p.sysexOutUsed) return Steinberg_kResultFalse;
    std::memcpy(p.sysexOut.data() + p.sysexOutUsed, d.bytes, d.size);
    d.bytes = p.sysexOut.data() + p.sysexOutUsed;
    p.sysexOutUsed += d.size;
  }
  return s->host->lpVtbl->addEvent(s->host, &moved);
}
inline Steinberg_Vst_IEventListVtbl& sliceEventListVtbl() {
  static Steinberg_Vst_IEventListVtbl v = {sliceNoInterface, sliceRef,      sliceRef,
                                           sliceEventCount,  sliceEventGet, sliceEventAdd};
  return v;
}

/**
 * One parameter's automation over a block, which VST3 draws: its points are
 * joined by straight lines, the first of them to the value the parameter had
 * as the block began. A host sends a fade as its two ends, and a plugin that
 * went by the points alone moved once a block, at any granularity.
 *
 * With one exception, for a host that sends a step the same way: REAPER's, a
 * square one at frame 80, is the old value at 0 and the new one at 80. A line
 * to there would begin the step up to a block early. A parameter that stood
 * still until this block and arrives before the end of it is taken for that.
 */
struct AutomationCurve {
  Steinberg_Vst_IParamValueQueue* queue = nullptr;
  Steinberg_int32 points = 0;
  double from = 0.0;
  bool steps = false; // to its first point past frame 0, rather than a line

  AutomationCurve(Steinberg_Vst_IParamValueQueue* q, double start, bool moving, Steinberg_int32 frames)
      : queue(q), points(q->lpVtbl->getPointCount(q)), from(start) {
    Steinberg_int32 at = 0;
    double value = 0.0;
    for (Steinberg_int32 i = 0; i < points; ++i) {
      if (!point(i, at, value)) continue;
      if (at <= 0) continue;
      steps = !moving && at < frames - 1;
      break;
    }
  }
  bool point(Steinberg_int32 i, Steinberg_int32& at, double& value) const {
    return queue->lpVtbl->getPoint(queue, i, &at, &value) == Steinberg_kResultOk && value == value;
  }
  /** The value at frame `frame`. */
  double at(Steinberg_int32 frame) const {
    Steinberg_int32 x0 = 0, x = 0;
    double y0 = from, y = 0.0;
    for (Steinberg_int32 i = 0; i < points; ++i) {
      if (!point(i, x, y)) continue;
      if (x > frame) {
        if ((steps && x0 <= 0) || x <= x0) return y0;
        return y0 + (y - y0) * (double) (frame - x0) / (double) (x - x0);
      }
      x0 = x;
      y0 = y;
    }
    return y0;
  }
  /** The first frame from `start` on at which it is not what it was the frame
   *  before; `end` when there is none before that. */
  Steinberg_int32 nextMove(Steinberg_int32 start, Steinberg_int32 end) const {
    Steinberg_int32 x0 = 0, x = 0;
    double y0 = from, y = 0.0;
    for (Steinberg_int32 i = 0; i < points && x0 < end; ++i) {
      if (!point(i, x, y)) continue;
      if (y != y0 && x >= start) {
        Steinberg_int32 move = (steps && x0 <= 0) || x <= x0 ? x : x0 + 1;
        if (move < start) move = start;
        return move < end ? move : end;
      }
      x0 = x;
      y0 = y;
    }
    return end;
  }
  /** Whether it is still on its way as a block of `frames` ends. */
  bool movingAt(Steinberg_int32 frames) const {
    return frames > 1 && nextMove(frames - 1, frames) < frames;
  }
};

/** The curve of a parameter of ours in the block being played. */
inline AutomationCurve curveOf(const Plugin& plugin, Steinberg_Vst_IParamValueQueue* queue,
                               Steinberg_Vst_ParamID id, Steinberg_int32 frames) {
  return AutomationCurve(queue, plugin.curveFrom[id], plugin.curveMoving[id] + 1 == plugin.curveBlock, frames);
}

/** One parameter's points as one piece of the block sees them: `count` of
 *  the host's, from its point `first` on; or, of a parameter whose curve is
 *  followed, `value` alone. */
struct SliceParamQueue {
  Steinberg_Vst_IParamValueQueueVtbl* lpVtbl = nullptr;
  Steinberg_Vst_IParamValueQueue* host = nullptr;
  Steinberg_int32 first = 0, count = 0, offset = 0;
  bool curve = false;
  double value = 0.0;
};

static Steinberg_Vst_ParamID SMTG_STDMETHODCALLTYPE sliceQueueId(void* self) {
  auto* q = static_cast<SliceParamQueue*>(self);
  return q->host->lpVtbl->getParameterId(q->host);
}
static Steinberg_int32 SMTG_STDMETHODCALLTYPE sliceQueueCount(void* self) {
  return static_cast<SliceParamQueue*>(self)->count;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE sliceQueueGet(void* self, Steinberg_int32 index,
                                                              Steinberg_int32* sampleOffset,
                                                              Steinberg_Vst_ParamValue* value) {
  auto* q = static_cast<SliceParamQueue*>(self);
  if (index < 0 || index >= q->count) return Steinberg_kInvalidArgument;
  if (q->curve) {
    if (sampleOffset) *sampleOffset = 0;
    if (value) *value = q->value;
    return Steinberg_kResultOk;
  }
  const Steinberg_tresult result = q->host->lpVtbl->getPoint(q->host, q->first + index, sampleOffset, value);
  if (result == Steinberg_kResultOk && sampleOffset)
    *sampleOffset = *sampleOffset > q->offset ? *sampleOffset - q->offset : 0;
  return result;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE sliceQueueAdd(void*, Steinberg_int32,
                                                              Steinberg_Vst_ParamValue,
                                                              Steinberg_int32*) {
  return Steinberg_kResultFalse;
}
inline Steinberg_Vst_IParamValueQueueVtbl& sliceParamQueueVtbl() {
  static Steinberg_Vst_IParamValueQueueVtbl v = {sliceNoInterface, sliceRef,        sliceRef,
                                                 sliceQueueId,     sliceQueueCount, sliceQueueGet,
                                                 sliceQueueAdd};
  return v;
}

/** The host's parameter changes as one piece of the block sees them: each
 *  queue's points that fall in the piece, so the last of them -- the one
 *  process() applies -- is the value at that point of the block, and a queue
 *  with none there shows none (an earlier piece applied its value). Only
 *  those: a MIDI controller's every point is a message, and a point an
 *  earlier piece already played, shown again at a later piece's frame 0, was
 *  a second message. One queue object serves every index: process() reads
 *  each queue through before it asks for the next. */
struct SliceParamChanges {
  Steinberg_Vst_IParameterChangesVtbl* lpVtbl = nullptr;
  Steinberg_Vst_IParameterChanges* host = nullptr;
  Steinberg_int32 start = 0, end = 0;
  bool last = false;
  SliceParamQueue queue;
  const Plugin* curves = nullptr; // whose automation is followed, if it asks for that
  Steinberg_int32 frames = 0;     // in the host's block
};

static Steinberg_int32 SMTG_STDMETHODCALLTYPE sliceChangesCount(void* self) {
  auto* s = static_cast<SliceParamChanges*>(self);
  return s->host->lpVtbl->getParameterCount(s->host);
}
static Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE sliceChangesGet(void* self,
                                                                             Steinberg_int32 index) {
  auto* s = static_cast<SliceParamChanges*>(self);
  Steinberg_Vst_IParamValueQueue* q = s->host->lpVtbl->getParameterData(s->host, index);
  if (!q) return nullptr;
  const Steinberg_int32 points = q->lpVtbl->getPointCount(q);
  Steinberg_int32 first = 0, n = 0;
  for (Steinberg_int32 i = 0; i < points; ++i) {
    Steinberg_int32 at = 0;
    Steinberg_Vst_ParamValue value = 0.0;
    if (q->lpVtbl->getPoint(q, i, &at, &value) != Steinberg_kResultOk) break;
    if (!s->last && at >= s->end) break;
    if (at < s->start) first = i + 1; // an earlier piece's
    n = i + 1;
  }
  s->queue.host = q;
  s->queue.first = first;
  s->queue.count = n > first ? n - first : 0;
  s->queue.offset = s->start;
  s->queue.curve = false;
  const Steinberg_Vst_ParamID id = q->lpVtbl->getParameterId(q);
  if (s->curves && id < (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS && points > 0) {
    // Where it is on the piece's last frame, so that nothing is late; and
    // only if it moved in the piece or has a point there, as above.
    const AutomationCurve curve = curveOf(*s->curves, q, id, s->frames);
    s->queue.curve = true;
    s->queue.value = curve.at(s->end - 1);
    s->queue.count = s->queue.count > 0 || curve.nextMove(s->start, s->end) < s->end ? 1 : 0;
  }
  return reinterpret_cast<Steinberg_Vst_IParamValueQueue*>(&s->queue);
}
static Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE sliceChangesAdd(
    void* self, const Steinberg_Vst_ParamID* id, Steinberg_int32* index) {
  auto* s = static_cast<SliceParamChanges*>(self);
  return s->host->lpVtbl->addParameterData(s->host, id, index);
}
inline Steinberg_Vst_IParameterChangesVtbl& sliceParamChangesVtbl() {
  static Steinberg_Vst_IParameterChangesVtbl v = {sliceNoInterface,  sliceRef,        sliceRef,
                                                  sliceChangesCount, sliceChangesGet, sliceChangesAdd};
  return v;
}

/** One of the host's buses, from frame `offset` on. The channel pointers live
 *  in `p32` / `p64`, which hold kMaxAudioChannels: no more is ever read. */
static void sliceBus(const Steinberg_Vst_AudioBusBuffers& from, Steinberg_int32 offset, bool doubles,
                     Steinberg_Vst_AudioBusBuffers& to, float** p32, double** p64) {
  to = from;
  const Steinberg_int32 most = (Steinberg_int32) clapwrap::kMaxAudioChannels;
  to.numChannels = from.numChannels < 0 ? 0 : (from.numChannels < most ? from.numChannels : most);
  if (doubles) {
    if (Steinberg_Vst_Sample64** src64 = from.Steinberg_Vst_AudioBusBuffers_channelBuffers64) {
      for (Steinberg_int32 c = 0; c < to.numChannels; ++c)
        p64[c] = src64[c] ? src64[c] + offset : nullptr;
      to.Steinberg_Vst_AudioBusBuffers_channelBuffers64 = p64;
    }
  } else if (Steinberg_Vst_Sample32** src32 = from.Steinberg_Vst_AudioBusBuffers_channelBuffers32) {
    for (Steinberg_int32 c = 0; c < to.numChannels; ++c)
      p32[c] = src32[c] ? src32[c] + offset : nullptr;
    to.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = p32;
  }
}

/** The process context `frames` later: the clocks always, and while the
 *  transport plays the song position and the bar it is in. Not a cycle's
 *  wrap -- a host that loops ends the block there itself. */
static void advanceContext(Steinberg_Vst_ProcessContext& ctx, Steinberg_int32 frames, double sampleRate) {
  ctx.continousTimeSamples += frames;
  if (sampleRate <= 0.0) return;
  const double seconds = (double) frames / sampleRate;
  if (ctx.state & Steinberg_Vst_ProcessContext_StatesAndFlags_kSystemTimeValid)
    ctx.systemTime += (Steinberg_int64) (seconds * 1e9 + 0.5);
  if (!(ctx.state & Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying)) return;
  ctx.projectTimeSamples += frames;
  if ((ctx.state & Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid) &&
      (ctx.state & Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid)) {
    const double beats = seconds * ctx.tempo / 60.0;
    if (std::isfinite(beats)) ctx.projectTimeMusic += beats;
    if ((ctx.state & Steinberg_Vst_ProcessContext_StatesAndFlags_kBarPositionValid) &&
        (ctx.state & Steinberg_Vst_ProcessContext_StatesAndFlags_kTimeSigValid) &&
        ctx.timeSigNumerator > 0 && ctx.timeSigDenominator > 0) {
      // Whole bars passed, by one division. A loop of one bar a turn hung
      // the audio thread: at an infinite tempo it never ended, nor past 1e17
      // quarter notes, where a bar added to a double changes nothing.
      const double bar = ctx.timeSigNumerator * 4.0 / ctx.timeSigDenominator;
      const double bars = std::floor((ctx.projectTimeMusic - ctx.barPositionMusic) / bar);
      if (bars > 0.0 && std::isfinite(bars)) ctx.barPositionMusic += bars * bar;
    }
  }
}

/** Where the piece of a block that starts at `start` ends: at `end`, or where
 *  a parameter's automation next moves, at least `granularity` frames
 *  in (PluginDescriptor::automationGranularity), so each piece runs with the
 *  values set in its first frames. A move in the last `granularity` frames
 *  before `end` splits there instead, a little early, rather than leave a
 *  sliver of a piece. A MIDI controller a host sends as a parameter does not
 *  split: its points are messages, and each already lands at its frame. */
static Steinberg_int32 automationPieceEnd(const Plugin& plugin, Steinberg_int32 frames,
                                          Steinberg_Vst_IParameterChanges* changes,
                                          Steinberg_int32 start, Steinberg_int32 end,
                                          Steinberg_int32 granularity) {
  if (!changes || granularity <= 0) return end;
  Steinberg_int32 cut = end;
  const Steinberg_int32 count = changes->lpVtbl->getParameterCount(changes);
  for (Steinberg_int32 i = 0; i < count; ++i) {
    auto* queue = changes->lpVtbl->getParameterData(changes, i);
    if (!queue) continue;
    int channel = 0, cc = 0;
    const Steinberg_Vst_ParamID id = queue->lpVtbl->getParameterId(queue);
    if (midiParamSlot(id, &channel, &cc)) continue;
    const Steinberg_int32 points = queue->lpVtbl->getPointCount(queue);
    if (id < (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS) {
      if (points > 0) cut = curveOf(plugin, queue, id, frames).nextMove(start + granularity, cut);
      continue;
    }
    for (Steinberg_int32 p = 0; p < points; ++p) { // the bypass and the program: a switch
      Steinberg_int32 at = 0;
      Steinberg_Vst_ParamValue value = 0.0;
      if (queue->lpVtbl->getPoint(queue, p, &at, &value) != Steinberg_kResultOk) break;
      if (at >= cut) break; // in offset order: nothing later in this queue is earlier
      if (at >= start + granularity) {
        cut = at;
        break;
      }
    }
  }
  if (cut >= end) return end;
  if (cut + granularity > end) cut = end - granularity;
  return cut >= start + granularity ? cut : end;
}

/** [audio-thread] The automation of a block about to be played: what each
 *  parameter it moves comes from, which the curves start at. */
static void beginCurves(Plugin* plugin, Steinberg_Vst_IParameterChanges* changes) {
  ++plugin->curveBlock;
  const Steinberg_int32 count = changes ? changes->lpVtbl->getParameterCount(changes) : 0;
  for (Steinberg_int32 i = 0; i < count; ++i) {
    auto* queue = changes->lpVtbl->getParameterData(changes, i);
    const Steinberg_Vst_ParamID id = queue ? queue->lpVtbl->getParameterId(queue) : (Steinberg_Vst_ParamID) -1;
    if (id >= (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS) continue;
    const float now = plugin->shared.params[id];
    double from = toNormalised(kDesc.params[id], now);
    // The host's own number for the value it already has, where it gives one:
    // read back from a choice of six, 0.3 is 0.4, and standing still a move.
    Steinberg_int32 at = 0;
    double value = 0.0;
    if (queue->lpVtbl->getPointCount(queue) > 0 &&
        queue->lpVtbl->getPoint(queue, 0, &at, &value) == Steinberg_kResultOk && value == value &&
        (float) toPlain(kDesc.params[id], value) == now)
      from = value;
    plugin->curveFrom[id] = from;
  }
}
/** [audio-thread] And after it: which of them the next block carries on. */
static void endCurves(Plugin* plugin, Steinberg_Vst_IParameterChanges* changes, Steinberg_int32 frames) {
  const Steinberg_int32 count = changes && frames > 0 ? changes->lpVtbl->getParameterCount(changes) : 0;
  for (Steinberg_int32 i = 0; i < count; ++i) {
    auto* queue = changes->lpVtbl->getParameterData(changes, i);
    const Steinberg_Vst_ParamID id = queue ? queue->lpVtbl->getParameterId(queue) : (Steinberg_Vst_ParamID) -1;
    if (id < (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS && curveOf(*plugin, queue, id, frames).movingAt(frames))
      plugin->curveMoving[id] = plugin->curveBlock;
  }
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE processorProcess(
    void* self, Steinberg_Vst_ProcessData* data) {
  Plugin* plugin = ownerOfProcessor(self);
  if (!data) return Steinberg_kInvalidArgument;
  const Steinberg_int32 frames = data->numSamples;
  if (frames > 0) plugin->played = true;
  plugin->takeFromHost(data->inputParameterChanges);
  const auto most = (Steinberg_int32) plugin->shared.maxFrames;
  // Sample-accurate automation, where the descriptor asks for it: the block
  // is cut where a parameter moves, by the same slicing that keeps a piece
  // within the frames the DSP was prepared for.
  const Steinberg_int32 granularity = kDesc.automationGranularity > 0 ? kDesc.automationGranularity : 0;
  if (granularity > 0) beginCurves(plugin, data->inputParameterChanges);
  if ((most <= 0 || frames <= most) &&
      automationPieceEnd(*plugin, frames, data->inputParameterChanges, 0, frames, granularity) >= frames) {
    const Steinberg_tresult result = processVst3Block(plugin, data);
    if (granularity > 0) endCurves(plugin, data->inputParameterChanges, frames);
    return result;
  }

  const bool doubles = data->symbolicSampleSize == Steinberg_Vst_SymbolicSampleSizes_kSample64;
  constexpr Steinberg_int32 kOuts = 1 + (Steinberg_int32) clapwrap::kMaxAuxOutputs;
  const Steinberg_int32 nIns = data->inputs ? (data->numInputs < 2 ? data->numInputs : 2) : 0;
  const Steinberg_int32 nOuts =
      data->outputs ? (data->numOutputs < kOuts ? data->numOutputs : kOuts) : 0;
  Steinberg_Vst_AudioBusBuffers ins[2];
  Steinberg_Vst_AudioBusBuffers outs[kOuts];
  float* in32[2][clapwrap::kMaxAudioChannels];
  double* in64[2][clapwrap::kMaxAudioChannels];
  float* out32[kOuts][clapwrap::kMaxAudioChannels];
  double* out64[kOuts][clapwrap::kMaxAudioChannels];

  SliceEventList inEvents, outEvents;
  inEvents.lpVtbl = outEvents.lpVtbl = &sliceEventListVtbl();
  inEvents.host = data->inputEvents;
  outEvents.host = data->outputEvents;
  outEvents.sender = plugin;
  plugin->sysexOutUsed = 0;
  SliceParamChanges changes;
  changes.lpVtbl = &sliceParamChangesVtbl();
  changes.queue.lpVtbl = &sliceParamQueueVtbl();
  changes.host = data->inputParameterChanges;
  changes.curves = granularity > 0 ? plugin : nullptr;
  changes.frames = frames;

  Steinberg_Vst_ProcessData piece = *data;
  piece.inputEvents = data->inputEvents ? reinterpret_cast<Steinberg_Vst_IEventList*>(&inEvents) : nullptr;
  piece.outputEvents =
      data->outputEvents ? reinterpret_cast<Steinberg_Vst_IEventList*>(&outEvents) : nullptr;
  piece.inputParameterChanges =
      data->inputParameterChanges ? reinterpret_cast<Steinberg_Vst_IParameterChanges*>(&changes)
                                  : nullptr;
  piece.inputs = nIns > 0 ? ins : nullptr;
  piece.numInputs = nIns > 0 ? nIns : 0;
  piece.outputs = nOuts > 0 ? outs : nullptr;
  piece.numOutputs = nOuts > 0 ? nOuts : 0;
  Steinberg_Vst_ProcessContext context{};

  const Steinberg_int32 total =
      data->inputEvents ? data->inputEvents->lpVtbl->getEventCount(data->inputEvents) : 0;
  Steinberg_int32 next = 0;
  for (Steinberg_int32 start = 0; start < frames;) {
    Steinberg_int32 end = most > 0 && frames - start > most ? start + most : frames;
    end = automationPieceEnd(*plugin, frames, data->inputParameterChanges, start, end, granularity);
    const Steinberg_int32 len = end - start;
    const bool last = end >= frames;
    // The events before this piece's end -- in a host's offset-ordered list,
    // the next run of them. The last piece takes whatever is left.
    inEvents.first = next;
    inEvents.offset = start;
    while (next < total) {
      Steinberg_Vst_Event e{};
      if (!last &&
          data->inputEvents->lpVtbl->getEvent(data->inputEvents, next, &e) == Steinberg_kResultOk &&
          e.sampleOffset >= start + len)
        break;
      ++next;
    }
    inEvents.count = next - inEvents.first;
    outEvents.offset = start;
    changes.start = start;
    changes.end = start + len;
    changes.last = last;
    for (Steinberg_int32 b = 0; b < nIns; ++b)
      sliceBus(data->inputs[b], start, doubles, ins[b], in32[b], in64[b]);
    for (Steinberg_int32 b = 0; b < nOuts; ++b)
      sliceBus(data->outputs[b], start, doubles, outs[b], out32[b], out64[b]);
    // A reading is where the whole block ended, so the last piece alone gives
    // it: each piece ends at a different frame of its own, and points in a
    // host's queue may not go back in time.
    piece.outputParameterChanges = last ? data->outputParameterChanges : nullptr;
    piece.numSamples = len;
    if (data->processContext) {
      context = *data->processContext;
      advanceContext(context, start,
                     context.sampleRate > 0.0 ? context.sampleRate : plugin->sampleRate);
      piece.processContext = &context;
    }
    processVst3Block(plugin, &piece);
    start = end;
  }
  for (Steinberg_int32 b = 0; b < nOuts; ++b) data->outputs[b].silenceFlags = 0;
  if (granularity > 0) endCurves(plugin, data->inputParameterChanges, frames);
  return Steinberg_kResultOk;
}

// ── IUnitInfo ────────────────────────────────────────────────────────────────
//
// Unit 0 is the root every VST3 host expects; each declared group becomes a
// child of it. The ROOT unit also owns the factory program list, where there
// is one -- that is where a host looks for presets, and answering "none" is
// what made them invisible in this format alone.

static Steinberg_int32 SMTG_STDMETHODCALLTYPE unitsGetUnitCount(void*) {
  return (Steinberg_int32) unitCount();
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsGetUnitInfo(
    void*, Steinberg_int32 unitIndex, Steinberg_Vst_UnitInfo* info) {
  if (!info || unitIndex < 0 || unitIndex >= unitCount()) return Steinberg_kInvalidArgument;
  std::memset(info, 0, sizeof(*info));
  info->programListId = -1; // kNoProgramListId
  if (unitIndex == 0) {
    info->id = 0;
    info->parentUnitId = -1; // kNoParentUnitId
    toString128("Root", info->name);
    // The ROOT unit owns the factory list. A host looks for the list on a
    // unit rather than on the plugin, so leaving this at "none" is why the
    // presets were invisible even once they existed elsewhere.
    if (hasPrograms()) info->programListId = kProgramListId;
    return Steinberg_kResultOk;
  }
  const GroupTable& groups = clapwrap::descriptorGroups();
  info->id = unitIndex;
  info->parentUnitId = 0;
  toString128(groups.names[unitIndex - 1], info->name);
  return Steinberg_kResultOk;
}

static Steinberg_int32 SMTG_STDMETHODCALLTYPE unitsGetProgramListCount(void*) {
  return hasPrograms() ? 1 : 0;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsGetProgramListInfo(
    void*, Steinberg_int32 listIndex, Steinberg_Vst_ProgramListInfo* info) {
  if (!info || !hasPrograms() || listIndex != 0) return Steinberg_kResultFalse;
  std::memset(info, 0, sizeof(*info));
  info->id = kProgramListId;
  toString128("Factory", info->name);
  info->programCount = kDesc.numPresets;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsGetProgramName(
    void*, Steinberg_Vst_ProgramListID listId, Steinberg_int32 programIndex,
    Steinberg_Vst_String128 name) {
  if (!name || !hasPrograms() || listId != kProgramListId) return Steinberg_kResultFalse;
  if (programIndex < 0 || programIndex >= kDesc.numPresets) return Steinberg_kResultFalse;
  toString128(kDesc.presets[programIndex].name, name);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsGetProgramInfo(void*,
                                                                    Steinberg_Vst_ProgramListID,
                                                                    Steinberg_int32,
                                                                    Steinberg_Vst_CString,
                                                                    Steinberg_Vst_String128) {
  return Steinberg_kResultFalse;
}

// The names of the keys as they are now, whichever program is asked about: a
// kit is the plugin's state, and a program that is not loaded has none to ask.
static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsHasProgramPitchNames(
    void* self, Steinberg_Vst_ProgramListID listId, Steinberg_int32 programIndex) {
  if (!hasPrograms() || listId != kProgramListId || programIndex < 0 || programIndex >= kDesc.numPresets)
    return Steinberg_kResultFalse;
  clapwrap::Instance& inst = ownerOfUnits(self)->shared;
  inst.askedNoteNames = true;
  inst.noteNamesAsked = clapwrap::noteNamesHash(inst.dsp);
  for (int key = 0; key < 128; ++key)
    if (!clapwrap::noteNameOf(inst.dsp, key).empty()) return Steinberg_kResultTrue;
  return Steinberg_kResultFalse;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsGetProgramPitchName(
    void* self, Steinberg_Vst_ProgramListID listId, Steinberg_int32 programIndex, Steinberg_int16 midiPitch,
    Steinberg_Vst_String128 name) {
  if (!name || !hasPrograms() || listId != kProgramListId || programIndex < 0 ||
      programIndex >= kDesc.numPresets)
    return Steinberg_kResultFalse;
  const std::string text = clapwrap::noteNameOf(ownerOfUnits(self)->shared.dsp, midiPitch);
  if (text.empty()) return Steinberg_kResultFalse;
  toString128(text.c_str(), name);
  return Steinberg_kResultOk;
}

static Steinberg_Vst_UnitID SMTG_STDMETHODCALLTYPE unitsGetSelectedUnit(void*) { return 0; }

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsSelectUnit(void*, Steinberg_Vst_UnitID) {
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsGetUnitByBus(void*, Steinberg_Vst_MediaType,
                                                                  Steinberg_Vst_BusDirection,
                                                                  Steinberg_int32, Steinberg_int32,
                                                                  Steinberg_Vst_UnitID* unitId) {
  if (unitId) *unitId = 0; // every bus belongs to the root
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE unitsSetUnitProgramData(void*, Steinberg_int32,
                                                                        Steinberg_int32,
                                                                        Steinberg_IBStream*) {
  return Steinberg_kResultFalse;
}

inline Steinberg_Vst_IUnitInfoVtbl* unitsVtbl() {
  static Steinberg_Vst_IUnitInfoVtbl v = {
      unitsQueryInterface,      unitsAddRef,
      unitsRelease,             unitsGetUnitCount,
      unitsGetUnitInfo,         unitsGetProgramListCount,
      unitsGetProgramListInfo,  unitsGetProgramName,
      unitsGetProgramInfo,      unitsHasProgramPitchNames,
      unitsGetProgramPitchName, unitsGetSelectedUnit,
      unitsSelectUnit,          unitsGetUnitByBus,
      unitsSetUnitProgramData,
  };
  return &v;
}

// ── IEditController ──────────────────────────────────────────────────────────

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerInitialize(void*, Steinberg_FUnknown*) {
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerTerminate(void* self) {
  keepHandler(ownerOfController(self), nullptr);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerSetComponentState(
    void* self, Steinberg_IBStream* stream) {
  // Single component: the controller shares the processor's state. A host
  // restoring a session calls the component's setState and then hands the
  // SAME bytes here so a separate controller can catch up -- and this used to
  // load them all over again: the DSP's bag restored twice, a sampler's file
  // read from disk twice, on every project open. The same bytes are now
  // recognised and skipped; different ones are still applied.
  if (!stream) return Steinberg_kInvalidArgument;
  Plugin* plugin = ownerOfController(self);
  // Guarded as readState() is: a session too big for the memory that is left
  // was refused there, and ended the host here.
  return clapwrap::unlessThrown((Steinberg_tresult) Steinberg_kResultFalse, [&]() -> Steinberg_tresult {
    std::vector<uint8_t> bytes;
    readWholeStream(stream, bytes);
    if (plugin->haveLastState && stateHash(bytes) == plugin->lastStateHash)
      return Steinberg_kResultOk;
    return applyStateBytes(plugin, bytes, presetFileOf(stream));
  });
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerSetState(void*, Steinberg_IBStream*) {
  return Steinberg_kResultOk; // no controller-only state exists
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerGetState(void*, Steinberg_IBStream*) {
  return Steinberg_kResultOk;
}

/** Index of the first hidden MIDI-controller parameter. */
inline Steinberg_int32 firstMidiCcIndex() {
  return (Steinberg_int32) kDesc.numParams + (hasBypassParam() ? 1 : 0) +
         (hasPrograms() ? 1 : 0);
}

/** Index of the program-change parameter, or -1. */
inline Steinberg_int32 programParamIndex() {
  return hasPrograms() ? (Steinberg_int32) kDesc.numParams + (hasBypassParam() ? 1 : 0) : -1;
}

static Steinberg_int32 SMTG_STDMETHODCALLTYPE controllerGetParameterCount(void*) {
  return firstMidiCcIndex() + (Steinberg_int32) midiCcParamCount();
}

/** "Mod Wheel Ch3", "Pitch Bend Ch1", "CC 34 Ch16" -- hidden, but a host that
 *  shows them in a MIDI-learn list should show something a human can read. */
inline void midiCcName(int channel, int cc, char* out, size_t capacity) {
  const char* named = nullptr;
  switch (cc) {
    case 1: named = "Mod Wheel"; break;
    case 2: named = "Breath"; break;
    case 7: named = "Volume"; break;
    case 10: named = "Pan"; break;
    case 11: named = "Expression"; break;
    case 64: named = "Sustain"; break;
    case 74: named = "Brightness"; break;
    case Steinberg_Vst_ControllerNumbers_kAfterTouch: named = "Aftertouch"; break;
    case Steinberg_Vst_ControllerNumbers_kPitchBend: named = "Pitch Bend"; break;
    case kMidiProgramSlot: named = "Program"; break;
    default: break;
  }
  if (named) std::snprintf(out, capacity, "%s Ch%d", named, channel + 1);
  else std::snprintf(out, capacity, "CC %d Ch%d", cc, channel + 1);
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerGetParameterInfo(
    void*, Steinberg_int32 index, Steinberg_Vst_ParameterInfo* info) {
  if (!info || index < 0) return Steinberg_kInvalidArgument;
  if (index == kDesc.numParams && hasBypassParam()) {
    std::memset(info, 0, sizeof(*info));
    info->id = kBypassParamId;
    toString128("Bypass", info->title);
    toString128("Bypass", info->shortTitle);
    toString128("", info->units);
    info->stepCount = 1; // a switch: one step between Off and On
    info->defaultNormalizedValue = 0.0;
    info->unitId = 0; // bypass belongs to the plugin, not to a group
    info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate |
                  Steinberg_Vst_ParameterInfo_ParameterFlags_kIsBypass;
    return Steinberg_kResultOk;
  }
  if (index == programParamIndex()) {
    std::memset(info, 0, sizeof(*info));
    info->id = kProgramParamId;
    toString128("Preset", info->title);
    toString128("Preset", info->shortTitle);
    toString128("", info->units);
    // stepCount is the number of steps BETWEEN values, so three presets is
    // two. Off by one here and the last preset is unreachable -- the same
    // trap the ordinary stepped parameters have a comment about.
    info->stepCount = kDesc.numPresets > 1 ? kDesc.numPresets - 1 : 0;
    info->defaultNormalizedValue = 0.0;
    info->unitId = 0; // the root unit owns the list
    info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate |
                  Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList |
                  Steinberg_Vst_ParameterInfo_ParameterFlags_kIsProgramChange;
    return Steinberg_kResultOk;
  }
  if (index >= firstMidiCcIndex() && index < firstMidiCcIndex() + (Steinberg_int32) midiCcParamCount()) {
    int channel = 0, cc = 0;
    midiParamAt((int) (index - firstMidiCcIndex()), &channel, &cc);
    std::memset(info, 0, sizeof(*info));
    info->id = midiCcParamId(channel, cc);
    char name[64];
    midiCcName(channel, cc, name, sizeof(name));
    toString128(name, info->title);
    toString128(name, info->shortTitle);
    toString128("", info->units);
    info->stepCount = cc == kMidiProgramSlot ? 127 : 0;
    info->defaultNormalizedValue = midiCcDefault(cc);
    info->unitId = 0;
    // Automatable so the host will actually send values, hidden so it does not
    // clutter a parameter list with two thousand entries nobody chose.
    info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate |
                  Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden;
    return Steinberg_kResultOk;
  }
  if (index >= kDesc.numParams) return Steinberg_kInvalidArgument;
  const ParamInfo& p = kDesc.params[index];
  std::memset(info, 0, sizeof(*info));
  info->id = (Steinberg_Vst_ParamID) index; // index IS the id, as in CLAP
  toString128(p.label, info->title);
  toString128(p.label, info->shortTitle);
  // Left empty: the text of a value has its unit in it ("2.30 kHz", for one in
  // Hz), and a host that puts this one after the text said it twice.
  toString128("", info->units);
  // VST3's stepCount is the number of steps BETWEEN values, so a 4-position
  // switch is 3. Off by one here and the last position becomes unreachable.
  info->stepCount = p.stepCount > 1 ? p.stepCount - 1 : 0;
  info->defaultNormalizedValue = toNormalised(p, p.defaultValue);
  info->unitId = unitIdFor(p);
  // Same order of precedence as CLAP: read-only outranks automatable, since a
  // value the host cannot set has nothing to record.
  info->flags = 0;
  if (p.readOnly) info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly;
  else if (p.automatable) info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate;
  if (p.hidden) info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden;
  if (p.stepCount > 1) info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerGetParamStringByValue(
    void*, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue valueNormalized,
    Steinberg_Vst_String128 string) {
  if (!string) return Steinberg_kInvalidArgument;
  if (valueNormalized != valueNormalized) valueNormalized = 0.0; // no value: shown as the lowest
  if (id == kBypassParamId && hasBypassParam()) {
    toString128(valueNormalized >= 0.5 ? "On" : "Off", string);
    return Steinberg_kResultOk;
  }
  if (hasPrograms() && id == kProgramParamId) {
    // The preset's NAME, which is what a host shows in its program menu.
    const int index = programIndexFromNormalised(valueNormalized);
    toString128(kDesc.presets[index].name, string);
    return Steinberg_kResultOk;
  }
  int channel = 0, cc = 0;
  if (midiParamSlot(id, &channel, &cc)) {
    char text[32];
    // Pitch bend is 14-bit on the wire; everything else is 7.
    std::snprintf(text, sizeof(text), "%d", (int) (valueNormalized * midiSpan(cc) + 0.5));
    toString128(text, string);
    return Steinberg_kResultOk;
  }
  if (id >= (Steinberg_Vst_ParamID) kDesc.numParams) return Steinberg_kInvalidArgument;
  const ParamInfo& p = kDesc.params[id];
  char text[64];
  formatParamValue(p, (float) toPlain(p, valueNormalized), text, sizeof(text));
  toString128(text, string);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerGetParamValueByString(
    void*, Steinberg_Vst_ParamID id, Steinberg_Vst_TChar* string,
    Steinberg_Vst_ParamValue* valueNormalized) {
  if (!string || !valueNormalized) return Steinberg_kInvalidArgument;
  // Whole, as UTF-8. It was narrowed to ASCII, anything else to '?', on the
  // belief that only a number is read out of it; but the unit after the
  // number is checked and a step is matched by its name, so a unit or a name
  // that is not ASCII -- "90 °", "Groß", "5 µs" -- was refused, the plugin's
  // own text included, which a host hands back after printing it.
  const std::string utf8 = utf16ToUtf8(string, 128);
  const char* text = utf8.c_str();
  if (id == kBypassParamId && hasBypassParam()) {
    bool on = false;
    if (!parseSwitchText(text, &on)) return Steinberg_kResultFalse;
    *valueNormalized = on ? 1.0 : 0.0;
    return Steinberg_kResultOk;
  }
  if (hasPrograms() && id == kProgramParamId) {
    // A preset by the name getParamStringByValue prints for it. This id had
    // no case and was refused as unknown.
    for (int i = 0; i < kDesc.numPresets; ++i) {
      if (!looseEquals(kDesc.presets[i].name, text)) continue;
      *valueNormalized = kDesc.numPresets > 1 ? (double) i / (double) (kDesc.numPresets - 1) : 0.0;
      return Steinberg_kResultOk;
    }
    return Steinberg_kResultFalse;
  }
  int channel = 0, cc = 0;
  if (midiParamSlot(id, &channel, &cc)) {
    double typed = 0.0;
    if (!typedNumber(text, &typed)) return Steinberg_kResultFalse; // no number in it
    const double v = typed / midiSpan(cc);
    *valueNormalized = v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
    return Steinberg_kResultOk;
  }
  if (id >= (Steinberg_Vst_ParamID) kDesc.numParams) return Steinberg_kInvalidArgument;
  float plain = 0.0f;
  if (!parseParamValue(kDesc.params[id], text, &plain)) return Steinberg_kResultFalse;
  *valueNormalized = toNormalised(kDesc.params[id], plain);
  return Steinberg_kResultOk;
}

static Steinberg_Vst_ParamValue SMTG_STDMETHODCALLTYPE controllerNormalizedParamToPlain(
    void*, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue valueNormalized) {
  if (hasPrograms() && id == kProgramParamId)
    return (Steinberg_Vst_ParamValue) programIndexFromNormalised(valueNormalized);
  if (id == kBypassParamId && hasBypassParam()) return valueNormalized; // 0..1 IS plain
  int channel = 0, cc = 0;
  if (midiParamSlot(id, &channel, &cc)) return valueNormalized * midiSpan(cc);
  if (id >= (Steinberg_Vst_ParamID) kDesc.numParams) return 0.0;
  return toPlain(kDesc.params[id], valueNormalized);
}

static Steinberg_Vst_ParamValue SMTG_STDMETHODCALLTYPE controllerPlainParamToNormalized(
    void*, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue plainValue) {
  if (hasPrograms() && id == kProgramParamId) {
    const double steps = kDesc.numPresets > 1 ? (double) (kDesc.numPresets - 1) : 1.0;
    const double v = plainValue / steps;
    return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
  }
  if (id == kBypassParamId && hasBypassParam()) return plainValue >= 0.5 ? 1.0 : 0.0;
  int channel = 0, cc = 0;
  if (midiParamSlot(id, &channel, &cc)) {
    const double v = plainValue / midiSpan(cc);
    return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
  }
  if (id >= (Steinberg_Vst_ParamID) kDesc.numParams) return 0.0;
  return toNormalised(kDesc.params[id], plainValue);
}

/** [main-thread] The keys have other names than the host was given: its
 *  program list changed, all of it. */
inline void announceNoteNamesIfChanged(Plugin* plugin) {
  if (!plugin->handler || !clapwrap::noteNamesMoved(&plugin->shared)) return;
  Steinberg_Vst_IUnitHandler* units = nullptr;
  if (plugin->handler->lpVtbl->queryInterface(plugin->handler, Steinberg_Vst_IUnitHandler_iid,
                                              (void**) &units) != Steinberg_kResultOk ||
      !units)
    return;
  units->lpVtbl->notifyProgramListChange(units, kProgramListId, -1 /*kAllProgramInvalid*/);
  units->lpVtbl->release(units);
}

/**
 * [main-thread] Tell the host the session changed underneath it.
 *
 * A host knows about anything it did itself. It has no idea about anything
 * the plugin did on its own -- a sampler that loaded a file through its own
 * browser, a convolver given a new impulse, anything living in the StateBag
 * rather than in a parameter. Without this the session is never marked dirty,
 * the DAW closes without asking, and the work is gone.
 *
 * setDirty lives on IComponentHandler2, which is an OPTIONAL extension of the
 * handler a host provides. A host that does not offer it is a host with no
 * way to be told, which is a normal answer and not a failure -- so the query
 * result is checked rather than assumed.
 */
inline void markDirtyIfNeeded(Plugin* plugin) {
  if (!plugin->stateDirty || !plugin->handler) return;
  announceNoteNamesIfChanged(plugin); // a kit was loaded, say
  Steinberg_Vst_IComponentHandler2* handler2 = nullptr;
  if (plugin->handler->lpVtbl->queryInterface(plugin->handler,
                                              Steinberg_Vst_IComponentHandler2_iid,
                                              (void**) &handler2) != Steinberg_kResultOk ||
      !handler2) {
    // Cleared anyway: there is nobody to tell, and holding the flag for ever
    // would mean querying a missing interface on every parameter poll.
    plugin->stateDirty = false;
    return;
  }
  // Before the call: a host that reads a parameter to answer it comes back
  // here (tellHostWhatMoved), and found it still set for as long as the stack
  // lasted. What the audio thread reports meanwhile is kept, too.
  plugin->stateDirty = false;
  handler2->lpVtbl->setDirty(handler2, 1);
  handler2->lpVtbl->release(handler2);
}

/**
 * [main-thread] Tell the host the latency moved, if it did.
 *
 * VST3 has no callback a plugin can ask for, so this is called from the
 * controller -- which IS the main thread -- after anything that could have
 * changed a parameter. restartComponent(kLatencyChanged) makes the host
 * re-read getLatencySamples and redo its delay compensation.
 *
 * Without it a plugin whose oversampling or look-ahead is a switch keeps the
 * latency it had when the session opened, and everything running in parallel
 * with it is quietly early. Nobody hears that as "the latency is wrong"; they
 * hear a smeared mix and blame the plugin.
 *
 * Not before the plugin is active, when the host has yet to read it: a host
 * lists the parameters first, and was asked for a restart by every instance
 * as it opened the project.
 */
inline void notifyLatencyIfChanged(Plugin* plugin) {
  // `if constexpr` on the trait: MSVC 2022 calls `!Trait || x` a constant
  // condition (C4127) for a DSP with no latency, and /W4 /WX stops on it.
  if constexpr (clapwrap::HasLatency<SonoreDsp>::value) {
    if (!plugin->handler || !plugin->active) return;
    const uint32_t latency = clapwrap::askLatency(plugin->shared.dsp);
    if (latency == plugin->shared.reportedLatency) return;
    plugin->shared.reportedLatency = latency;
    plugin->handler->lpVtbl->restartComponent(plugin->handler,
                                              Steinberg_Vst_RestartFlags_kLatencyChanged);
  } else {
    (void) plugin;
  }
}

/**
 * [main-thread] The plugin changed its own state -- a preset loaded from its
 * editor's preset bar, an undo -- and the host has to hear it, the VST3 way.
 *
 * restartComponent(kParamValuesChanged), as for a program change: the host
 * re-reads every value, its generic editor and automation lanes follow, and
 * nothing is recorded as automation. performEdit for each parameter would be
 * the other answer, and the wrong one here: with a track in write or touch
 * mode it records the preset load as a burst of automation, which is exactly
 * what CLAP's rescan exists to avoid. The exception is a control whose own
 * edit the host has not brought back yet (EditInHost). Then setDirty, because the user changed
 * the session, and the latency, which a preset is a likely way to move.
 */
inline void announceOwnStateLoad(Plugin* plugin) {
  plugin->paramsLoaded(); // first: the host reads the values back from in here
  if (plugin->handler)
    plugin->handler->lpVtbl->restartComponent(plugin->handler, Steinberg_Vst_RestartFlags_kParamValuesChanged);
  plugin->tellHostReplacedEdits();
  plugin->stateDirty = true;
  markDirtyIfNeeded(plugin);
  notifyLatencyIfChanged(plugin);
}

/** [main-thread] What the audio thread could only record: the latency, a
 *  change to save, and the output guard's report -- to stderr, VST3 having no
 *  host log. From the host's own poll of a parameter, and from the open
 *  editor's clock for a host that does not poll: a look-ahead turned on the
 *  plugin's own face otherwise waited for one. */
inline void tellHostWhatMoved(Plugin* plugin) {
  // A host that stopped calling process() has nothing else that would.
  plugin->settleHeld(false);
  notifyLatencyIfChanged(plugin);
  if (plugin->lookAtNoteNames && plugin->handler) {
    plugin->lookAtNoteNames = false;
    announceNoteNamesIfChanged(plugin);
  }
  markDirtyIfNeeded(plugin);
  clapwrap::reportOutputGuard(&plugin->shared);
}

static Steinberg_Vst_ParamValue SMTG_STDMETHODCALLTYPE controllerGetParamNormalized(
    void* self, Steinberg_Vst_ParamID id) {
  Plugin* plugin = ownerOfController(self);
  // Checked HERE, of all places, because VST3 gives a plugin no way to ask to
  // be called on the main thread.
  //
  // CLAP has request_callback: the audio thread notices the latency moved and
  // asks to be rung back somewhere it is allowed to speak. VST3 has nothing of
  // the kind, and restartComponent must not be called from process(). What it
  // does have is a host that polls its parameters to keep its display current,
  // on the main thread, constantly. So that poll is the hook.
  //
  // The comparison is two integers and the notification only fires when they
  // differ, so a host polling sixty times a second pays nothing for it.
  tellHostWhatMoved(plugin);
  if (hasPrograms() && id == kProgramParamId) {
    const double steps = kDesc.numPresets > 1 ? (double) (kDesc.numPresets - 1) : 1.0;
    return (double) plugin->currentProgram() / steps;
  }
  if (id == kBypassParamId && hasBypassParam()) return plugin->bypassAsHostHasIt() ? 1.0 : 0.0;
  int channel = 0, cc = 0;
  if (midiParamSlot(id, &channel, &cc))
    return plugin->midiCc.v[channel][cc].load(std::memory_order_relaxed);
  if (id >= (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS) return 0.0;
  // What the host said last, though the DSP may still be ahead of it.
  const float shown = clapwrap::shownValue(plugin->shared, (int) id);
  return toNormalised(kDesc.params[id],
                      clapwrap::isReadout((int) id) ? shown : plugin->asHostHasIt((int) id, shown));
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerSetParamNormalized(
    void* self, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue value) {
  Plugin* plugin = ownerOfController(self);
  // Not a position. It chose the first preset, over everything that was set.
  if (value != value) return Steinberg_kInvalidArgument;
  if (id == kBypassParamId && hasBypassParam()) {
    const bool on = value >= 0.5;
    if (plugin->takeBypassFromController(on)) plugin->shared.bypass.engaged = on;
    return Steinberg_kResultOk;
  }
  if (hasPrograms() && id == kProgramParamId) {
    const int index = programIndexFromNormalised(value);
    const bool echo = plugin->programIsEcho(index);
    if (!echo) plugin->setCurrentProgram((Steinberg_int32) index);
    // Through applyPreset, like every other path that loads one: the rule
    // about a stale preset lives in one place and this is not a second copy.
    float values[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
    // Bounded by the array as well: see clapwrap::factoryPresetValues.
    if (clapwrap::factoryPresetValues(kDesc, index, values, SONORE_NUM_PARAMS)) {
      if (!echo)
        clapwrap::writeParamsTogether(&plugin->shared, [&] {
          for (int i = 0; i < kDesc.numParams; ++i) plugin->shared.params[i] = values[i];
          plugin->paramsLoaded();
        });
      else
        plugin->forgetHeld();
      // The editor's preset bar names what the host chose.
      if (index == (int) plugin->currentProgram())
        clapwrap::presetsOf(&plugin->shared).noteFactoryPresetApplied(index);
    }
    // Every other parameter just moved, and the host did not write any of
    // them. kParamValuesChanged is the only way VST3 has of saying so, and
    // without it a host keeps drawing the values from before the program --
    // the preset is heard but not seen, which reads as a preset that did not
    // load. Not performEdit: the host asked for this, so it is not an edit to
    // record, it is a re-read to request.
    //
    // Safe from here and only from here: this is the controller on the main
    // thread. The same program change arriving through the process event list
    // must NOT do it, because that is the audio thread.
    if (plugin->handler)
      plugin->handler->lpVtbl->restartComponent(plugin->handler,
                                                Steinberg_Vst_RestartFlags_kParamValuesChanged);
    // A preset rewrites every parameter at once, so it is one of the likeliest
    // ways for the latency to move.
    notifyLatencyIfChanged(plugin);
    return Steinberg_kResultOk;
  }
  int channel = 0, cc = 0;
  if (midiParamSlot(id, &channel, &cc)) {
    const double v = value < 0.0 ? 0.0 : (value > 1.0 ? 1.0 : value);
    plugin->midiCc.v[channel][cc].store((float) v, std::memory_order_relaxed);
    return Steinberg_kResultOk;
  }
  if (id >= (Steinberg_Vst_ParamID) SONORE_NUM_PARAMS) return Steinberg_kInvalidArgument;
  const float plain = (float) toPlain(kDesc.params[id], value);
  if (!plugin->takeFromController(id, plain)) return Steinberg_kResultOk;
  plugin->shared.params[id] = plain;
  // The DSP reads its latency from the parameters, so a write here can move
  // it. Asked after every one rather than guessing which parameter matters:
  // the wrapper does not know what the DSP looks at.
  notifyLatencyIfChanged(plugin);
  return Steinberg_kResultOk;
}

// ── IProcessContextRequirements ──────────────────────────────────────────────
//
// VST3 3.7 turned the process context from "the host fills in what it can" into
// something the plugin has to ASK for. A plugin that does not implement this
// interface is treated as wanting everything, which sounds harmless and is
// not: Cubase logs it as a fault, and the SDK's own validator flags it. The
// point of the interface is that a host can skip work nobody wants -- querying
// a video engine for a frame rate on every block is not free.
//
// So this declares exactly the fields readTransport() actually reads, and
// nothing else. Asking for a chord track we never look at would be the same
// mistake in the other direction.

static Steinberg_uint32 SMTG_STDMETHODCALLTYPE contextReqGet(void*) {
  // Matched one for one against readTransport(): playing/recording/cycle come
  // from the transport state, then tempo, the musical position, the bar the
  // position sits in, the time signature, and the cycle's two ends.
  // projectTimeSamples needs no flag -- VST3 always provides it.
  //
  // The cycle was read and never asked for: readTransport learned the loop
  // after this list was written, and a host that fills only what is asked
  // for -- the reason the interface exists -- left it out, so the DSP saw the
  // transport looping and no loop.
  return (Steinberg_uint32) (
      Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTransportState |
      Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTempo |
      Steinberg_Vst_IProcessContextRequirements_Flags_kNeedProjectTimeMusic |
      Steinberg_Vst_IProcessContextRequirements_Flags_kNeedBarPositionMusic |
      Steinberg_Vst_IProcessContextRequirements_Flags_kNeedTimeSignature |
      Steinberg_Vst_IProcessContextRequirements_Flags_kNeedCycleMusic);
}

inline Steinberg_Vst_IProcessContextRequirementsVtbl* contextReqVtbl() {
  static Steinberg_Vst_IProcessContextRequirementsVtbl v = {
      contextReqQueryInterface, contextReqAddRef, contextReqRelease, contextReqGet,
  };
  return &v;
}

// ── IInfoListener: the track this instance sits on ──────────────────────
//
// VST3's version of CLAP's track-info: the host pushes an attribute list and
// the plugin reads out the keys it recognises. Pushed rather than pulled, so
// a plugin that ignores a key gets nothing rather than a wrong answer, and a
// host that knows nothing sends an empty list.
//
// What VST3 can say here is NARROWER than CLAP. There is a name, a colour, an
// index and where in the channel strip the plugin sits -- but nothing that
// distinguishes a return track from a bus from the master, which is the half
// of track info that changes a plugin's DEFAULTS rather than its appearance.
// So those three flags stay false on VST3 and a reverb cannot start wet by
// itself here. That is the format's limit, not a gap in this wrapper.

static Steinberg_tresult SMTG_STDMETHODCALLTYPE
infoListenerSetInfos(void* self, struct Steinberg_Vst_IAttributeList* list) {
  Plugin* plugin = ownerOfInfoListener(self);
  if (!plugin || !list || !list->lpVtbl) return Steinberg_kResultFalse;

  // Built fresh: a host sends the WHOLE state each time, so a key it stops
  // sending has stopped being true. Merging into what we had would leave a
  // track's old colour on it after the user cleared it.
  TrackInfo info;

  // The length key is advisory -- hosts have been seen sending the name
  // without it -- so it is a hint for the buffer, never a requirement.
  Steinberg_int64 length = 0;
  if (list->lpVtbl->getInt(list, Steinberg_Vst_ChannelContext_kChannelNameLengthKey, &length) !=
      Steinberg_kResultOk)
    length = 0;
  if (length < 0) length = 0;
  const size_t units = (size_t) (length > 0 && length < 4096 ? length : 128) + 1;
  std::vector<Steinberg_Vst_TChar> wide(units, 0);
  if (list->lpVtbl->getString(list, Steinberg_Vst_ChannelContext_kChannelNameKey, wide.data(),
                              (Steinberg_uint32) (units * sizeof(Steinberg_Vst_TChar))) ==
      Steinberg_kResultOk) {
    info.name = utf16ToUtf8(wide.data(), (int) units);
    // An empty name is not a name. A host that sends the key with nothing in
    // it should not have a plugin displaying a blank label where it would
    // otherwise have shown nothing at all.
    info.hasName = !info.name.empty();
  }

  Steinberg_int64 colour = 0;
  if (list->lpVtbl->getInt(list, Steinberg_Vst_ChannelContext_kChannelColorKey, &colour) ==
      Steinberg_kResultOk) {
    const unsigned int spec = (unsigned int) colour; // ARGB, one byte each
    info.hasColour = true;
    info.alpha = (unsigned char) ((spec >> 24) & 0xFF);
    info.red = (unsigned char) ((spec >> 16) & 0xFF);
    info.green = (unsigned char) ((spec >> 8) & 0xFF);
    info.blue = (unsigned char) (spec & 0xFF);
  }

  plugin->shared.trackInfo = info;
  clapwrap::sendTrackInfo(plugin->shared.dsp, plugin->shared.trackInfo);
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_ChannelContext_IInfoListenerVtbl* infoListenerVtbl() {
  static Steinberg_Vst_ChannelContext_IInfoListenerVtbl v = {
      infoListenerQueryInterface, infoListenerAddRef, infoListenerRelease, infoListenerSetInfos,
  };
  return &v;
}

// ── INoteExpressionController ────────────────────────────────────────────────
//
// The wrapper has decoded VST3's own per-note expression events since the day
// it learned MPE. That code was unreachable: a host does not send note
// expression to a plugin that has not declared which types it accepts, so the
// switch statement in process() was waiting for events that could never come.
// This is what turns it on.
//
// Exactly the types the decoder handles, and no more. Declaring another that
// process() drops on the floor would be worse than declaring none: the host
// would show the control, the player would move it, and nothing would happen.
// Pressure goes under an id of our own, and poly pressure is still read.

/** One note expression type as INoteExpressionController reports it: the
 *  VST3 type id, the names a host shows, and the default and polarity in
 *  VST3's normalised 0..1 domain. One row of noteExpressionTable(). */
struct NoteExpressionSpec {
  Steinberg_Vst_NoteExpressionTypeID id;
  const char* title;
  const char* shortTitle;
  const char* units;
  double defaultValue; // in VST3's normalised domain, which is what a host sends
  bool bipolar;
};

inline const NoteExpressionSpec* noteExpressionTable(int* countOut) {
  // Defaults are the NO-EFFECT point of our own decoding, not tidy round
  // numbers: 0.5 tuning is (0.5-0.5)*240 = no detune, and 0.25 volume is
  // 0.25*4 = unity gain. A host resetting an expression to its default must
  // leave the sound exactly as it was.
  static const NoteExpressionSpec table[] = {
      {Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID, "Tuning", "Tune", "semitones", 0.5,
       true},
      {Steinberg_Vst_NoteExpressionTypeIDs_kVolumeTypeID, "Volume", "Vol", "", 0.25, false},
      {Steinberg_Vst_NoteExpressionTypeIDs_kPanTypeID, "Pan", "Pan", "", 0.5, true},
      {Steinberg_Vst_NoteExpressionTypeIDs_kBrightnessTypeID, "Brightness", "Bright", "", 0.5,
       false},
      {Steinberg_Vst_NoteExpressionTypeIDs_kVibratoTypeID, "Vibrato", "Vib", "", 0.0, false},
      {Steinberg_Vst_NoteExpressionTypeIDs_kExpressionTypeID, "Expression", "Expr", "", 1.0,
       false},
      {kPressureExpressionId, "Pressure", "Press", "", 0.0, false},
  };
  if (countOut) *countOut = (int) (sizeof(table) / sizeof(table[0]));
  return table;
}

static Steinberg_int32 SMTG_STDMETHODCALLTYPE noteExpressionGetCount(void*,
                                                                     Steinberg_int32 busIndex,
                                                                     Steinberg_int16 channel) {
  if (busIndex != 0 || channel < 0 || channel >= kMidiChannels) return 0;
  int n = 0;
  noteExpressionTable(&n);
  return (Steinberg_int32) n;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE noteExpressionGetInfo(
    void*, Steinberg_int32 busIndex, Steinberg_int16 channel, Steinberg_int32 index,
    struct Steinberg_Vst_NoteExpressionTypeInfo* info) {
  if (!info || busIndex != 0 || channel < 0 || channel >= kMidiChannels)
    return Steinberg_kInvalidArgument;
  int n = 0;
  const NoteExpressionSpec* table = noteExpressionTable(&n);
  if (index < 0 || index >= n) return Steinberg_kInvalidArgument;
  const NoteExpressionSpec& spec = table[index];
  std::memset(info, 0, sizeof(*info));
  info->typeId = spec.id;
  toString128(spec.title, info->title);
  toString128(spec.shortTitle, info->shortTitle);
  toString128(spec.units, info->units);
  info->unitId = 0;
  info->valueDesc.defaultValue = spec.defaultValue;
  info->valueDesc.minimum = 0.0;
  info->valueDesc.maximum = 1.0;
  info->valueDesc.stepCount = 0; // continuous
  info->associatedParameterId = 0;
  info->flags = spec.bipolar
                    ? Steinberg_Vst_NoteExpressionTypeInfo_NoteExpressionTypeFlags_kIsBipolar
                    : 0;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE noteExpressionStringByValue(
    void*, Steinberg_int32, Steinberg_int16, Steinberg_Vst_NoteExpressionTypeID id,
    Steinberg_Vst_NoteExpressionValue valueNormalized, Steinberg_Vst_String128 string) {
  if (!string) return Steinberg_kInvalidArgument;
  char text[64];
  if (id == Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID)
    numtext::format(text, sizeof(text), (valueNormalized - 0.5) * 240.0, "%+.2f");
  else if (id == Steinberg_Vst_NoteExpressionTypeIDs_kVolumeTypeID)
    numtext::format(text, sizeof(text), valueNormalized * 4.0, "%.3f");
  else
    numtext::format(text, sizeof(text), valueNormalized, "%.3f");
  toString128(text, string);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE noteExpressionValueByString(
    void*, Steinberg_int32, Steinberg_int16, Steinberg_Vst_NoteExpressionTypeID id,
    const Steinberg_Vst_TChar* string, Steinberg_Vst_NoteExpressionValue* valueNormalized) {
  if (!string || !valueNormalized) return Steinberg_kInvalidArgument;
  char text[64];
  fromString128(string, text, sizeof(text));
  double v = 0.0;
  // Text with no number in it is refused. atof made it 0, a volume of nothing.
  if (!typedNumber(text, &v)) return Steinberg_kResultFalse;
  if (id == Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID) v = v / 240.0 + 0.5;
  else if (id == Steinberg_Vst_NoteExpressionTypeIDs_kVolumeTypeID) v = v / 4.0;
  *valueNormalized = v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_INoteExpressionControllerVtbl* noteExpressionVtbl() {
  static Steinberg_Vst_INoteExpressionControllerVtbl v = {
      noteExpressionQueryInterface, noteExpressionAddRef,       noteExpressionRelease,
      noteExpressionGetCount,       noteExpressionGetInfo,      noteExpressionStringByValue,
      noteExpressionValueByString,
  };
  return &v;
}

/**
 * What a finger does, as the expression it drives. The same three MPE has over
 * MIDI (MpeDecoder): sideways bends, the slide is brightness, pressure is
 * pressure. A host that is not told leaves the player to set it up by hand.
 */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE physicalMappingGet(
    void*, Steinberg_int32 busIndex, Steinberg_int16 channel,
    Steinberg_Vst_PhysicalUIMapList* list) {
  if (!list || (list->count > 0 && !list->map)) return Steinberg_kInvalidArgument;
  if (busIndex != 0 || channel < 0 || channel >= kMidiChannels) return Steinberg_kResultFalse;
  for (Steinberg_uint32 i = 0; i < list->count; ++i) {
    // The host names the movements, and each is given what it drives, or that
    // it drives nothing.
    Steinberg_Vst_PhysicalUIMap& entry = list->map[i];
    switch (entry.physicalUITypeID) {
      case Steinberg_Vst_PhysicalUITypeIDs_kPUIXMovement:
        entry.noteExpressionTypeID = Steinberg_Vst_NoteExpressionTypeIDs_kTuningTypeID;
        break;
      case Steinberg_Vst_PhysicalUITypeIDs_kPUIYMovement:
        entry.noteExpressionTypeID = Steinberg_Vst_NoteExpressionTypeIDs_kBrightnessTypeID;
        break;
      case Steinberg_Vst_PhysicalUITypeIDs_kPUIPressure:
        entry.noteExpressionTypeID = kPressureExpressionId;
        break;
      default:
        entry.noteExpressionTypeID =
            (Steinberg_Vst_NoteExpressionTypeID) Steinberg_Vst_NoteExpressionTypeIDs_kInvalidTypeID;
        break;
    }
  }
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_INoteExpressionPhysicalUIMappingVtbl* physicalMappingVtbl() {
  static Steinberg_Vst_INoteExpressionPhysicalUIMappingVtbl v = {
      physicalMappingQueryInterface, physicalMappingAddRef, physicalMappingRelease,
      physicalMappingGet,
  };
  return &v;
}

// ── IMidiMapping ─────────────────────────────────────────────────────────────

static Steinberg_tresult SMTG_STDMETHODCALLTYPE midiMappingGetAssignment(
    void*, Steinberg_int32 busIndex, Steinberg_int16 channel,
    Steinberg_Vst_CtrlNumber midiControllerNumber, Steinberg_Vst_ParamID* id) {
  if (!id) return Steinberg_kInvalidArgument;
  // One event bus, sixteen channels, the controllers VST3 defines. Anything
  // outside that is answered honestly with "no assignment" rather than with a
  // parameter id that would then never behave.
  if (busIndex != 0 || channel < 0 || channel >= kMidiChannels) return Steinberg_kResultFalse;
  if (midiControllerNumber < 0 || midiControllerNumber > kMidiProgramSlot)
    return Steinberg_kResultFalse;
  *id = midiCcParamId((int) channel, (int) midiControllerNumber);
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_IMidiMappingVtbl* midiMappingVtbl() {
  static Steinberg_Vst_IMidiMappingVtbl v = {
      midiMappingQueryInterface, midiMappingAddRef, midiMappingRelease,
      midiMappingGetAssignment,
  };
  return &v;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE controllerSetComponentHandler(
    void* self, Steinberg_Vst_IComponentHandler* handler) {
  keepHandler(ownerOfController(self), handler);
  return Steinberg_kResultOk;
}

Steinberg_IPlugView* SMTG_STDMETHODCALLTYPE controllerCreateView(void* self,
                                                                 Steinberg_FIDString name);

// ── The class factory ────────────────────────────────────────────────────────

inline Steinberg_Vst_IComponentVtbl& componentVtbl() {
  static Steinberg_Vst_IComponentVtbl v = {
      componentQueryInterface, componentAddRef, componentRelease,
      componentInitialize, componentTerminate, componentGetControllerClassId,
      componentSetIoMode, componentGetBusCount, componentGetBusInfo,
      componentGetRoutingInfo, componentActivateBus, componentSetActive,
      componentSetState, componentGetState,
  };
  return v;
}

inline Steinberg_Vst_IAudioProcessorVtbl& processorVtbl() {
  static Steinberg_Vst_IAudioProcessorVtbl v = {
      processorQueryInterface, processorAddRef, processorRelease,
      processorSetBusArrangements, processorGetBusArrangement, processorCanProcessSampleSize,
      processorGetLatencySamples, processorSetupProcessing, processorSetProcessing,
      processorProcess, processorGetTailSamples,
  };
  return v;
}

inline Steinberg_Vst_IEditControllerVtbl& controllerVtbl() {
  static Steinberg_Vst_IEditControllerVtbl v = {
      controllerQueryInterface, controllerAddRef, controllerRelease,
      controllerInitialize, controllerTerminate, controllerSetComponentState,
      controllerSetState, controllerGetState, controllerGetParameterCount,
      controllerGetParameterInfo, controllerGetParamStringByValue,
      controllerGetParamValueByString, controllerNormalizedParamToPlain,
      controllerPlainParamToNormalized, controllerGetParamNormalized,
      controllerSetParamNormalized, controllerSetComponentHandler, controllerCreateView,
  };
  return v;
}

inline Plugin* createPlugin() {
  Plugin* plugin = clapwrap::makeInBlock<Plugin>();
  if (!plugin) return nullptr;
  plugin->component.lpVtbl = &componentVtbl();
  plugin->component.owner = plugin;
  plugin->processor.lpVtbl = &processorVtbl();
  plugin->processor.owner = plugin;
  plugin->controller.lpVtbl = &controllerVtbl();
  plugin->controller.owner = plugin;
  plugin->units.lpVtbl = unitsVtbl();
  plugin->units.owner = plugin;
  plugin->midiMapping.lpVtbl = midiMappingVtbl();
  plugin->midiMapping.owner = plugin;
  plugin->noteExpression.lpVtbl = noteExpressionVtbl();
  plugin->noteExpression.owner = plugin;
  plugin->physicalMapping.lpVtbl = physicalMappingVtbl();
  plugin->physicalMapping.owner = plugin;
  plugin->contextRequirements.lpVtbl = contextReqVtbl();
  plugin->contextRequirements.owner = plugin;
  plugin->infoListener.lpVtbl = infoListenerVtbl();
  plugin->infoListener.owner = plugin;
  for (int i = 0; i < SONORE_NUM_PARAMS && i < kDesc.numParams; ++i)
    plugin->shared.params[i] = kDesc.params[i].defaultValue;
  // A preset loaded from the editor reaches the host through IComponentHandler,
  // not through the clap host the shared instance would otherwise look for.
  plugin->shared.formatContext = plugin;
  plugin->shared.onOwnStateLoad = [](void* context) { announceOwnStateLoad(static_cast<Plugin*>(context)); };
  plugin->shared.onParamsReplaced = [](void* context) { static_cast<Plugin*>(context)->editsReplaced(); };
  return plugin;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewRemoved(void* self);

inline void destroyPlugin(Plugin* self) {
  // A view can outlive the plugin's last reference; cut its back-pointer rather
  // than leaving it to call into freed memory. An editor cannot: what it is
  // drawn with is in here, and so is the socket a Linux host watches for it.
  if (self->view) {
    if (self->view->attached) viewRemoved(&self->view->iface);
    self->view->plugin = nullptr;
  }
  self->~Plugin();
  ::sonore::detail::freeAlignedBlock(self);
}

} // namespace vst3
} // namespace sonore

// ─────────────────────────────────────────────────────────────────────────────
// The editor view, the class factory, and the module entry points.
// ─────────────────────────────────────────────────────────────────────────────

namespace sonore {
namespace vst3 {

/** Which platform handle this build embeds into. */
inline Steinberg_FIDString nativePlatformType() {
#if defined(_WIN32)
  return Steinberg_kPlatformTypeHWND;
#elif defined(__APPLE__)
  return Steinberg_kPlatformTypeNSView;
#else
  return Steinberg_kPlatformTypeX11EmbedWindowID;
#endif
}

inline View* ownerOfView(void* p) { return ((ViewIface*) p)->owner; }

void destroyView(View* view);

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewQueryInterface(void* self,
                                                                   const Steinberg_TUID iid,
                                                                   void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  View* view = ownerOfView(self);
  if (sameUid(iid, Steinberg_FUnknown_iid) || sameUid(iid, Steinberg_IPlugView_iid)) {
    *obj = &view->iface;
    ++view->refs;
    return Steinberg_kResultOk;
  }
  if (sameUid(iid, Steinberg_IPlugViewContentScaleSupport_iid)) {
    *obj = &view->scaleIface;
    ++view->refs;
    return Steinberg_kResultOk;
  }
  if (sameUid(iid, Steinberg_Vst_IParameterFinder_iid)) {
    *obj = &view->finderIface;
    ++view->refs;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}

static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewAddRef(void* self) {
  return ++ownerOfView(self)->refs;
}

static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewRelease(void* self) {
  View* view = ownerOfView(self);
  Steinberg_uint32 n = --view->refs;
  if (view->attached && n > 0 && n == view->loopRefs) {
    // Let go of without a removed(). What the run loop holds it holds until we
    // ask for it back, so waiting for zero was waiting for ever: an editor
    // nobody has, still drawn, on a socket still watched. Held meanwhile, for
    // the loop's own letting go comes back through here.
    ++view->refs;
    viewRemoved(&view->iface);
    n = --view->refs;
  }
  if (n == 0) destroyView(view);
  return n;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewIsPlatformTypeSupported(
    void*, Steinberg_FIDString type) {
  return (type && std::strcmp(type, nativePlatformType()) == 0) ? Steinberg_kResultTrue
                                                                : Steinberg_kResultFalse;
}

/**
 * Ask the host to show ITS menu for one parameter.
 *
 * MIDI learn, "remove automation", "show automation lane" -- a plugin cannot
 * offer any of them, and the host cannot offer them if the plugin swallows the
 * right-click. So the click is handed straight back.
 *
 * VST3 spells this as an extra interface on the handler the host already gave
 * us: IComponentHandler3 builds a menu for a parameter, already populated with
 * the host's own items, and the plugin pops it up. A host that does not
 * implement it -- which is legal and common in older ones -- leaves the
 * right-click doing exactly what it did before.
 *
 * The menu is a COM object we now own: created here, popped up, released here.
 * Leaking one leaks a window as well as memory.
 */
inline bool showHostContextMenu(Plugin* plugin, int paramIndex, int x, int y) {
  if (!plugin || !plugin->handler || !plugin->view) return false;
  if (paramIndex < 0 || paramIndex >= SONORE_NUM_PARAMS) return false;

  Steinberg_Vst_IComponentHandler3* h3 = nullptr;
  if (plugin->handler->lpVtbl->queryInterface(plugin->handler,
                                              Steinberg_Vst_IComponentHandler3_iid,
                                              (void**) &h3) != Steinberg_kResultOk ||
      !h3)
    return false;

  const Steinberg_Vst_ParamID id = (Steinberg_Vst_ParamID) paramIndex;
  Steinberg_Vst_IContextMenu* menu =
      h3->lpVtbl->createContextMenu(h3, (struct Steinberg_IPlugView*) &plugin->view->iface, &id);
  h3->lpVtbl->release(h3);
  if (!menu) return false;

  const Steinberg_tresult shown = menu->lpVtbl->popup(menu, (Steinberg_UCoord) x,
                                                      (Steinberg_UCoord) y);
  menu->lpVtbl->release(menu);
  return shown == Steinberg_kResultOk;
}

/**
 * [main-thread] Show a native file browser and tell everyone what came back.
 *
 * The DSP first, then the page: the page usually reacts by showing the
 * filename, and showing it before the DSP has accepted the file puts a name
 * on screen for a sample that is not loaded yet.
 */
inline void chooseFileForPage(Plugin* plugin, const BridgeMessage& message) {
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
  std::string path;
  if (!clapwrap::fileForPage(plugin->shared, message, &path)) return;

  clapwrap::sendFile(plugin->shared.dsp, message.purpose.c_str(), path.c_str());
  plugin->shared.uiStateDirty = true; // the DSP may have taken a file

  // A file the plugin loaded is exactly the change no host can see: it moved
  // no parameter and called nothing. Without this the DAW closes without
  // offering to save, and the user loses the sample they just picked.
  if (!path.empty()) {
    // THIS wrapper's flag -- the one markDirtyIfNeeded reads. It used to set
    // plugin->shared.stateDirty, the CLAP instance's, which nothing in VST3
    // reads: the call below then found nothing to do, and a sample picked in
    // a VST3 was lost when the DAW closed without asking to save.
    plugin->stateDirty = true;
    markDirtyIfNeeded(plugin);
  }

  plugin->shared.webview.eval(fileAnswerScript(message.purpose, path));
#else
  (void) plugin;
  (void) message;
#endif
}

/**
 * A message from the page. Unlike CLAP (where the plugin emits parameter
 * events from the audio thread), VST3 requires the host to be told through
 * IComponentHandler on THIS (main) thread. So an edit goes two ways at once:
 * to the host for automation and undo, and into the lock-free queue for the
 * DSP. Sending only one of the two is how a knob either moves the sound
 * without being recorded, or gets recorded without being heard.
 */
inline void viewOnMessage(Plugin* plugin, const BridgeMessage& message) {
  if (!plugin) return;
  // Nothing an interface may not write: out of range, or a parameter the
  // plugin REPORTS (readOnly). See uiMayWrite.
  if ((message.kind == BridgeMessage::Kind::Set || message.kind == BridgeMessage::Kind::GestureBegin ||
       message.kind == BridgeMessage::Kind::GestureEnd) &&
      !uiMayWrite(kDesc, message.index))
    return;
  UiEventQueue::Event e;
  switch (message.kind) {
    case BridgeMessage::Kind::Ready:
      clapwrap::pageReady(&plugin->shared);
      return;
    case BridgeMessage::Kind::Activate:
      clapwrap::activateFromPage(&plugin->shared, message.text);
      return;
    case BridgeMessage::Kind::Spectrum:
      clapwrap::pageWantsSpectrum(&plugin->shared, message);
      return;
    case BridgeMessage::Kind::UserPreset:
      clapwrap::userPresetFromPage(&plugin->shared, message);
      return;
    case BridgeMessage::Kind::CaptureKeys:
      // Straight onto the webview. Nothing crosses to audio: this decides who
      // receives a keystroke, which is a question only the UI thread has.
      plugin->shared.webview.captureKeys = message.value >= 0.5;
      return;
    case BridgeMessage::Kind::ChooseFile:
      chooseFileForPage(plugin, message);
      return;
    case BridgeMessage::Kind::ContextMenu:
      // Straight through on this thread. The host's menu is modal, and the
      // only other place this could go is the audio callback.
      // The page counts in its own pixels and the host in the window's: above
      // 100% the menu opened up and to the left of the click.
      if (const View* view = plugin->view)
        showHostContextMenu(plugin, message.index, (int) ((float) message.x * view->contentScale),
                            (int) ((float) message.y * view->contentScale));
      return;
    case BridgeMessage::Kind::Set: {
      if (message.index < 0 || message.index >= SONORE_NUM_PARAMS) return;
      const ParamInfo& p = kDesc.params[message.index];
      const float plain = clampToRange(p, (float) message.value);
      e.kind = UiEventQueue::Event::Kind::ParamSet;
      e.index = message.index;
      e.value = plain;
      // Written HERE as well as queued, as the native editor's host does.
      // Only uiEcho was, so the next 33 ms tick saw uiEcho differ from params
      // and pushed the OLD value back to the page (the knob flickered back),
      // and with processing suspended -- a deactivated plugin, a host that
      // stops silent tracks -- it stayed back, and getParamNormalized and
      // getState went on reporting the old value.
      plugin->shared.params[message.index] = plain;
      plugin->shared.uiEcho[message.index] = plain;
      plugin->tellHostEdit(message.index, toNormalised(p, plain));
      break;
    }
    case BridgeMessage::Kind::GestureBegin:
    case BridgeMessage::Kind::GestureEnd: {
      if (message.index < 0 || message.index >= SONORE_NUM_PARAMS) return;
      // Gestures are what let a host fold a whole drag into one undo step and
      // override automation playback while the mouse is down.
      if (plugin->handler) {
        const auto id = (Steinberg_Vst_ParamID) message.index;
        if (message.kind == BridgeMessage::Kind::GestureBegin)
          plugin->handler->lpVtbl->beginEdit(plugin->handler, id);
        else
          plugin->handler->lpVtbl->endEdit(plugin->handler, id);
      }
      return; // nothing for the DSP to do
    }
    case BridgeMessage::Kind::LoadPreset:
      // Through the state path, as the CLAP page and the preset bar load one
      // (clapwrap::loadPresetByIndex): the whole set in one step, so a block
      // runs on all of the preset or none of it; the preset becomes the
      // current program and the selection; and the host is told it was a
      // LOAD -- announceOwnStateLoad's kParamValuesChanged, setDirty and the
      // latency -- for which it re-reads the values and records nothing.
      // This told it through beginEdit, performEdit and endEdit for every
      // parameter and then the program, which a host with automation in
      // write, latch or touch mode records: a point on every parameter's
      // lane for choosing a preset, the burst CLAP's rescan and this format's
      // own preset bar exist to avoid. Bounded as every factory load is
      // (clapwrap::factoryPresetValues).
      clapwrap::loadPresetByIndex(&plugin->shared, message.index);
      return;
    case BridgeMessage::Kind::NoteOn:
      if (message.note < 0 || message.note > 127) return;
      e.kind = UiEventQueue::Event::Kind::NoteOn;
      e.index = message.note;
      e.value = (float) (message.velocity < 1 ? 1 : (message.velocity > 127 ? 127 : message.velocity));
      break;
    case BridgeMessage::Kind::NoteOff:
      if (message.note < 0 || message.note > 127) return;
      e.kind = UiEventQueue::Event::Kind::NoteOff;
      e.index = message.note;
      break;
    case BridgeMessage::Kind::Midi:
      if (!midiEvent(message, &e)) return;
      break;
    default:
      return;
  }
  plugin->shared.uiEvents.push(e);
}

/** The ~30 Hz editor clock: push whatever the page does not know yet. */
inline void viewTick(Plugin* plugin) {
  if (!plugin) return;
  tellHostWhatMoved(plugin);
  // The native editor runs its own clock and pulls its own values; there is
  // no page to push a script into.
  if (plugin->shared.guiIsNative) {
    plugin->shared.nativeEditor.tick();
    return;
  }
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
  if (!plugin->shared.webview.ready()) return;
  plugin->shared.webview.eval(clapwrap::uiTickScript(plugin->shared));
#endif
}

/**
 * The user dragged an edge. Ask the host, through the frame it gave us.
 *
 * IPlugFrame::resizeView is VST3's half of CLAP's request_resize, and it has
 * the same rule behind it: the host owns the window, so a view resizes by
 * asking. A host that never called setFrame has given no way to ask, and the
 * drag does nothing -- honest, and not a failure to report.
 *
 * resizeView calls BACK into onSize before it returns, which is where the size
 * is actually applied. Nothing is written here for that reason: a wrapper that
 * set the size itself and then let the callback set it again would have two
 * sources for one number.
 */
static void requestViewResize(View* view, int width, int height) {
  if (!view || !view->frame) return;
  uint32_t w = width > 0 ? (uint32_t) width : 1u;
  uint32_t h = height > 0 ? (uint32_t) height : 1u;
  clapwrap::clampEditorSize(&w, &h);
  Steinberg_ViewRect rect{};
  rect.right = (Steinberg_int32) scaled(w, view->contentScale);
  rect.bottom = (Steinberg_int32) scaled(h, view->contentScale);
  view->frame->lpVtbl->resizeView(view->frame, (Steinberg_IPlugView*) &view->iface, &rect);
}

/**
 * The CLAP-side editor host, with the parts only VST3 can answer replaced.
 *
 * makeEditorHost is shared because parameters, gestures and notes are the same
 * job in both formats. The context menu is not: it goes through
 * IComponentHandler3 here and clap_host_context_menu there, and the shared
 * version would quietly do nothing in a VST3 -- Instance::host is a clap_host_t
 * and there isn't one.
 */
static gfx::EditorHost makeVst3EditorHost(Plugin* plugin) {
  gfx::EditorHost host = clapwrap::makeEditorHost(&plugin->shared);
  host.showContextMenu = [plugin](int index, int x, int y) {
    // The editor works in LOGICAL pixels and the menu is placed in the view's
    // own coordinates, which carry the content scale -- the conversion the
    // CLAP side has always made and this one did not, so at 150% the host's
    // menu opened two thirds of the way to where the user clicked.
    const float s = plugin->view && plugin->view->contentScale > 0.0f
                        ? plugin->view->contentScale
                        : 1.0f;
    showHostContextMenu(plugin, index, (int) ((float) x * s), (int) ((float) y * s));
  };

  // The edits, to the HOST and not only to the DSP. The shared versions just
  // queue them for the audio thread, which is the whole job in CLAP: the
  // audio thread reports each one back as a param event, and that is how a
  // CLAP host hears about it. VST3 has no such path. An edit the host is not
  // told through IComponentHandler records no automation, makes no undo
  // step, never marks the project changed, and is overwritten by the next
  // automation read -- which is what every knob on the native editor did,
  // since only the webview's page (viewOnMessage) ever called performEdit.
  // Here on the main thread, where the editor calls these and where
  // IComponentHandler expects to be called.
  host.setParameter = [plugin, queue = host.setParameter](int index, float plain) {
    queue(index, plain);
    if (!uiMayWrite(kDesc, index) || !plugin->handler) return;
    const ParamInfo& p = kDesc.params[index];
    plugin->tellHostEdit(index, toNormalised(p, clampToRange(p, plain)));
  };
  host.beginGesture = [plugin, queue = host.beginGesture](int index) {
    queue(index);
    if (!uiMayWrite(kDesc, index) || !plugin->handler) return;
    plugin->handler->lpVtbl->beginEdit(plugin->handler, (Steinberg_Vst_ParamID) index);
  };
  host.endGesture = [plugin, queue = host.endGesture](int index) {
    queue(index);
    if (!uiMayWrite(kDesc, index) || !plugin->handler) return;
    plugin->handler->lpVtbl->endEdit(plugin->handler, (Steinberg_Vst_ParamID) index);
  };
  return host;
}

/** What a native editor needs told before it opens, at both call sites. */
static void prepareNativeEditor(View* view, Plugin* plugin) {
  plugin->shared.nativeEditor.setResizeLimits(kDesc.editorLimits);
  plugin->shared.nativeEditor.onClock = [plugin] { tellHostWhatMoved(plugin); };
  plugin->shared.nativeEditor.onRequestResize = [view](int w, int h) {
    requestViewResize(view, w, h);
  };
  plugin->shared.nativeEditor.setContentFactory(clapwrap::customEditorFactory(plugin->shared.dsp));
}

// ── Driving the editor on Linux ──────────────────────────────────────────────
//
// X11 calls nobody: the host owns the loop. VST3's answer is IRunLoop, which a
// plugin asks the FRAME for, and it is what registerEditorPump asks a CLAP host
// for in two pieces. The socket brings input when it happens; the timer brings
// the time, without which nothing moves until the mouse does.

/** Gives back whatever startEditorPump took. Safe when it took nothing. */
static void stopEditorPump(View* view) {
  Steinberg_Linux_IRunLoop* loop = view->runLoop;
  if (!loop) return;
  view->runLoop = nullptr;
  if (view->watchingSocket)
    loop->lpVtbl->unregisterEventHandler(loop, (Steinberg_Linux_IEventHandler*) &view->eventIface);
  if (view->timing)
    loop->lpVtbl->unregisterTimer(loop, (Steinberg_Linux_ITimerHandler*) &view->timerIface);
  view->watchingSocket = view->timing = false;
  loop->lpVtbl->release(loop);
}

/** Finds the host's loop and asks it for the time. False when it has none; a loop
 *  that would not give a timer is found all the same. */
static bool startEditorTimer(View* view, Steinberg_Linux_TimerInterval periodMs) {
  if (!view->frame) return false;
  Steinberg_Linux_IRunLoop* loop = nullptr;
  if (view->frame->lpVtbl->queryInterface(view->frame, Steinberg_Linux_IRunLoop_iid,
                                          (void**) &loop) != Steinberg_kResultOk ||
      !loop)
    return false;
  view->runLoop = loop;
  view->timing = loop->lpVtbl->registerTimer(
                     loop, (Steinberg_Linux_ITimerHandler*) &view->timerIface, periodMs) ==
                 Steinberg_kResultOk;
  return true;
}

/** Whether anything will drive the editor. True on Windows and macOS, where the
 *  system does. */
static bool startEditorPump(View* view) {
  const int fd = view->plugin->shared.nativeEditor.connectionFd();
  if (fd < 0) return true;
  if (!startEditorTimer(view, 33)) return false;
  Steinberg_Linux_IRunLoop* loop = view->runLoop;
  view->watchingSocket = loop->lpVtbl->registerEventHandler(
                             loop, (Steinberg_Linux_IEventHandler*) &view->eventIface, fd) ==
                         Steinberg_kResultOk;
  if (view->timing || view->watchingSocket) return true;
  stopEditorPump(view);
  return false;
}

/**
 * Open the native editor in the host's window.
 *
 * LOGICAL size, with the scale applied SEPARATELY -- the native editor lays its
 * component tree out in logical units, exactly as the CLAP side does in
 * guiSetParent. Handing it the device size (scaled) laid the tree out in device
 * pixels: at 200% the controls stayed the same pixel count, i.e. half their
 * physical size, and the window was right while the interface was tiny.
 * view->width IS logical.
 */
static bool openNativeEditor(View* view, void* parent) {
  Plugin* plugin = view->plugin;
  // BEFORE open: the border is built there and reads the limits then.
  prepareNativeEditor(view, plugin);
  if (!gfx::NativeEditor::isAvailable() ||
      !plugin->shared.nativeEditor.open(parent, kDesc.params, (int) kDesc.numParams,
                                        makeVst3EditorHost(plugin), (int) view->width,
                                        (int) view->height))
    return false;
  // Also when the host has said nothing, or 1: getSize() told it a size at
  // that scale, and the peer opens at the screen's own. On a 150% screen the
  // editor was drawn half as big again as the window it was given, and the
  // right and the bottom of it cut off.
  plugin->shared.nativeEditor.setScale(view->contentScale);
  plugin->shared.guiIsNative = true;
  if (!startEditorPump(view)) {
    // Nothing will ever call it. No editor is a thing a host can report; a
    // picture that ignores the mouse is not.
    plugin->shared.nativeEditor.close();
    plugin->shared.guiIsNative = false;
    return false;
  }
  view->attached = true;
  return true;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewAttached(void* self, void* parent,
                                                             Steinberg_FIDString type) {
  View* view = ownerOfView(self);
  if (!view->plugin || !parent) return Steinberg_kResultFalse;
  if (!type || std::strcmp(type, nativePlatformType()) != 0) return Steinberg_kResultFalse;
  Plugin* plugin = view->plugin;
  // Moved to another window without being taken out of the first. What it asked
  // the host's loop for is for the editor that is about to go.
  if (view->attached) viewRemoved(self);
  clapwrap::editorOpening();
  plugin->shared.uiEchoValid = false;

  // The same choice the CLAP side makes, from the same function, so one
  // plugin does not open a native editor in one host and a web one in
  // another. VST3 sizes its window in device pixels exactly as CLAP does.
  const EditorChoice choice = clapwrap::editorChoice();
  if (choice.backend == EditorBackend::None) return Steinberg_kResultFalse;
  plugin->shared.guiIsNative = choice.backend == EditorBackend::Native;
  if (plugin->shared.guiIsNative)
    return openNativeEditor(view, parent) ? Steinberg_kResultOk : Steinberg_kResultFalse;
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
  plugin->shared.webview.onMessage = [plugin](const BridgeMessage& m) { viewOnMessage(plugin, m); };
  plugin->shared.webview.onTick = [plugin]() { viewTick(plugin); };
#if defined(_WIN32)
  // The window is made in DEVICE pixels. The page is laid out in logical ones
  // and the webview draws each as `contentScale` device pixels, so a window
  // built at the logical size shows the top-left corner of a correctly drawn
  // page and nothing else.
  plugin->shared.webview.setScale(view->contentScale);
  const bool ok = plugin->shared.webview.create(
      (HWND) parent, scaled(view->width, view->contentScale),
      scaled(view->height, view->contentScale), clapwrap::uiHtml(),
      clapwrap::bridgeScriptFor(plugin->shared), kDesc.id);
#elif defined(__APPLE__)
  const bool ok = plugin->shared.webview.create(parent, view->width, view->height,
                                                clapwrap::uiHtml(),
                                                clapwrap::bridgeScriptFor(plugin->shared), kDesc.id);
#else
  // X11EmbedWindowID hands the window id THROUGH the pointer, not as one.
  // In device pixels, as on Windows, and the page is told what one is worth.
  plugin->shared.webview.setScale(view->contentScale);
  const bool ok = plugin->shared.webview.create(
      (unsigned long) (uintptr_t) parent, scaled(view->width, view->contentScale),
      scaled(view->height, view->contentScale), clapwrap::uiHtml(),
      clapwrap::bridgeScriptFor(plugin->shared), kDesc.id);
#endif
  if (!ok) {
    // The webview did not start -- no WebView2 runtime, no WebKitGTK. The
    // native editor needs neither, so the plugin loses its designed face and
    // keeps every control rather than the other way round. Same fallback as
    // the CLAP side, for the same reason.
    return openNativeEditor(view, parent) ? Steinberg_kResultOk : Steinberg_kResultFalse;
  }
#if defined(__linux__)
  // Turned by the host where the host does not run GTK. One without a loop to
  // give has to be one that does.
  startEditorTimer(view, 16);
#endif
  plugin->shared.webview.setVisible(true);
  view->attached = true;
  return Steinberg_kResultOk;
#else
  return Steinberg_kResultFalse;
#endif
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewRemoved(void* self) {
  View* view = ownerOfView(self);
  stopEditorPump(view); // while the socket it is watching is still open
  if (view->plugin) {
    // Both, unconditionally: guiIsNative says which one was opened, and the
    // webview fallback above changes that answer after the fact.
    view->plugin->shared.nativeEditor.close();
    // The resize callback captured THIS view, and the editor outlives it --
    // it lives on the shared state, the view does not. close() destroys the
    // border so nothing can currently reach a stale pointer, but a callback
    // that merely happens to be unreachable is one bug away from being called.
    // Cleared where the view goes, which is the only place that knows.
    view->plugin->shared.nativeEditor.onRequestResize = nullptr;
    view->plugin->shared.guiIsNative = false;
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
    view->plugin->shared.webview.destroy();
#endif
  }
  view->attached = false;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewOnWheel(void*, float) {
  return Steinberg_kResultFalse; // the page handles its own input
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewOnKeyDown(void*, Steinberg_char16,
                                                              Steinberg_int16, Steinberg_int16) {
  return Steinberg_kResultFalse;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewOnKeyUp(void*, Steinberg_char16,
                                                            Steinberg_int16, Steinberg_int16) {
  return Steinberg_kResultFalse;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewOnFocus(void*, Steinberg_TBool) {
  return Steinberg_kResultOk;
}

/**
 * What the host is told the editor needs, in PHYSICAL pixels.
 *
 * The distinction only exists on a scaled display, and there it is the whole
 * story. The layout is 620x300 CSS pixels whatever the monitor does; at 200%
 * the webview draws each of those as two device pixels, so the window has to
 * be 1240x600 or the page is drawn correctly into a hole half its size and
 * the right-hand third of the plugin is simply missing.
 *
 * A host that was never told a scale leaves this at 1 and nothing changes,
 * which is every 100% display and every host that does not ask.
 */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewGetSize(void* self,
                                                            Steinberg_ViewRect* size) {
  if (!size) return Steinberg_kInvalidArgument;
  View* view = ownerOfView(self);
  size->left = 0;
  size->top = 0;
  size->right = (Steinberg_int32) scaled(view->width, view->contentScale);
  size->bottom = (Steinberg_int32) scaled(view->height, view->contentScale);
  return Steinberg_kResultOk;
}

/**
 * The host telling the plugin what a logical pixel is worth here.
 *
 * VST3 makes this a separate interface a view MAY implement, and not
 * implementing it is a legitimate answer meaning "I am not DPI aware" -- at
 * which point a host is entitled to scale the window itself and hand back a
 * blurry bitmap. Saying yes and doing the arithmetic is the difference
 * between a crisp editor and a soft one on the majority of Windows laptops,
 * which ship at 125% or 150%.
 */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewSetContentScaleFactor(void* self,
                                                                          float factor) {
  View* view = ownerOfView(self);
#if defined(__APPLE__)
  // Here a window is measured in points and the system draws it at the
  // screen's own scale: taken, the factor made the editor twice its size.
  (void) view;
  (void) factor;
  return Steinberg_kResultFalse;
#else
  // A zero or negative scale is not a value to clamp quietly -- it is a host
  // asking for something that cannot be drawn, and the honest answer is no.
  if (!(factor > 0.0f) || factor > 8.0f) return Steinberg_kInvalidArgument;
  if (view->contentScale == factor) return Steinberg_kResultOk;
  view->contentScale = factor;

  // Already on screen: the window has to change size NOW, and the host has to
  // be told or its frame keeps the old one. A scale change arriving after
  // attach is what happens when a user drags a plugin window between two
  // monitors with different scaling, which is a thing people do constantly.
  if (view->attached && view->plugin) {
    if (view->plugin->shared.guiIsNative) {
      // The scale, not a pre-multiplied device size. setScale re-lays-out at
      // the new scale keeping the logical size; setSize(device) would lay the
      // tree out in device pixels -- the half-size-controls bug again.
      view->plugin->shared.nativeEditor.setScale(factor);
    } else {
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
      view->plugin->shared.webview.setScale(factor); // WebView2 would ask the screen, and GTK nobody
      view->plugin->shared.webview.setSize(scaled(view->width, factor),
                                           scaled(view->height, factor));
#endif
    }
    if (view->frame) {
      Steinberg_ViewRect rect{};
      rect.right = (Steinberg_int32) scaled(view->width, factor);
      rect.bottom = (Steinberg_int32) scaled(view->height, factor);
      view->frame->lpVtbl->resizeView(view->frame, (Steinberg_IPlugView*) &view->iface, &rect);
    }
  }
  return Steinberg_kResultOk;
#endif
}


static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewOnSize(void* self,
                                                           Steinberg_ViewRect* newSize) {
  if (!newSize) return Steinberg_kInvalidArgument;
  View* view = ownerOfView(self);
  const Steinberg_int32 w = newSize->right - newSize->left;
  const Steinberg_int32 h = newSize->bottom - newSize->top;
  if (w <= 0 || h <= 0) return Steinberg_kInvalidArgument;
  // The host's rect is in DEVICE pixels (that is what viewGetSize returns);
  // view->width and shared.guiWidth are LOGICAL. Convert before storing, or the
  // logical field fills with device values and viewGetSize re-scales them --
  // the editor doubles on every host round-trip at any non-1 scale, and the
  // inflated value is written into the shared state and the v5 state blob,
  // infecting saved sessions and the next editor of every format. A host may
  // resize without asking checkSizeConstraint first, so the clamp lands here.
  const double sc = view->contentScale > 0.0f ? (double) view->contentScale : 1.0;
  uint32_t cw = (uint32_t) ((double) w / sc + 0.5);
  uint32_t ch = (uint32_t) ((double) h / sc + 0.5);
  clapwrap::clampEditorSize(&cw, &ch); // logical bounds
  view->width = cw;
  view->height = ch;
  if (view->plugin) {
    // The LOGICAL size on the shared state, so the next editor -- in ANY
    // format -- reopens where the user left this one, at the right size.
    view->plugin->shared.guiWidth = view->width;
    view->plugin->shared.guiHeight = view->height;
    if (view->plugin->shared.guiIsNative) {
      view->plugin->shared.nativeEditor.setSize((int) view->width, (int) view->height);
    } else {
#if defined(SONORE_HAS_WEBVIEW_BACKEND)
      view->plugin->shared.webview.setSize(scaled(view->width, view->contentScale),
                                           scaled(view->height, view->contentScale));
#endif
    }
  }
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewSetFrame(void* self,
                                                             Steinberg_IPlugFrame* frame) {
  // Kept now, where it used to be discarded. The page never asks for a resize
  // of its own -- HTML reflows to whatever it is given -- but a SCALE CHANGE
  // does need one: dragging a plugin window to a monitor at a different DPI
  // changes how many device pixels the same layout needs, and the host has to
  // be told or its window keeps the old size around a correctly drawn page.
  ownerOfView(self)->frame = frame;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewCanResize(void*) {
  // Answered from the descriptor rather than always yes. A host that is told
  // a fixed-size view can be resized draws a grip, lets the user drag it, and
  // then shows them a window whose contents do not follow -- which reads as a
  // broken plugin rather than as a fixed one.
  return (kDesc.editorLimits.resizableHorizontally || kDesc.editorLimits.resizableVertically)
             ? Steinberg_kResultTrue
             : Steinberg_kResultFalse;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewCheckSizeConstraint(void* self,
                                                                        Steinberg_ViewRect* rect) {
  if (!rect) return Steinberg_kInvalidArgument;
  // The same clamp CLAP's adjust_size uses. It was written out twice with
  // the numbers repeated, which is how the state restore ended up with a
  // third set that disagreed.
  //
  // In LOGICAL units, as onSize clamps: the rect is device pixels and the
  // limits are not. Clamping the device numbers halved the effective limits
  // at 200% -- the maximum allowed half the size, and a drag to the minimum
  // left the host's window smaller than the editor onSize then produced.
  //
  // What comes back is the size onSize will make it: the editor is a whole
  // number of LOGICAL pixels, so at 2x an odd width handed back as asked was
  // agreed to and then given one pixel more.
  View* view = ownerOfView(self);
  const double sc = view && view->contentScale > 0.0f ? (double) view->contentScale : 1.0;
  const Steinberg_int32 askedW = rect->right - rect->left, askedH = rect->bottom - rect->top;
  uint32_t w = (uint32_t) ((double) (askedW > 0 ? askedW : 0) / sc + 0.5);
  uint32_t h = (uint32_t) ((double) (askedH > 0 ? askedH : 0) / sc + 0.5);
  clapwrap::clampEditorSize(&w, &h);
  rect->right = rect->left + (Steinberg_int32) scaled(w, (float) sc);
  rect->bottom = rect->top + (Steinberg_int32) scaled(h, (float) sc);
  return Steinberg_kResultTrue;
}

/** The scale interface's own three FUnknown slots forward to the view, so a
 *  host that releases through this pointer releases the view that owns it. */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewScaleQueryInterface(void* self,
                                                                        const Steinberg_TUID iid,
                                                                        void** obj) {
  auto* iface = (ViewScaleIface*) self;
  return viewQueryInterface(&iface->owner->iface, iid, obj);
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewScaleAddRef(void* self) {
  auto* iface = (ViewScaleIface*) self;
  return ++iface->owner->refs;
}


static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewScaleRelease(void* self);

inline Steinberg_IPlugViewContentScaleSupportVtbl& scaleVtbl() {
  static Steinberg_IPlugViewContentScaleSupportVtbl v = {
      viewScaleQueryInterface, viewScaleAddRef, viewScaleRelease, viewSetContentScaleFactor,
  };
  return v;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewFinderQueryInterface(void* self,
                                                                         const Steinberg_TUID iid,
                                                                         void** obj) {
  return viewQueryInterface(&((ViewFinderIface*) self)->owner->iface, iid, obj);
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewFinderAddRef(void* self) {
  return ++((ViewFinderIface*) self)->owner->refs;
}
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewFinderRelease(void* self) {
  return viewRelease(&((ViewFinderIface*) self)->owner->iface);
}

/** [main-thread] The parameter under the pointer, for a host that lets the user
 *  point at a control: a hardware knob that follows the mouse. A native editor
 *  knows; what a page has where, only the page does, so there the answer is no. */
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewFindParameter(void* self, Steinberg_int32 x,
                                                                  Steinberg_int32 y,
                                                                  Steinberg_Vst_ParamID* id) {
  if (!id) return Steinberg_kInvalidArgument;
  View* view = ((ViewFinderIface*) self)->owner;
  if (!view->attached || !view->plugin || !view->plugin->shared.guiIsNative)
    return Steinberg_kResultFalse;
  gfx::NativeEditor& editor = view->plugin->shared.nativeEditor;
#if defined(__APPLE__)
  const float s = 1.0f; // points, as the layout is
#else
  const float s = editor.scale() > 0.0f ? editor.scale() : 1.0f;
#endif
  const int index = editor.parameterAt((float) x / s, (float) y / s);
  if (index < 0 || index >= (int) kDesc.numParams) return Steinberg_kResultFalse;
  *id = (Steinberg_Vst_ParamID) index;
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_IParameterFinderVtbl& finderVtbl() {
  static Steinberg_Vst_IParameterFinderVtbl v = {
      viewFinderQueryInterface, viewFinderAddRef, viewFinderRelease, viewFindParameter,
  };
  return v;
}

inline Steinberg_IPlugViewVtbl& viewVtbl() {
  static Steinberg_IPlugViewVtbl v = {
      viewQueryInterface, viewAddRef, viewRelease, viewIsPlatformTypeSupported,
      viewAttached, viewRemoved, viewOnWheel, viewOnKeyDown, viewOnKeyUp,
      viewGetSize, viewOnSize, viewOnFocus, viewSetFrame, viewCanResize,
      viewCheckSizeConstraint,
  };
  return v;
}

static Steinberg_uint32 SMTG_STDMETHODCALLTYPE viewScaleRelease(void* self) {
  auto* iface = (ViewScaleIface*) self;
  return viewRelease(&iface->owner->iface);
}

/** The run loop's two objects. Their references are the view's, as the scale
 *  interface's are: a host that holds one holds the thing it calls. */
template <typename Iface>
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE loopIfaceAddRef(void* self) {
  View* view = ((Iface*) self)->owner;
  ++view->loopRefs;
  return viewAddRef(&view->iface);
}
template <typename Iface>
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE loopIfaceRelease(void* self) {
  View* view = ((Iface*) self)->owner;
  --view->loopRefs;
  return viewRelease(&view->iface);
}
template <typename Iface>
static Steinberg_tresult loopIfaceQuery(void* self, const Steinberg_TUID iid,
                                        const Steinberg_TUID own, void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  *obj = nullptr;
  if (!sameUid(iid, own) && !sameUid(iid, Steinberg_FUnknown_iid)) return Steinberg_kNoInterface;
  *obj = self;
  loopIfaceAddRef<Iface>(self);
  return Steinberg_kResultOk;
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewEventQuery(void* self,
                                                               const Steinberg_TUID iid,
                                                               void** obj) {
  return loopIfaceQuery<ViewEventIface>(self, iid, Steinberg_Linux_IEventHandler_iid, obj);
}
static Steinberg_tresult SMTG_STDMETHODCALLTYPE viewTimerQuery(void* self,
                                                               const Steinberg_TUID iid,
                                                               void** obj) {
  return loopIfaceQuery<ViewTimerIface>(self, iid, Steinberg_Linux_ITimerHandler_iid, obj);
}

static void SMTG_STDMETHODCALLTYPE viewOnSocket(void* self, Steinberg_Linux_FileDescriptor) {
  View* view = ((ViewEventIface*) self)->owner;
  if (!view->plugin || !view->plugin->shared.guiIsNative) return;
  if (view->timing) view->plugin->shared.nativeEditor.pumpInput();
  else view->plugin->shared.nativeEditor.pumpEvents();
}
static void SMTG_STDMETHODCALLTYPE viewOnTimer(void* self) {
  View* view = ((ViewTimerIface*) self)->owner;
  if (!view->plugin) return;
  if (view->plugin->shared.guiIsNative) view->plugin->shared.nativeEditor.pumpEvents();
#if defined(__linux__) && defined(SONORE_HAS_WEBVIEW_BACKEND)
  else view->plugin->shared.webview.pump();
#endif
}

inline Steinberg_Linux_IEventHandlerVtbl& viewEventVtbl() {
  static Steinberg_Linux_IEventHandlerVtbl v = {
      viewEventQuery, loopIfaceAddRef<ViewEventIface>, loopIfaceRelease<ViewEventIface>,
      viewOnSocket,
  };
  return v;
}
inline Steinberg_Linux_ITimerHandlerVtbl& viewTimerVtbl() {
  static Steinberg_Linux_ITimerHandlerVtbl v = {
      viewTimerQuery, loopIfaceAddRef<ViewTimerIface>, loopIfaceRelease<ViewTimerIface>,
      viewOnTimer,
  };
  return v;
}

inline void destroyView(View* view) {
  // Released while still attached -- a host that skipped removed(). The
  // editor stayed in the host's window with nothing owning it, and its resize
  // callback kept this view, about to be freed. Detached here first, exactly
  // as removed() would have.
  if (view->attached) viewRemoved(&view->iface);
  if (view->plugin && view->plugin->view == view) view->plugin->view = nullptr;
  view->~View();
  std::free(view);
}

Steinberg_IPlugView* SMTG_STDMETHODCALLTYPE controllerCreateView(void* self,
                                                                 Steinberg_FIDString name) {
  if (name && std::strcmp(name, "editor") != 0) return nullptr;
  Plugin* plugin = ownerOfController(self);
  if (plugin->view) { // one editor per instance; hand back the existing one
    ++plugin->view->refs;
    return (Steinberg_IPlugView*) &plugin->view->iface;
  }
  void* memory = std::malloc(sizeof(View));
  if (!memory) return nullptr;
  View* view = new (memory) View();
  view->iface.lpVtbl = &viewVtbl();
  view->iface.owner = view;
  view->scaleIface.lpVtbl = &scaleVtbl();
  view->scaleIface.owner = view;
  view->finderIface.lpVtbl = &finderVtbl();
  view->finderIface.owner = view;
  view->eventIface.lpVtbl = &viewEventVtbl();
  view->eventIface.owner = view;
  view->timerIface.lpVtbl = &viewTimerVtbl();
  view->timerIface.owner = view;
  view->plugin = plugin;
  view->width = plugin->shared.guiWidth;
  view->height = plugin->shared.guiHeight;
  plugin->view = view;
  return (Steinberg_IPlugView*) &view->iface;
}

// ── The class factory ────────────────────────────────────────────────────────

/** The well-known category string every VST3 audio plugin declares. It lives in
 *  the C++ SDK rather than the C header, so it is spelled out here. */
inline const char* audioModuleCategory() { return "Audio Module Class"; }

/** VST3 categorises plugins by a subcategory string; hosts sort their browsers
 *  by it, so an instrument that says "Fx" lands in the wrong folder forever. */
inline const char* subCategories() { return kDesc.isInstrument ? "Instrument|Synth" : "Fx"; }

/** The module's IPluginFactory2, the object GetPluginFactory() hands a host.
 *  One per module, a function-local static built on first use (factory());
 *  it is never freed, so its reference count only keeps a host's bookkeeping
 *  honest. It describes the one class this module has and creates Plugin
 *  instances of it. */
struct Factory {
  Steinberg_IPluginFactory2Vtbl* lpVtbl = nullptr;
  /** Atomic: a host adds and drops references from its audio and UI threads
   *  at once, and a lost update frees an object still in use. */
  std::atomic<Steinberg_uint32> refs{1};
};

inline Factory& factory();

static Steinberg_tresult SMTG_STDMETHODCALLTYPE factoryQueryInterface(void* self,
                                                                      const Steinberg_TUID iid,
                                                                      void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  if (sameUid(iid, Steinberg_FUnknown_iid) || sameUid(iid, Steinberg_IPluginFactory_iid) ||
      sameUid(iid, Steinberg_IPluginFactory2_iid)) {
    *obj = self;
    ++factory().refs;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}

// The factory is a process-wide singleton, so its refcount is bookkeeping the
// host can watch but never a reason to free anything.
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE factoryAddRef(void*) { return ++factory().refs; }
static Steinberg_uint32 SMTG_STDMETHODCALLTYPE factoryRelease(void*) {
  Factory& f = factory();
  // Never below zero, and the check and the decrement as one step.
  Steinberg_uint32 current = f.refs.load();
  while (current > 0 && !f.refs.compare_exchange_weak(current, current - 1)) {
  }
  return current > 0 ? current - 1 : 0;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE factoryGetFactoryInfo(
    void*, Steinberg_PFactoryInfo* info) {
  if (!info) return Steinberg_kInvalidArgument;
  std::memset(info, 0, sizeof(*info));
  copyUtf8(info->vendor, sizeof(info->vendor), kDesc.vendor);
  std::snprintf(info->url, sizeof(info->url), "%s", kDesc.url ? kDesc.url : "");
  std::snprintf(info->email, sizeof(info->email), "%s", "");
  info->flags = 0x10; // kUnicode
  return Steinberg_kResultOk;
}

static Steinberg_int32 SMTG_STDMETHODCALLTYPE factoryCountClasses(void*) { return 1; }

static Steinberg_tresult SMTG_STDMETHODCALLTYPE factoryGetClassInfo(void*, Steinberg_int32 index,
                                                                    Steinberg_PClassInfo* info) {
  if (!info || index != 0) return Steinberg_kInvalidArgument;
  std::memset(info, 0, sizeof(*info));
  std::memcpy(info->cid, componentUid(), sizeof(Steinberg_TUID));
  info->cardinality = 0x7FFFFFFF; // kManyInstances
  std::snprintf(info->category, sizeof(info->category), "%s", audioModuleCategory());
  copyUtf8(info->name, sizeof(info->name), kDesc.name);
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE factoryCreateInstance(void*,
                                                                      Steinberg_FIDString cid,
                                                                      Steinberg_FIDString iid,
                                                                      void** obj) {
  if (!obj || !cid || !iid) return Steinberg_kInvalidArgument;
  *obj = nullptr;
  if (std::memcmp(cid, componentUid(), sizeof(Steinberg_TUID)) != 0) return Steinberg_kNoInterface;
  Plugin* plugin = createPlugin();
  if (!plugin) return Steinberg_kResultFalse;
  // The host asks for one specific interface; queryPlugin adds the reference it
  // hands back, so the extra one from creation is released here.
  void* iface = nullptr;
  const Steinberg_tresult r = queryPlugin(plugin, (const Steinberg_int8*) iid, &iface);
  releasePlugin(plugin);
  if (r != Steinberg_kResultOk) return r;
  *obj = iface;
  return Steinberg_kResultOk;
}

static Steinberg_tresult SMTG_STDMETHODCALLTYPE factoryGetClassInfo2(void*, Steinberg_int32 index,
                                                                     Steinberg_PClassInfo2* info) {
  if (!info || index != 0) return Steinberg_kInvalidArgument;
  std::memset(info, 0, sizeof(*info));
  std::memcpy(info->cid, componentUid(), sizeof(Steinberg_TUID));
  info->cardinality = 0x7FFFFFFF;
  std::snprintf(info->category, sizeof(info->category), "%s", audioModuleCategory());
  copyUtf8(info->name, sizeof(info->name), kDesc.name);
  info->classFlags = 0;
  std::snprintf(info->subCategories, sizeof(info->subCategories), "%s", subCategories());
  copyUtf8(info->vendor, sizeof(info->vendor), kDesc.vendor);
  std::snprintf(info->version, sizeof(info->version), "%s", kDesc.version);
  std::snprintf(info->sdkVersion, sizeof(info->sdkVersion), "%s", "VST 3.7.0");
  return Steinberg_kResultOk;
}

inline Steinberg_IPluginFactory2Vtbl& factoryVtbl() {
  static Steinberg_IPluginFactory2Vtbl v = {
      factoryQueryInterface, factoryAddRef, factoryRelease, factoryGetFactoryInfo,
      factoryCountClasses, factoryGetClassInfo, factoryCreateInstance, factoryGetClassInfo2,
  };
  return v;
}

inline Factory& factory() {
  // Built in place: the atomic count makes Factory non-copyable.
  static Factory f;
  static const bool wired = (f.lpVtbl = &factoryVtbl(), true);
  (void) wired;
  return f;
}

} // namespace vst3
} // namespace sonore

// ── Module entry points ──────────────────────────────────────────────────────
// Every platform wants its own pair of init/exit symbols alongside the factory.
// A missing one is not a soft failure: the host simply refuses to load the
// module, usually without saying why.

#if defined(_WIN32)
#define SONORE_VST3_EXPORT extern "C" __declspec(dllexport)
#else
#define SONORE_VST3_EXPORT extern "C" __attribute__((visibility("default")))
#endif

SONORE_VST3_EXPORT Steinberg_IPluginFactory* GetPluginFactory() {
  sonore::vst3::Factory& f = sonore::vst3::factory();
  return (Steinberg_IPluginFactory*) &f;
}

#if defined(_WIN32)
SONORE_VST3_EXPORT bool InitDll() { return true; }
SONORE_VST3_EXPORT bool ExitDll() { return true; }
#elif defined(__APPLE__)
SONORE_VST3_EXPORT bool bundleEntry(void*) { return true; }
SONORE_VST3_EXPORT bool bundleExit() { return true; }
#else
SONORE_VST3_EXPORT bool ModuleEntry(void*) { return true; }
SONORE_VST3_EXPORT bool ModuleExit() { return true; }
#endif
