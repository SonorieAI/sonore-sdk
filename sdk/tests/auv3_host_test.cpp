// SPDX-License-Identifier: Apache-2.0
// An AUv3 as its host drives it, where auv3_selftest.cpp has no plugin for it:
// a second output asked for first, a key that is mono or missing, a ramp over
// several blocks, a reset while another thread renders, the formats it cannot
// play, a bounce, the bypass a document was saved with, a block split under a
// ramp and at a bar line, and MIDI that comes as event lists. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <new>
#include <string>
#include <thread>
#include <vector>

struct SonoreDsp {
  std::vector<float> room; // as a delay line is: made again by every prepare()
  int prepares = 0;
  float gainAtPrepare = -1.0f;
  std::atomic<int> blocks{0};
  int note = -1;
  bool keyed = false;
  bool preparedOffline = false, offline = false;
  float key[2] = {};
  float reading = 0.0f;
  float readout(int) const { return reading; }
  bool throws = false;
  sonore::TransportInfo song; // as of the last piece of a block
  void setTransport(const sonore::TransportInfo& info) { song = info; }
  std::string heard; // every message, as "frame:bytes "
  template <class Bytes> void hear(int at, const Bytes& bytes, int count) {
    char text[16];
    std::snprintf(text, sizeof(text), "%d:", at);
    heard += text;
    for (int i = 0; i < count; ++i) {
      std::snprintf(text, sizeof(text), "%02X", (unsigned) bytes[i]);
      heard += text;
    }
    heard += ' ';
  }
  void prepare(const sonore::ProcessSpec& spec) {
    if (throws) throw std::bad_alloc();
    ++prepares;
    preparedOffline = spec.offline;
    gainAtPrepare = spec.params ? spec.params[0] : -1.0f;
    room = std::vector<float>(4096 + (size_t) (prepares % 7) * 512, 0.0f);
  }
  /** Never called: this is how a DSP that takes the context says it reads a key. */
  void process(sonore::AudioBlock<float>&, sonore::AudioBlock<float>&, const float*) {}
  /** The other output is what came in; the main one is that times the gain. */
  void process(sonore::ProcessContext& ctx, const float* p) {
    ++blocks;
    for (float& v : room) v += 1.0f;
    for (const auto m : ctx.midi) {
      if (m.getMessage().isNoteOn()) note = m.getMessage().getNoteNumber();
      const int bytes[3] = {m.getMessage().getRawStatus(), m.getMessage().getRawData1(), m.getMessage().getRawData2()};
      hear(m.samplePosition, bytes, sonore::shortMessageLength(bytes[0]));
    }
    for (auto s = ctx.midi.sysexBegin(); s != ctx.midi.sysexEnd(); ++s)
      hear(s->samplePosition, ctx.midi.sysexData(*s), (int) s->length);
    keyed = ctx.sidechainActive;
    offline = ctx.offline;
    for (size_t c = 0; c < 2; ++c) {
      key[c] = ctx.sidechain.getChannelPointer(c)[0];
      for (size_t i = 0; i < ctx.getNumSamples(); ++i) {
        ctx.auxOut(0).getChannelPointer(c)[i] = ctx.main.getChannelPointer(c)[i];
        ctx.main.getChannelPointer(c)[i] *= p[0];
      }
    }
  }
};

#define SONORE_NUM_PARAMS 3
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "", 0.0f, 4.0f, 2.0f, 0}, {"on", "On", "", 0.0f, 1.0f, 1.0f, 2},
    {"level", "Level", "dB", 0.0f, 60.0f, 3.0f, 0, nullptr, nullptr, 0, false, false, true}};
static const sonore::AuxBusInfo kAuxOutputs[] = {{"Dry", 2}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.auv3host";
  d.name = "AUv3 Host";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.auxOutputs = kAuxOutputs;
  d.numAuxOutputs = 1;
  d.producesMidi = true; // an effect that takes the context is given notes if it makes them
  return d;
}
static sonore::PluginDescriptor kDesc = describe(); // one check asks for split blocks, the others for whole ones

#include <sonore/clap_wrapper.h>
#include <sonore/auv3_wrapper.h>

