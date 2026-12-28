// SPDX-License-Identifier: Apache-2.0
// What an Audio Unit plays, as its host hears it: the packet list that comes
// through kAudioUnitProperty_MIDIOutputCallback, SysEx in it. The unit is
// registered in this process and opened through Apple's own calls. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <vector>

using Bytes = std::vector<unsigned char>;

/** 0xF0, `count` data bytes from `first` on, 0xF7. */
static Bytes dumpOf(int count, int first) {
  Bytes b{0xF0};
  for (int i = 0; i < count; ++i) b.push_back((unsigned char) ((first + i) & 0x7F));
  b.push_back(0xF7);
  return b;
}

static int g_play = 0; // which of the two blocks below it plays

/** Channels of a key nobody declared that the DSP could see. */
static size_t g_undeclaredKey = 0;

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::ProcessContext& ctx, const float*) {
    g_undeclaredKey += ctx.sidechain.getNumChannels();
    ctx.main.clear();
    if (g_play == 1) {
      const Bytes longer = dumpOf(600, 1), brief = dumpOf(3, 9);
      ctx.midiOut.addEvent(sonore::MidiMessage::noteOn(0, 60, 100), 0);
      ctx.midiOut.addEvent(sonore::MidiMessage::noteOff(0, 60), 20);
      ctx.midiOut.addSysex(longer.data(), longer.size(), 10);
      ctx.midiOut.addSysex(brief.data(), brief.size(), 20);
    } else if (g_play == 2) { // as much as one block holds, no two at one frame
      for (int i = 0; i < sonore::MidiBuffer::kMaxEvents; ++i)
        ctx.midiOut.addEvent(sonore::MidiMessage::controlChange(0, 1, i & 0x7F), i);
      for (int i = 0; i < sonore::MidiBuffer::kMaxSysex; ++i) {
        const Bytes b = dumpOf(sonore::MidiBuffer::kSysexCapacity / sonore::MidiBuffer::kMaxSysex - 2, i);
        ctx.midiOut.addSysex(b.data(), b.size(), i * 100 + 50);
      }
    }
  }
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.aumidiout";
  d.name = "AU MIDI Out";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.isInstrument = true;
  d.producesMidi = true;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/au_wrapper.h>

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

struct Packet {
  MIDITimeStamp when;
  Bytes bytes;
};
std::vector<Packet> g_heard;
OSStatus hear(void*, const AudioTimeStamp*, UInt32, const MIDIPacketList* list) {
  const MIDIPacket* packet = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; ++i, packet = MIDIPacketNext(packet))
    g_heard.push_back({packet->timeStamp, Bytes(packet->data, packet->data + packet->length)});
  return noErr;
}

constexpr UInt32 kFrames = 1024;
/** What it says of MPE, or -1 when it will not. */
int mpeOf(AudioUnit unit, AudioUnitScope scope) {
  UInt32 value = 99, size = sizeof(value);
  const OSStatus r = AudioUnitGetProperty(unit, kAudioUnitProperty_SupportsMPE, scope, 0, &value, &size);
  return r == noErr && size == sizeof(value) ? (int) value : -1;
}

bool render(AudioUnit unit) {
  static double at = 0.0;
  static float left[kFrames], right[kFrames];
  struct {
    AudioBufferList list;
    AudioBuffer second;
  } out{};
  out.list.mNumberBuffers = 2;
  out.list.mBuffers[0] = {1, sizeof(left), left};
  out.list.mBuffers[1] = {1, sizeof(right), right};
  AudioTimeStamp when{};
  when.mFlags = kAudioTimeStampSampleTimeValid;
  when.mSampleTime = at;
  at += kFrames;
  AudioUnitRenderActionFlags flags = 0;
  g_heard.clear();
  return AudioUnitRender(unit, &flags, &when, 0, kFrames, &out.list) == noErr;
}
} // namespace

int main() {
  std::printf("What an Audio Unit plays, as the host hears it\n");
  AudioComponentDescription desc{};
  desc.componentType = kAudioUnitType_MusicDevice;
  desc.componentSubType = 'AuMo';
  desc.componentManufacturer = 'SnrT';
  AudioComponent component = AudioComponentRegister(&desc, CFSTR("Sonorie: AU MIDI Out"), 0x10000,
                                                    (AudioComponentFactoryFunction) SonoreAUFactory);
  AudioUnit unit = nullptr;
  if (!component || AudioComponentInstanceNew(component, &unit) != noErr) {
    check(false, "the unit opens");
    return 1;
  }
  const UInt32 frames = kFrames;
  AudioUnitSetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &frames, sizeof(frames));
  const AUMIDIOutputCallbackStruct callback{&hear, nullptr};
  check(AudioUnitSetProperty(unit, kAudioUnitProperty_MIDIOutputCallback, kAudioUnitScope_Global, 0, &callback,
                             sizeof(callback)) == noErr &&
            AudioUnitInitialize(unit) == noErr,
        "the unit opens, and takes the host's callback");
  check(mpeOf(unit, kAudioUnitScope_Global) == 0, "it says it does not play MPE");

  g_play = 1;
  check(render(unit), "it renders");
  Bytes notes, dumps;
  std::vector<MIDITimeStamp> times;
  for (const Packet& p : g_heard) {
    times.push_back(p.when);
    Bytes& to = !p.bytes.empty() && p.bytes[0] == 0xF0 ? dumps : notes;
    to.insert(to.end(), p.bytes.begin(), p.bytes.end());
  }
  Bytes expected = dumpOf(600, 1);
  const Bytes brief = dumpOf(3, 9);
  expected.insert(expected.end(), brief.begin(), brief.end());
  check(notes == Bytes{0x90, 60, 100, 0x80, 60, 0}, "the notes arrive, as they did");
  check(dumps == expected, "and both SysEx messages, byte for byte, a long one too");
  check(times == std::vector<MIDITimeStamp>{0, 10, 20, 20}, "in time order, at the frames they were played at");

  g_play = 2;
  check(render(unit), "a block as full as it gets renders");
  size_t shorts = 0, whole = 0;
  bool ordered = true;
  for (size_t i = 0; i < g_heard.size(); ++i) {
    if (g_heard[i].bytes[0] == 0xF0) whole += g_heard[i].bytes.size() == 256 && g_heard[i].bytes.back() == 0xF7;
    else shorts += g_heard[i].bytes.size() / 3;
    ordered = ordered && (i == 0 || g_heard[i].when >= g_heard[i - 1].when);
  }
  std::printf("  ---- %zu short messages, %zu dumps ----\n", shorts, whole);
  check(shorts == (size_t) sonore::MidiBuffer::kMaxEvents && whole == (size_t) sonore::MidiBuffer::kMaxSysex && ordered,
        "and all of it arrives");

  check(g_undeclaredKey == 0, "a DSP that declares no key input sees one with no channels, not two of nothing");
  AudioUnitUninitialize(unit);
  AudioComponentInstanceDispose(unit);
  std::printf(g_failures ? "%d failure(s)\n" : "AU MIDI OUT TEST PASSED\n", g_failures);
  return g_failures ? 1 : 0;
}
