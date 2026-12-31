// SPDX-License-Identifier: Apache-2.0
//
// Core Audio's name for a set of speakers, as this SDK's roles.
//
// An AudioChannelLayout says which speaker each channel is, in one of three
// ways: a tag that stands for a whole arrangement, a bitmap in a WAV's order,
// or a list. The tags are the ones to beware of. "5.1" is five of them, that
// differ in where the centre and the subwoofer come, and "7.1" puts the pair
// at the sides before the pair behind, where a WAV has them the other way.
//
// For the Audio Unit wrappers and the system's audio decoder. Main thread or a
// loader's: the expansion of a tag is a call into AudioToolbox.
#pragma once

#if defined(__APPLE__)

#include <AudioToolbox/AudioToolbox.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include "audio.h"

namespace sonore {
namespace apple {

/** The size of a layout that lists no speakers, a tag's or a bitmap's. */
inline constexpr size_t kLayoutHead = offsetof(AudioChannelLayout, mChannelDescriptions);

/** The speaker one of Core Audio's labels means. With a pair of `rear`
 *  surrounds in the layout, its plain surrounds are the ones at the sides. */
inline uint8_t roleOfLabel(UInt32 label, bool rear) {
  switch (label) {
    case 5: return rear ? kChannelSL : kChannelBL;  // LeftSurround
    case 6: return rear ? kChannelSR : kChannelBR;  // RightSurround
    case 33: return kChannelBL;                     // RearSurroundLeft
    case 34: return kChannelBR;                     // RearSurroundRight
    case 42: return kChannelFC;                     // Mono
    case 49: return kChannelTSL;                    // LeftTopMiddle
    case 51: return kChannelTSR;                    // RightTopMiddle
    case 52: return kChannelTBL;                    // LeftTopRear
    case 53: return kChannelTBC;                    // CenterTopRear
    case 54: return kChannelTBR;                    // RightTopRear
    default: return label >= 1 && label <= 18 ? (uint8_t) (label - 1) : (uint8_t) kChannelUnknown;
  }
}

/** How many channels a layout of `size` bytes is for; 0 for one that is not
 *  all there. */
inline uint32_t channelsOfLayout(const AudioChannelLayout* layout, size_t size) {
  if (!layout || size < kLayoutHead) return 0;
  if (layout->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelBitmap) {
    uint32_t n = 0;
    for (UInt32 m = layout->mChannelBitmap; m; m &= m - 1) ++n;
    return n;
  }
  if (layout->mChannelLayoutTag != kAudioChannelLayoutTag_UseChannelDescriptions)
    return layout->mChannelLayoutTag & 0xffffu; // the low half of every tag
  const UInt32 n = layout->mNumberChannelDescriptions;
  return n <= (size - kLayoutHead) / sizeof(AudioChannelDescription) ? n : 0;
}

/**
 * Which speaker each channel of a layout is. Empty when one of them is none
 * this SDK has a name for, or two are the same: half an answer would have a
 * limiter take a centre for a subwoofer.
 */
inline std::vector<uint8_t> rolesOfLayout(const AudioChannelLayout* layout, size_t size) {
  const uint32_t channels = channelsOfLayout(layout, size);
  if (channels == 0) return {};
  std::vector<UInt32> held; // of UInt32s, since that is how a layout is aligned
  if (layout->mChannelLayoutTag != kAudioChannelLayoutTag_UseChannelDescriptions) {
    const bool bits = layout->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelBitmap;
    const UInt32 which = bits ? layout->mChannelBitmap : layout->mChannelLayoutTag;
    const UInt32 property = bits ? kAudioFormatProperty_ChannelLayoutForBitmap : kAudioFormatProperty_ChannelLayoutForTag;
    UInt32 bytes = 0;
    if (AudioFormatGetPropertyInfo(property, (UInt32) sizeof(which), &which, &bytes) != noErr || bytes < kLayoutHead)
      return {};
    held.assign((size_t) bytes / sizeof(UInt32) + 1, 0);
    if (AudioFormatGetProperty(property, (UInt32) sizeof(which), &which, &bytes, held.data()) != noErr) return {};
    // The speakers are listed, and the tag is still the one asked about.
    auto* listed = reinterpret_cast<AudioChannelLayout*>(held.data());
    listed->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
    if (channelsOfLayout(listed, bytes) != channels) return {};
    layout = listed;
  }
  const AudioChannelDescription* speakers = layout->mChannelDescriptions;
  bool rear = false;
  for (uint32_t c = 0; c < channels; ++c)
    rear = rear || speakers[c].mChannelLabel == 33 || speakers[c].mChannelLabel == 34;
  std::vector<uint8_t> roles;
  uint32_t seen = 0;
  for (uint32_t c = 0; c < channels; ++c) {
    const uint8_t role = roleOfLabel(speakers[c].mChannelLabel, rear);
    if (role == kChannelUnknown || (seen & (1u << role)) != 0) return {};
    seen |= 1u << role;
    roles.push_back(role);
  }
  return roles;
}

/** What a Mac means by this many channels when nobody has said: L R C LFE Ls
 *  Rs and its like. 0 for a width with no usual meaning. */
inline UInt32 usualLayoutTag(uint32_t channels) {
  static const UInt32 tags[] = {
      0,
      (100u << 16) | 1, // Mono
      (101u << 16) | 2, // Stereo
      (113u << 16) | 3, // MPEG_3_0_A: L R C
      (108u << 16) | 4, // Quadraphonic: L R Ls Rs
      (117u << 16) | 5, // MPEG_5_0_A: L R C Ls Rs
      (121u << 16) | 6, // MPEG_5_1_A: L R C LFE Ls Rs
      (125u << 16) | 7, // MPEG_6_1_A: L R C LFE Ls Rs Cs
      (128u << 16) | 8, // MPEG_7_1_C: L R C LFE Ls Rs Rls Rrs
  };
  return channels < sizeof(tags) / sizeof(tags[0]) ? tags[channels] : 0;
}

/** The speakers of usualLayoutTag(). */
inline std::vector<uint8_t> usualRoles(uint32_t channels) {
  AudioChannelLayout layout{};
  layout.mChannelLayoutTag = usualLayoutTag(channels);
  return layout.mChannelLayoutTag ? rolesOfLayout(&layout, kLayoutHead) : std::vector<uint8_t>();
}

} // namespace apple
} // namespace sonore

#endif