namespace {
using namespace sonore;
int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

constexpr uint32_t kFrames = 64;
constexpr int64_t kImmediate = (int64_t) 0xffffffff00000000LL;

/** Input: 0.25 on the main bus. The key is 0.5 left and 0.75 right, or fails. */
struct Source {
  bool key = true;
  UInt32 askedFor = 0;
};
using PullInvoke = int32_t (*)(void* block, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* ts,
                               uint32_t frames, long bus, AudioBufferList* in);
int32_t pull(void* block, AudioUnitRenderActionFlags*, const AudioTimeStamp*, uint32_t frames, long bus,
             AudioBufferList* in) {
  Source* source = sonore::detail::blockCapture<Source*, PullInvoke>(block);
  if (bus == 1) source->askedFor = in->mNumberBuffers;
  if (bus == 1 && !source->key) return kAudioUnitErr_NoConnection;
  for (UInt32 c = 0; c < in->mNumberBuffers; ++c)
    for (uint32_t i = 0; i < frames; ++i)
      ((float*) in->mBuffers[c].mData)[i] = bus == 0 ? 0.25f : 0.5f + 0.25f * (float) c;
  return 0;
}

/** The song, playing in 4/4 at 120: every block starts at `beat`, in the first bar. */
struct Song {
  double beat = 0.0;
};
using ContextInvoke = BOOL (*)(void* block, double* tempo, double* numerator, long* denominator, double* beat,
                               long* toNextBeat, double* downbeat);
BOOL context(void* block, double* tempo, double* numerator, long* denominator, double* beat, long* toNextBeat,
             double* downbeat) {
  const Song* song = sonore::detail::blockCapture<Song*, ContextInvoke>(block);
  if (tempo) *tempo = 120.0;
  if (numerator) *numerator = 4.0;
  if (denominator) *denominator = 4;
  if (beat) *beat = song->beat;
  if (toNextBeat) *toNextBeat = 0;
  if (downbeat) *downbeat = 0.0;
  return YES;
}
using MovingInvoke = BOOL (*)(void* block, unsigned long* flags, double* sample, double* start, double* end);
BOOL moving(void*, unsigned long* flags, double* sample, double* start, double* end) {
  if (flags) *flags = 2; // AUHostTransportStateMoving
  if (sample) *sample = 0.0;
  if (start) *start = 0.0;
  if (end) *end = 0.0;
  return YES;
}

/** One MIDIEventList render event: a packet for each {} of words. */
struct ListEvent {
  std::vector<uint32_t> memory;
  ListEvent(int64_t when, const std::vector<std::vector<uint32_t>>& packets) : memory(8 + 20 * packets.size()) {
    auto* e = head();
    e->eventSampleTime = when;
    e->eventType = auv3::kEventMIDIEventList;
    e->eventList.protocol = 2;
    e->eventList.numPackets = (uint32_t) packets.size();
    uint32_t* at = (uint32_t*) &e->eventList.packet[0];
    for (const auto& words : packets) {
      at[2] = (uint32_t) words.size(); // after its time, which is 0
      for (size_t i = 0; i < words.size(); ++i) at[3 + i] = words[i];
      at += 3 + words.size();
    }
  }
  auv3::MidiEventListEvent* head() { return reinterpret_cast<auv3::MidiEventListEvent*>(memory.data()); }
};

struct Out {
  float left[kFrames], right[kFrames];
  bool all(float want) const {
    for (uint32_t i = 0; i < kFrames; ++i)
      if (std::fabs(left[i] - want) > 1e-5f || std::fabs(right[i] - want) > 1e-5f) return false;
    return true;
  }
};

struct Host {
  id unit = nil;
  void* block = nullptr;
  Source source;
  sonore::detail::BlockLiteral<Source*, PullInvoke> pullBlock{};

  bool format(const char* buses, unsigned long index, uint32_t channels) {
    id bus = auv3::busAt(auv3::send<id>(unit, buses), index);
    id f = auv3::send<id>(auv3::send<id>(auv3::classNamed("AVAudioFormat"), "alloc"),
                          "initStandardFormatWithSampleRate:channels:", 48000.0, channels);
    id error = nil;
    const BOOL ok = bus && auv3::send<BOOL>(bus, "setFormat:error:", f, &error);
    auv3::release(f);
    // A bus nobody enabled is not asked for by the framework.
    if (bus) auv3::send<void>(bus, "setEnabled:", (BOOL) YES);
    return ok;
  }
  /** One of AVAudioCommonFormat's: 1 is floats, 2 doubles, 3 16-bit. */
  bool commonFormat(const char* buses, unsigned long index, unsigned long kind, uint32_t channels, bool interleaved) {
    id bus = auv3::busAt(auv3::send<id>(unit, buses), index);
    id f = auv3::send<id>(auv3::send<id>(auv3::classNamed("AVAudioFormat"), "alloc"),
                          "initWithCommonFormat:sampleRate:channels:interleaved:", kind, 48000.0, channels,
                          (BOOL) (interleaved ? YES : NO));
    id error = nil;
    const BOOL ok = bus && f && auv3::send<BOOL>(bus, "setFormat:error:", f, &error);
    auv3::release(f);
    return ok;
  }
  bool allocate() {
    id error = nil;
    auv3::send<void>(unit, "setMaximumFramesToRender:", kFrames);
    if (!auv3::send<BOOL>(unit, "allocateRenderResourcesAndReturnError:", &error)) return false;
    block = auv3::send<void*>(unit, "renderBlock");
    return block != nullptr;
  }
  int32_t render(Out& out, double when, long bus = 0, uint32_t bytes = sizeof(Out::left)) {
    struct {
      AudioBufferList list;
      AudioBuffer second;
    } io{};
    io.list.mNumberBuffers = 2;
    float* channels[2] = {out.left, out.right};
    for (int c = 0; c < 2; ++c) *(&io.list.mBuffers[0] + c) = {1, bytes, channels[c]};
    for (uint32_t i = 0; i < kFrames; ++i) out.left[i] = out.right[i] = 99.0f;
    AudioTimeStamp ts{};
    ts.mSampleTime = when;
    ts.mFlags = kAudioTimeStampSampleTimeValid;
    AudioUnitRenderActionFlags flags = 0;
    return auv3::callBlock<int32_t>(block, &flags, &ts, kFrames, bus, &io.list, (void*) &pullBlock);
  }
  /** The block at frame `when` with `events` in it, which are given to the
   *  unit as they are: through the framework they would first be turned into
   *  whichever protocol it settled on. What the DSP then heard. */
  std::string renderEvents(double when, std::vector<ListEvent> events) {
    for (size_t i = 0; i + 1 < events.size(); ++i)
      events[i].head()->next = reinterpret_cast<const auv3::EventHeader*>(events[i + 1].head());
    struct {
      AudioBufferList list;
      AudioBuffer second;
    } io{};
    Out out;
    io.list.mNumberBuffers = 2;
    float* channels[2] = {out.left, out.right};
    for (int c = 0; c < 2; ++c) *(&io.list.mBuffers[0] + c) = {1, sizeof(out.left), channels[c]};
    AudioTimeStamp ts{};
    ts.mSampleTime = when;
    ts.mFlags = kAudioTimeStampSampleTimeValid;
    AudioUnitRenderActionFlags flags = 0;
    dsp().heard.clear();
    const auto* first = events.empty() ? nullptr : reinterpret_cast<const auv3::EventHeader*>(events[0].head());
    const int32_t r = auv3::callBlock<int32_t>(auv3::send<void*>(unit, "internalRenderBlock"), &flags, &ts, kFrames,
                                               (long) 0, &io.list, first, (void*) &pullBlock);
    return r == noErr ? dsp().heard : "an error";
  }
  SonoreDsp& dsp() { return auv3::unitOf(unit)->shared.dsp; }
};
} // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("An AUv3 with a key and two outputs\n");
  id pool = auv3::send<id>(auv3::send<id>(auv3::classNamed("NSAutoreleasePool"), "alloc"), "init");
  AudioComponentDescription desc{};
  desc.componentType = kAudioUnitType_MusicEffect;
  desc.componentSubType = 'Ho3t';
  desc.componentManufacturer = 'Sonr';
  Class unitClass = SonoreAUv3RegisterInProcess(&desc, "Sonorie: AUv3 Host", 0x10000);
  Host host;
  id error = nil;
  if (unitClass)
    host.unit = auv3::send<id>(auv3::send<id>((id) unitClass, "alloc"),
                               "initWithComponentDescription:options:error:", desc, (uint32_t) 0, &error);
  check(host.unit != nil, "the unit is made");
  if (!host.unit) return 1;
  sonore::detail::makeGlobalBlock(host.pullBlock, &pull, &host.source);
  id gain = auv3::send<id>(auv3::send<id>(host.unit, "parameterTree"), "parameterWithAddress:", (uint64_t) 0);
  if (gain) auv3::send<void>(gain, "setValue:", 3.0f);
  check(host.format("inputBusses", 0, 2) && host.format("inputBusses", 1, 2) &&
            host.format("outputBusses", 0, 2) && host.format("outputBusses", 1, 2) && host.allocate(),
        "it takes its formats and is ready");
  if (!host.block) return 1;
  check(host.dsp().gainAtPrepare == 3.0f, "and prepare() is handed the settings it already has");
  if (gain) auv3::send<void>(gain, "setValue:", 2.0f);

  id on = auv3::send<id>(auv3::send<id>(host.unit, "parameterTree"), "parameterWithAddress:", (uint64_t) 1);
  check(on && auv3::send<uint32_t>(on, "unit") == (uint32_t) kAudioUnitParameterUnit_Boolean,
        "a switch is one");
  const auto fine = [](id p) { return (auv3::send<uint32_t>(p, "flags") & kAudioUnitParameterFlag_IsHighResolution) != 0; };
  check(gain && fine(gain) && !fine(on), "a gain asks for more than 128 steps, and a switch does not");

  double at = 0.0;
  Out main, dry;
  check(host.render(main, at) == noErr && main.all(0.5f) && host.render(dry, at, 1) == noErr && dry.all(0.25f),
        "the main output, and then the other");
  at += kFrames;

  id level = auv3::send<id>(auv3::send<id>(host.unit, "parameterTree"), "parameterWithAddress:", (uint64_t) 2);
  check(level && auv3::send<uint32_t>(level, "unit") == (uint32_t) kAudioUnitParameterUnit_Generic,
        "a level's dB is in its text alone: a host given it here as well writes both");
  host.dsp().reading = 12.0f;
  host.render(main, at);
  at += kFrames;
  check(level && auv3::send<float>(level, "value") == 12.0f, "a value the plugin owns is what the DSP says");
  auv3::send<void>(level, "setValue:", 40.0f);
  host.render(main, at);
  at += kFrames;
  check(auv3::send<float>(level, "value") == 12.0f, "and a host that writes to it changes nothing");
  void* midi = auv3::send<void*>(host.unit, "scheduleMIDIEventBlock");
  const uint8_t noteOn[3] = {0x90, 61, 100};
  if (midi) auv3::callBlock<void>(midi, kImmediate, (uint8_t) 0, (long) 3, (const uint8_t*) noteOn);
  const int before = host.dsp().blocks;
  check(host.render(dry, at, 1) == noErr && dry.all(0.25f), "a host may come for that one first");
  check(host.dsp().note == 61, "and the block's notes are not lost");
  check(host.render(main, at) == noErr && main.all(0.5f) && host.dsp().blocks == before + 1,
        "and for the main one after, which is the same block");
  at += kFrames;

  check(host.dsp().keyed && host.dsp().key[0] == 0.5f && host.dsp().key[1] == 0.75f, "the key is heard");
  host.source.key = false;
  host.render(main, at);
  check(!host.dsp().keyed && host.dsp().key[0] == 0.0f, "and without one it is said that there is none");
  host.source.key = true;
  at += kFrames;

  void* schedule = auv3::send<void*>(host.unit, "scheduleParameterBlock");
  const auto ramp = [&](float to, uint32_t over) {
    auv3::callBlock<void>(schedule, kImmediate, over, (uint64_t) 0, to);
  };
  ramp(0.0f, 0);
  host.render(main, at);
  check(main.all(0.0f), "a parameter is set by the next block");
  at += kFrames;
  ramp(4.0f, 4 * kFrames);
  bool faded = true;
  for (int b = 1; b <= 5; ++b, at += kFrames) {
    host.render(main, at);
    faded = faded && main.all(0.25f * (b < 4 ? (float) b : 4.0f));
  }
  check(faded, "a ramp over four blocks takes four blocks");
  ramp(0.0f, 4 * kFrames);
  host.render(main, at);
  at += kFrames;
  auv3::unitOf(host.unit)->shared.params[0] = 1.0f; // the user takes hold of it
  host.render(main, at);
  at += kFrames;
  host.render(main, at);
  at += kFrames;
  check(main.all(0.25f), "and one the user interrupts is over");
  ramp(0.0f, 0);
  host.render(main, at);
  at += kFrames;
  ramp(4.0f, 16);
  auv3::callBlock<void>(schedule, kImmediate + 16, 4 * kFrames - 16, (uint64_t) 0, 0.0f);
  faded = true;
  for (int b = 1; b <= 4; ++b, at += kFrames) {
    host.render(main, at);
    faded = faded && main.all(1.0f - (float) (b * kFrames - 16) / (float) (4 * kFrames - 16));
  }
  check(faded, "a ramp that follows a short one in the same block starts where and when that one ends");
  // Set off 48 frames into a block, 192 long: it has 16 of them behind it when
  // the block ends, and not 64 of 240. Whole blocks, and then pieces of 16
  // frames with the ramp setting off 8 into one.
  auv3::callBlock<void>(schedule, kImmediate + 48, (uint32_t) 192, (uint64_t) 0, 4.0f);
  faded = true;
  for (const float want : {16.0f, 80.0f, 144.0f, 192.0f}) {
    host.render(main, at);
    at += kFrames;
    faded = faded && main.all(want / 192.0f);
  }
  check(faded, "a ramp that sets off late in a block has gone no further than its own frames");
  ramp(0.0f, 0);
  host.render(main, at);
  at += kFrames;
  const int whole = kDesc.automationGranularity;
  kDesc.automationGranularity = 16;
  auv3::callBlock<void>(schedule, kImmediate + 8, (uint32_t) 80, (uint64_t) 0, 4.0f);
  faded = true;
  for (int b = 0; b < 2; ++b, at += kFrames) {
    host.render(main, at);
    for (uint32_t i = 0; i < kFrames; ++i) {
      const int end = (b * (int) kFrames + (int) i) / 16 * 16 + 16; // of the piece the frame is in
      const float want = end >= 88 ? 1.0f : (float) (end - 8) / 80.0f;
      faded = faded && std::fabs(main.left[i] - want) < 1e-5f;
    }
  }
  kDesc.automationGranularity = whole;
  check(faded, "...nor in a block split under it, where it sets off inside a piece");
  check(host.render(main, at, 0, 8) != noErr, "a buffer too small for the block is refused");
  at += kFrames;

  // ── Resets, while it plays ──
  std::atomic<bool> stop{false};
  std::atomic<int> rendered{0}, wrong{0};
  std::thread audio([&] {
    Out out;
    double when = at;
    while (!stop) {
      if (host.render(out, when) != noErr) ++wrong;
      when += kFrames;
      ++rendered;
    }
  });
  const int prepared = host.dsp().prepares;
  for (int i = 0; i < 500; ++i) {
    auv3::send<void>(host.unit, "reset");
    if (i % 4 == 0)
      for (const int until = rendered + 1; rendered < until;) std::this_thread::yield();
  }
  stop = true;
  audio.join();
  check(wrong == 0 && host.dsp().prepares >= prepared + 500, "a reset waits for the block that is running");

  auv3::send<void>(host.unit, "deallocateRenderResources");
  check(host.format("inputBusses", 1, 1) && host.allocate(), "stopped, the key can be made mono");
  if (host.block) host.render(main, 0.0);
  check(host.source.askedFor == 1 && host.dsp().key[0] == 0.5f && host.dsp().key[1] == 0.5f,
        "one channel is asked for, and the DSP has it on both sides");

  // ── A bounce ──
  check(!host.dsp().preparedOffline && !host.dsp().offline, "a performance is not called a bounce");
  auv3::send<void>(host.unit, "deallocateRenderResources");
  auv3::send<void>(host.unit, "setRenderingOffline:", (BOOL) YES);
  check(host.allocate() && host.dsp().preparedOffline, "a host that says it is one is heard as the DSP is prepared");
  if (host.block) host.render(main, 0.0);
  check(host.dsp().offline, "...and in every block");
  auv3::send<void>(host.unit, "setRenderingOffline:", (BOOL) NO);
  if (host.block) host.render(main, kFrames);
  check(!host.dsp().offline, "...until it is over");

  // ── A prepare() that throws ──
  auv3::send<void>(host.unit, "deallocateRenderResources");
  host.dsp().throws = true;
  check(!host.allocate(), "one whose prepare() throws is not allocated");
  host.dsp().throws = false;
  check(host.allocate() && host.render(main, 0.0) == noErr, "...and can be the next time");
  host.dsp().throws = true;
  auv3::send<void>(host.unit, "reset");
  host.dsp().throws = false;
  check(host.render(main, kFrames) != noErr, "nor does it render when a reset threw");

  // ── Formats a block is not rendered in ──
  auv3::send<void>(host.unit, "deallocateRenderResources");
  const char* const in = "inputBusses";
  const char* const outs = "outputBusses";
  check(!host.commonFormat(outs, 0, 1, 2, true) && !host.commonFormat(in, 0, 1, 2, true),
        "left and right in one buffer are refused");
  check(!host.commonFormat(outs, 1, 1, 2, true) && !host.commonFormat(in, 1, 1, 2, true),
        "...on the other output and the key as well");
  check(!host.commonFormat(outs, 0, 2, 2, false) && !host.commonFormat(in, 0, 3, 2, false),
        "...and so are samples that are not floats");
  check(host.commonFormat(outs, 0, 1, 2, false) && host.commonFormat(in, 0, 1, 2, false) &&
            host.commonFormat(in, 1, 1, 1, true),
        "a buffer of floats for each channel is not, nor one channel, which is that either way");

  // ── The bypass a document was saved with ──
  const auto bypassed = [&] { return auv3::send<BOOL>(host.unit, "shouldBypassEffect") != NO; };
  auv3::send<void>(host.unit, "setShouldBypassEffect:", (BOOL) YES);
  id document = auv3::retain(auv3::send<id>(host.unit, "fullStateForDocument"));
  auv3::send<void>(host.unit, "setShouldBypassEffect:", (BOOL) NO);
  auv3::send<void>(host.unit, "setFullState:", document);
  check(document && !bypassed(), "a user preset saved while bypassed does not bypass the track");
  auv3::send<void>(host.unit, "setFullStateForDocument:", document);
  check(bypassed(), "a document does");
  auv3::release(document);
  if (gain) auv3::send<void>(gain, "setValue:", 2.0f);
  check(host.allocate() && host.render(main, 0.0) == noErr && main.all(0.25f),
        "...from the first frame, and not with a fade of the effect");
  auv3::send<void>(host.unit, "setShouldBypassEffect:", (BOOL) NO);
  auv3::send<void>(host.unit, "reset");
  check(host.render(main, 0.0) == noErr && main.all(0.5f), "and one switched off before a reset is off after it");
  auv3::send<void>(host.unit, "deallocateRenderResources");

  // ── Blocks split where a parameter moves ──
  Song song;
  song.beat = 4.0 - 23.5 * 2.0 / 48000.0; // the bar line is 24 frames in, at two beats a second
  sonore::detail::BlockLiteral<Song*, ContextInvoke> contextBlock{};
  sonore::detail::BlockLiteral<Song*, MovingInvoke> movingBlock{};
  sonore::detail::makeGlobalBlock(contextBlock, &context, &song);
  sonore::detail::makeGlobalBlock(movingBlock, &moving, &song);
  auv3::send<void>(host.unit, "setMusicalContextBlock:", (void*) &contextBlock);
  auv3::send<void>(host.unit, "setTransportStateBlock:", (void*) &movingBlock);
  kDesc.automationGranularity = 16;
  schedule = host.allocate() ? auv3::send<void*>(host.unit, "scheduleParameterBlock") : nullptr;
  if (!schedule) return 1;
  at = 0.0;
  ramp(0.0f, 0);
  int blocks = host.dsp().blocks;
  host.render(main, at);
  at += kFrames;
  check(main.all(0.0f) && host.dsp().blocks == blocks + 1, "a block no parameter moves in is whole");
  ramp(4.0f, 2 * kFrames);
  bool stepped = true;
  blocks = host.dsp().blocks;
  for (uint32_t b = 0; b < 2; ++b, at += kFrames) {
    host.render(main, at);
    for (uint32_t i = 0; i < kFrames; ++i)
      stepped = stepped && std::fabs(main.left[i] - 0.125f * (float) ((b * kFrames + i) / 16 + 1)) < 1e-5f;
  }
  check(stepped && host.dsp().blocks == blocks + 8, "under a ramp it is split every 16 frames, in the next block too");
  check(host.dsp().song.barNumber == 1 && host.dsp().song.barStartBeats == 4.0 &&
            host.dsp().song.positionBeats > 4.0,
        "and a piece after a bar line is told the new bar");
  blocks = host.dsp().blocks;
  host.render(main, at);
  at += kFrames;
  check(main.all(1.0f) && host.dsp().blocks == blocks + 1, "and once it is there, whole again");

  // ── MIDI as event lists ──
  const auto heard = [&](std::vector<ListEvent> events) {
    const std::string got = host.renderEvents(at, std::move(events));
    at += kFrames;
    return got;
  };
  const auto now = [&](int frame, std::vector<std::vector<uint32_t>> packets) {
    return ListEvent((int64_t) at + frame, packets);
  };
  check(heard({now(5, {{0x20903C64u, 0x10F80000u}, {0x10F20108u}})}) == "5:903C64 5:F8 5:F20108 ",
        "a note, a clock and a song position");
  check(heard({now(9, {{0x30047E7Fu, 0x09010000u}})}) == "9:F07E7F0901F7 ", "GM System On, a SysEx in one packet");
  // Two of thirteen bytes, on groups 0 and 1, in turn, over three events and two blocks.
  check(heard({now(3, {{0x30167D01u, 0x02030405u, 0x31167D11u, 0x12131415u}}), now(40, {{0x31267D16u, 0x1718191Au}})})
            .empty(),
        "nothing of a SysEx that is not all there");
  check(heard({now(7, {{0x30267D06u, 0x0708090Au, 0x31311B00u, 0u}, {0x30310B00u, 0u}})}) ==
            "7:F07D11121314157D161718191A1BF7 7:F07D01020304057D060708090A0BF7 ",
        "and then each whole, where it ends");
  heard({now(3, {{0x30167D01u, 0x02030405u}})});
  auv3::send<void>(host.unit, "reset");
  check(heard({now(3, {{0x30310B00u, 0u}})}).empty(), "one a reset cut off does not end after it");
  check(heard({now(0, {{0x40220000u, 0x60000000u}, {0x40330102u, 0xFFFFFFFFu}})}) ==
            "0:B26500 0:B26400 0:B20630 0:B22600 0:B36301 0:B36202 0:B3067F 0:B3267F ",
        "a MIDI 2.0 bend range, an RPN, and an NRPN");
  check(heard({now(0, {{0x40C10001u, 0x05000203u}, {0x40C10000u, 0x06000203u}})}) == "0:B10002 0:B12003 0:C105 0:C106 ",
        "a program change with its bank, and one without");
  check(heard({now(0, {{0x40603C00u, 0xC0000000u}})}).empty(), "a bend of one note is still not one of them all");
  kDesc.automationGranularity = 0;

  auv3::release(host.unit);
  auv3::send<void>(pool, "drain");
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
