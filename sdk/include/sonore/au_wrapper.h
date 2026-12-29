// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the Audio Unit (AUv2) format wrapper, for macOS.
//
// Compiled and validated on macOS since 2026-09-01: the SDK workflow
// (`.github/workflows/sdk.yml`, a macos-14 runner) builds every AU here and
// Apple's `auval` passes all six examples with zero warnings: instantiation,
// parameters, render, state, bypass, latency, each through the selectors
// below. It took nine rounds of fixes to get there, and every one of them is
// now a comment in this file: a wrapper that has never been run is not
// "probably fine", it is unmeasured. What auval does NOT open is the CocoaUI
// view (au_view.h): tests/mac_editor_test.cpp does.
//
// Written against the C AudioComponent API rather than Apple's AUBase C++
// classes, because AUBase was removed from modern Xcode and dragging in a copy
// would re-create the framework dependency this SDK exists to avoid. A modern
// AUv2 is a factory function returning an AudioComponentPlugInInterface whose
// Lookup() hands back an implementation per selector: plain C function
// pointers, which is the same shape CLAP and VST3 already use here.
//
// Include it AFTER clap_wrapper.h: that header owns the shared machinery (the
// DSP instance, parameters, state, the webview bridge) and this one adapts it,
// so one source file builds .clap, .vst3 and .component without drift.
#pragma once

// macOS only in a build. There is ONE other way in: SONORE_APPLE_SYNTAX_CHECK,
// which lets a compiler on any platform read this file against a shim of
// Apple's declarations.
//
// That is not a substitute for building on a Mac and it does not pretend to
// be -- it proves this file is internally consistent, not that its ABI is
// right. But this file had been edited for weeks without a compiler ever
// looking at it, and "does it parse" was genuinely unknown.
#if !defined(__APPLE__) && !defined(SONORE_APPLE_SYNTAX_CHECK)
#error "au_wrapper.h is macOS only"
#endif

#include <AudioToolbox/AudioToolbox.h>
#include <CoreMIDI/CoreMIDI.h>
#include <dlfcn.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFRunLoop.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "apple_block.h"
#include "apple_channel_layout.h"
#include "audio.h"
#include "audio_workgroup.h"
#include "gui.h"
#include "midi_collector.h"
#include "plugin.h"
#include "presets.h"
#include "render_gate.h"
#include "sysex.h"

#ifndef SONORE_NUM_PARAMS
#error "Define SONORE_NUM_PARAMS (and struct SonoreDsp) before including au_wrapper.h"
#endif

/** Forward declaration: getProperty locates the bundle from this symbol. */
extern "C" AudioComponentPlugInInterface* SonoreAUFactory(const AudioComponentDescription*);

namespace sonore {
namespace au {

using clapwrap::Instance;

/** How many buses a scope has. ONE definition, because the element count a
 *  host reads and the elements a host may then address have to be the same
 *  answer -- reporting two inputs and refusing input 1 is a contract a host
 *  cannot work with. */
inline UInt32 elementCountFor(AudioUnitScope scope) {
  switch (scope) {
    case kAudioUnitScope_Global: return 1;
    case kAudioUnitScope_Output: return 1 + clapwrap::numAuxOutputs();
    case kAudioUnitScope_Input:
      if (kDesc.isInstrument) return 0;
      return clapwrap::TakesSidechain<SonoreDsp>::value ? 2 : 1;
    default: return 0;
  }
}

/** AU's scope/element pair addresses buses. Anything past the counts above is
 *  a request we cannot honour and must decline rather than ignore. */
inline bool validScope(AudioUnitScope scope, AudioUnitElement element) {
  return element < elementCountFor(scope);
}

/** Most of what an AU publishes belongs to the unit, not to a bus: latency,
 *  tail, bypass, presets, the editor. Answering for Input/0 as well is not
 *  harmless breadth -- a host that believes a per-bus latency exists will ask
 *  for it per bus and get the same number back, and auval says so plainly:
 *  "returning valid information for scope/element for [Input/0], which should
 *  be invalid". */
inline bool globalOnly(AudioUnitScope scope, AudioUnitElement element) {
  return scope == kAudioUnitScope_Global && element == 0;
}

namespace audetail {

/**
 * What render found out and only the main thread may say.
 *
 * CLAP and VST3 have a call for it. An AU has listeners, which are the host's
 * own functions and may do anything, and nobody to ask for a turn on the main
 * thread; so there is a source in its run loop, signalled when there is news
 * and otherwise never. The editor's clock used to be the only turn there was:
 * with no editor open, a look-ahead switched on by automation was never told,
 * and everything in parallel stayed early.
 */
class News {
public:
  News() = default;
  News(const News&) = delete;
  News& operator=(const News&) = delete;
  ~News() { close(); }

  /** [main-thread] `tell` is called on the main thread after each post(), once
   *  for any number of them that came before it did. */
  void open(std::function<void()> tell) {
    close();
    shared_ = std::make_shared<Shared>();
    shared_->tell = std::move(tell);
    CFRunLoopSourceContext context{};
    // A share of its own: a unit may be closed on any thread, with this about
    // to be called on the main one.
    context.info = new std::shared_ptr<Shared>(shared_);
    context.release = [](const void* info) { delete (const std::shared_ptr<Shared>*) info; };
    context.perform = &News::perform;
    source_ = CFRunLoopSourceCreate(nullptr, 0, &context);
    loop_ = CFRunLoopGetMain();
    if (source_ && loop_) CFRunLoopAddSource(loop_, source_, kCFRunLoopCommonModes);
  }

  /** After this nothing more is said. */
  void close() {
    if (shared_) {
      const std::lock_guard<std::recursive_mutex> hold(shared_->lock);
      shared_->tell = nullptr;
    }
    if (source_) {
      CFRunLoopSourceInvalidate(source_);
      CFRelease(source_);
      source_ = nullptr;
    }
    shared_.reset();
  }

  /** [any thread] There is something to say. Rare: a latency that moved, a file
   *  that was loaded. */
  void post() {
    if (!source_ || !loop_) return;
    CFRunLoopSourceSignal(source_);
    CFRunLoopWakeUp(loop_);
  }

private:
  struct Shared {
    std::recursive_mutex lock; // a listener may close the unit it is told about
    std::function<void()> tell;
  };

  static void perform(void* info) {
    const std::shared_ptr<Shared> shared = *(std::shared_ptr<Shared>*) info;
    const std::lock_guard<std::recursive_mutex> hold(shared->lock);
    const std::function<void()> tell = shared->tell; // gone, if the unit went
    if (tell) tell();
  }

  std::shared_ptr<Shared> shared_;
  CFRunLoopSourceRef source_ = nullptr;
  CFRunLoopRef loop_ = nullptr;
};

/**
 * What the host has plugged into the unit: functions, and what to call each
 * with.
 *
 * A host changes these on its main thread while it renders on another, and a
 * function called with the data of the one before it is a crash in the host.
 * So the unit has two of this: the one the setters write, and the one a block
 * goes by, copied from it whole at the top of a render.
 */
struct Wiring {
  /** The host's timeline, as callbacks it hands over through
   *  kAudioUnitProperty_HostCallbacks. The property was refused, so a DSP
   *  with setTransport() -- a synced delay, an arpeggiator -- had no tempo,
   *  no position and no play state in any AU host, while every other format
   *  gave it all three. */
  HostCallbackInfo hostCallbacks{};

  /** The host's input callbacks, for effects, one per input element: 0 =
   *  main, 1 = sidechain. An AU pulls its input rather than being handed it,
   *  which is the single biggest structural difference from CLAP and VST3,
   *  and a sidechain is simply a second element the host wires its key
   *  signal into. */
  AURenderCallbackStruct inputCallback[2]{};
  bool hasInputCallback[2] = {false, false};
  /** The graph's way of feeding the same input: instead of a callback, a host
   *  names the unit and output bus to pull from. AUv2 hosts and AUGraph use
   *  this, and we implemented only the callback -- so auval's "Make connection
   *  to AU" got kAudioUnitErr_InvalidProperty from a property every effect is
   *  expected to accept. Setting one CLEARS the other, as AUBase does: two
   *  live sources for one input is not a state a host can have meant. */
  AudioUnitConnection inputConnection[2]{};
  bool hasInputConnection[2] = {false, false};

  /** Where a host wants emitted MIDI delivered, if it asked for any. */
  AUMIDIOutputCallbackStruct midiOutCallback{};
  bool hasMidiOutCallback = false;
};

} // namespace audetail

/**
 * One Audio Unit instance: the shared Instance every format drives, plus
 * what AUv2 adds on top -- the host's handle, the pull-model input sources,
 * the property and render listeners, the host's transport callbacks and the
 * channel widths the host declared per bus.
 *
 * Built by Open inside the block the factory allocates and destroyed by Close;
 * always reached through unitOf(), never by casting the dispatch pointer (see
 * there for why). Render runs on the host's render thread and reads only the
 * fixed-capacity lists here; everything that grows is sized at initialize().
 */
struct Unit {
  AudioComponentPlugInInterface plugin{};
  Instance shared;

  /** The HOST's AudioUnit handle for this instance, captured at Open. Needed
   *  whenever we talk to the host about ourselves (AUParameterSet, listener
   *  callbacks): our own pointer is not a handle the host ever issued. */
  AudioUnit hostInstance = nullptr;

  /** Set by render when the DSP reports state no parameter carries -- a
   *  sampler that loaded a file -- and taken on the main thread, which tells
   *  the host. Render may not call a listener. */
  std::atomic<bool> stateDirtyPending{false};

  /** What the host plugged in: [main-thread] as it last said, and
   *  [audio-thread] as the block that is running has it. */
  audetail::Wiring wiring;
  audetail::Wiring heard;
  ::sonore::detail::RenderGate wiringGate;
  std::atomic<bool> rewired{false};

  /** The way from render to the main thread, and what render last saw of what
   *  goes that way. */
  audetail::News news;
  uint32_t seenLatency = 0, seenTail = 0; // [audio-thread]
  /** [main-thread] The tail the host was last told, or asked for. */
  uint32_t reportedTail = 0;
  /** Gone when the unit is: a listener may close the unit it is told about. */
  std::shared_ptr<char> life = std::make_shared<char>();

  /** A block's turn with the DSP and its buffers, or that of whatever remakes
   *  them. */
  ::sonore::detail::RenderTurn turn;

  /** A ramp the host scheduled, until the block it is for says how long it is.
   *  See scheduleParameters(). */
  struct Ramp {
    SInt32 startOffset = 0;
    UInt32 duration = 0;
    float startValue = 0.0f, endValue = 0.0f;
    std::atomic<bool> pending{false};
  };
  Ramp ramps[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
  std::atomic<bool> anyRamp{false};

  /** Held across calls: MusicDeviceSysEx does not promise a whole message,
   *  and reassembly that reset every call would emit nothing for exactly the
   *  long messages worth having. */
  SysexAssembler sysex;

  /** The host's MIDI on its way to the next render: MusicDeviceMIDIEvent,
   *  StartNote, StopNote and finished SysEx. Apple's contract lets a host
   *  call those from a thread other than the render thread (with an offset
   *  of 0), and they wrote straight into the block's MidiBuffer, which render
   *  reads and then clears on its own thread: an event that landed between
   *  the DSP's read and the clear was gone, note-offs among them, and two
   *  writers could leave the count and the entries disagreeing, which played
   *  old events again. 20,000 note pairs sent from another thread reached
   *  the DSP as anything from 19,614 to 22,603 of each.
   *  Lock-free, any number of producers, and render the one consumer
   *  (midi_collector.h's ring); called on the render thread, as most hosts
   *  do, it costs a compare-and-swap. */
  struct PendingMidi {
    MidiMessage message;
    int offset = 0;
    float tuning = 0.0f; // semitones a note is off its key: StartNote's
  };
  /** A finished SysEx message the host sent, held in the same kind of ring
   *  until render copies it into the block's MidiBuffer at offset 0. */
  struct PendingSysex {
    uint16_t length = 0;
    uint8_t bytes[MidiBuffer::kSysexCapacity];
  };
  ::sonore::detail::CollectorRing<PendingMidi, (size_t) MidiBuffer::kMaxEvents> hostMidi;
  ::sonore::detail::CollectorRing<PendingSysex, (size_t) MidiBuffer::kMaxSysex> hostSysex;

  /** Our own type/subtype/manufacturer, read back from the component the host
   *  opened. The class-info dictionary is REQUIRED to carry them -- it is the
   *  same dictionary a .aupreset file holds, and a host restoring one has to
   *  be able to tell whether the preset belongs to this plugin at all. */
  AudioComponentDescription componentDesc{};

  double sampleRate = 44100.0;
  UInt32 maxFrames = 1156; // AU's traditional default slice
  UInt32 chans = 2;        // the width the DSP runs at, fixed at initialize()

  /** The widths the host has DECLARED on the main input and output buses.
   *  They are separate because a host sets them separately, and holding one
   *  number for both meant whichever format arrived last silently won: auval
   *  set input 3 / output 1, we initialised happily, and it reported
   *  "Initialised Unit incorrectly set to InputChans:3 OutputChans:1" -- a
   *  configuration this plugin never advertised. */
  UInt32 mainInChans = 2;
  UInt32 mainOutChans = 2;
  /** The sidechain's own declared width, 1 or 2: the buffers render pulls
   *  it with. It was neither recorded nor reported -- the main input's width
   *  was reported for it, and render always pulled two buffers -- so a mono
   *  key was pulled as stereo, a mismatch the source answers with an error
   *  and the DSP hears as a sidechain that never moves. */
  UInt32 scInChans = 2;
  /** The AudioChannelLayout the host has set on the main bus, as it came, or
   *  nothing while it has not. One for both sides: what goes in is what comes
   *  out, channel for channel. */
  std::vector<UInt32> mainLayout;
  uint32_t mainLayoutBytes = 0;
  bool initialised = false;

  std::vector<float> scScratch[2]; // pulled sidechain (or stays silent)

  /** Output storage for the case where a host hands us an AudioBufferList with
   *  NULL mData. In AU's pull model that is not an error -- it means "render
   *  into your own buffer and tell me where it is" -- and AUBase keeps exactly
   *  such a buffer. Sized at initialize(), never in render(). */
  std::vector<float> outScratch;
  /** Aux output buses. An AU renders ONE element per call, so bus 0 computes
   *  everything into here and the later calls for the same timestamp copy
   *  their slice out -- the same thing AUBase does for multi-output units. */
  std::vector<float> auxScratch[clapwrap::kMaxAuxOutputs * clapwrap::kMaxAudioChannels];
  Float64 auxRenderedAt = -1.0;
  /** The main output of a block that another one was asked for first: in
   *  outScratch, until the host comes for it. No frames: none is held. */
  Float64 mainHeldAt = -1.0;
  UInt32 mainHeldFrames = 0;
  /** The packet list the emitted MIDI goes out in, room for a whole
   *  MidiBuffer: 64 full packets of short messages, and the SysEx with a
   *  packet's header to each message. In 32-bit words for
   *  the list's alignment. Here, not in
   *  render(): on the stack it made render's frame 21 KB, on every block of
   *  every instance, on a thread whose stack is the host's. [audio-thread] */
  uint32_t midiOutStorage[(sizeof(MIDIPacketList) + 64 * sizeof(MIDIPacket) +
                           MidiBuffer::kSysexCapacity + MidiBuffer::kMaxSysex * 16 + 3) / 4];

  /** Property listeners the host registered, so parameter and preset changes
   *  can be announced. As many as it likes, as AUBase has it: sixteen was
   *  the most, and the host learned of the seventeenth from an error about
   *  frames. Main thread only. */
  struct Listener {
    AudioUnitPropertyID property = 0;
    AudioUnitPropertyListenerProc proc = nullptr;
    void* userData = nullptr;
  };
  std::vector<Listener> listeners;

  /** RENDER notifications: a host watching every block go past, before and
   *  after. Metering strips, tap points and auval all use them, and the two
   *  selectors were simply missing from the dispatch table -- so the framework
   *  answered -4 (unimpErr) on behalf of a plugin that had never been asked.
   *  Fixed capacity, which the property listeners do not need: this list is
   *  READ on the audio thread. */
  struct RenderNotify {
    AURenderCallback proc = nullptr;
    void* userData = nullptr;
  };
  static constexpr int kMaxRenderNotifies = 8;
  /** The host's list, written by Add/RemoveRenderNotify -- which a host may
   *  call from its own thread WHILE the unit renders: AUBase keeps the list
   *  thread-safe for exactly that. Each field is atomic and every edit is
   *  bracketed by renderNotifySeq (odd while editing), the seqlock the
   *  parameters use (writeParamsTogether). Render never reads it directly:
   *  it copies it into renderNotifiesBlock once, at the top of each render.
   *  It was read in place, and a remove shifting the list under the loop
   *  had render call a cleared entry -- a jump to address zero. */
  struct SharedRenderNotify {
    std::atomic<AURenderCallback> proc{nullptr};
    std::atomic<void*> userData{nullptr};
  };
  SharedRenderNotify renderNotifies[kMaxRenderNotifies]{};
  std::atomic<int> numRenderNotifies{0};
  std::atomic<uint32_t> renderNotifySeq{0};
  /** [audio-thread] This render's copy: what Pre- and PostRender both call. */
  RenderNotify renderNotifiesBlock[kMaxRenderNotifies]{};
  int numRenderNotifiesBlock = 0;

  AUPreset currentPreset{};

  /** kAudioUnitProperty_RenderContextObserver, for a DSP that declares
   *  workgroupChanged() (audio_workgroup.h): a block the OS calls on the
   *  render thread, just before a render, whenever that thread's workgroup
   *  changes. Built by hand (apple_block.h) and kept HERE, flagged global, so
   *  no copy or release the OS makes of it can free it or move its capture;
   *  the OS stops rendering an instance before Close, which destroys it.
   *  mac_host_selftest checks the property's number against Apple's headers;
   *  no test has the OS call the block. */
  using ContextObserverInvoke = void (*)(void* block, const void* context);
  ::sonore::detail::BlockLiteral<Unit*, ContextObserverInvoke> contextObserver{};
  bool contextObserverReady = false;
  /** The workgroup the last render context named, held for the DSP. */
  AudioWorkgroup workgroup;
};

/** The block OUR factory allocates. Apple's public headers stopped shipping
 *  AudioComponentPlugInInstance with the classic CoreAudio SDK (macOS CI's
 *  first compile of this file proved it) -- but the only ABI the system cares
 *  about is that the returned pointer's first bytes are the
 *  AudioComponentPlugInInterface. The rest of the block is ours; the layout
 *  mirrors Apple's so the hard-won addressing rule stays true: the instance
 *  storage begins AT the mInstanceStorage field. */
struct AudioComponentPlugInInstance {
  AudioComponentPlugInInterface PlugInInterface;
  void* mConstruct;
  void* mDestruct;
  void* mPad[2]; // the first is ours: the Unit, once Open has made it
  UInt32 mInstanceStorage;
};

/** THE ONE WAY to reach the instance from a dispatched call. Apple's dispatch
 *  does `(AUBase*)&ACPI->mInstanceStorage`, and so must every one of our
 *  methods: `self` points at the BLOCK, and the Unit lives at an offset inside
 *  it. Open constructed it there and every other method used a bare
 *  `(Unit*) self` -- forty bytes early, on top of the interface pointers. auval
 *  is what finally said so out loud: the sample rate read 0 Hz, the current
 *  preset came back nameless and numbered 0, and the render test aborted, all
 *  of which are one object being written at one address and read at another.
 *  Global-scope parameters passed throughout, because those answers come from
 *  the static descriptor and never touch the instance -- which is exactly why
 *  a wrapper can look healthy while pointing at the wrong memory. */
inline Unit* unitOf(void* self) {
  return (Unit*) &((AudioComponentPlugInInstance*) self)->mInstanceStorage;
}


/**
 * [audio-thread] The OS's render-context observer: the render thread joined,
 * left or changed its workgroup, and the DSP is told before the render that
 * follows. Retaining the new workgroup and releasing the old one are atomic
 * counts -- nothing here allocates or waits, which a DSP's workgroupChanged()
 * must not do either (ThreadPool::offerAudioWorkgroup is built for it).
 */
inline void renderContextChanged(void* block, const void* context) {
  Unit* unit = ::sonore::detail::blockCapture<Unit*, Unit::ContextObserverInvoke>(block);
  if (!unit) return;
  const auto* rendering =
      static_cast<const ::sonore::detail::AudioUnitRenderContextMirror*>(context);
  unit->workgroup = rendering && rendering->workgroup
                        ? AudioWorkgroup::retaining(rendering->workgroup)
                        : AudioWorkgroup();
  dspWorkgroupChanged(unit->shared.dsp, unit->workgroup);
}

/** kAudioUnitProperty_RenderContextObserver, by number: macOS 11's SDK names
 *  it, older ones do not. tests/mac_host_constants.h checks it on a Mac. */
constexpr AudioUnitPropertyID kRenderContextObserver =
    (AudioUnitPropertyID) ::sonore::detail::kRenderContextObserverProperty;

/** Over a COPY of the list. A listener may take itself away while it is told,
 *  which moved the next one into its place: that one was passed over, and
 *  never heard of the change. One an earlier listener took away is not
 *  called. False: one of them closed the unit, and nothing of it is left.
 *  `scope` and `element` are where it changed. */
inline bool notifyListeners(Unit* unit, AudioUnitPropertyID property,
                            AudioUnitScope scope = kAudioUnitScope_Global, AudioUnitElement element = 0) {
  const std::weak_ptr<char> life = unit->life;
  const std::vector<Unit::Listener> told = unit->listeners;
  for (const Unit::Listener& l : told) {
    if (l.property != property || !l.proc) continue;
    bool still = false;
    for (const Unit::Listener& now : unit->listeners)
      still = still || (now.property == l.property && now.proc == l.proc && now.userData == l.userData);
    if (still) l.proc(l.userData, unit->hostInstance, property, scope, element);
    if (life.expired()) return false;
  }
  return true;
}

/** [main-thread] Every parameter just moved at once -- a preset, a restored
 *  session -- and the host wrote none of them. Its sliders, automation lanes
 *  and generic editor keep showing the old values until told, and AU says
 *  "all of them" with one notification on the wildcard id. */
inline void notifyAllParametersChanged(Unit* unit) {
  AudioUnitParameter p{};
  p.mAudioUnit = unit->hostInstance; // the HOST's handle, never our pointer
  p.mParameterID = kAUParameterListener_AnyParameter;
  p.mScope = kAudioUnitScope_Global;
  p.mElement = 0;
  AUParameterListenerNotify(nullptr, nullptr, &p);
}

/**
 * [main-thread] Tell the host what render could only record.
 *
 * The latency: a DSP whose look-ahead or oversampling is a switch moves it,
 * and a host re-reads kAudioUnitProperty_Latency and redoes its delay
 * compensation only when a listener on it fires. This unit never fired one,
 * so everything in parallel with it stayed early for the rest of the session.
 *
 * State no parameter carries: kAudioUnitProperty_ClassInfo firing is how an
 * AU says its saved state is no longer what the host last saved, so the
 * document is marked edited and a quit asks first. Without it a sample
 * loaded in the editor was gone at the next open of a project the host
 * thought unchanged.
 *
 * And the output guard's report, which AU has no host log for: stderr, once.
 *
 * Render posts it through the unit's News; the editor's clock delivers it
 * too, and so do the main-thread property setters that can move the latency,
 * and Uninitialize. Never render itself.
 */
inline void notifyHostOfChanges(Unit* unit) {
  if (clapwrap::HasLatency<SonoreDsp>::value) {
    const uint32_t latency = clapwrap::askLatency(unit->shared.dsp);
    if (latency != unit->shared.reportedLatency) {
      unit->shared.reportedLatency = latency;
      if (!notifyListeners(unit, kAudioUnitProperty_Latency)) return;
    }
  }
  const uint32_t tail = clapwrap::askTail(unit->shared.dsp);
  if (tail != unit->reportedTail) {
    unit->reportedTail = tail;
    if (!notifyListeners(unit, kAudioUnitProperty_TailTime)) return;
  }
  if (unit->stateDirtyPending.exchange(false, std::memory_order_acq_rel) &&
      !notifyListeners(unit, kAudioUnitProperty_ClassInfo))
    return;
  clapwrap::reportOutputGuard(&unit->shared);
}

/**
 * [main-thread] The plugin changed its own state -- a preset from its
 * editor's preset bar, an undo. Every parameter moved and the host wrote none
 * of them: the wildcard parameter notification, as for a restored session;
 * then ClassInfo, which is how an AU says its document changed, and the
 * latency if the preset moved it.
 */
inline void announceOwnStateLoad(Unit* unit) {
  unit->shared.uiEchoValid = false;
  notifyAllParametersChanged(unit);
  unit->stateDirtyPending.store(true, std::memory_order_release);
  notifyHostOfChanges(unit);
}

/** A name from the descriptor, for the host to release. Never null: a host
 *  releases a name it was told there is, and releasing null is a crash. One
 *  that is not UTF-8 -- a source file saved in an older encoding -- made one,
 *  and is read as Latin-1, which every byte is. */
inline CFStringRef newString(const char* text) {
  if (!text) text = "";
  CFStringRef made = CFStringCreateWithCString(nullptr, text, kCFStringEncodingUTF8);
  return made ? made : CFStringCreateWithCString(nullptr, text, kCFStringEncodingISOLatin1);
}

/** The text of a host's string, which stays the host's. */
inline std::string utf8Of(CFStringRef text) {
  if (!text || CFGetTypeID(text) != CFStringGetTypeID()) return {};
  const CFIndex room =
      CFStringGetMaximumSizeForEncoding(CFStringGetLength(text), kCFStringEncodingUTF8) + 1;
  std::vector<char> bytes((size_t) (room > 1 ? room : 1), 0);
  if (!CFStringGetCString(text, bytes.data(), (CFIndex) bytes.size(), kCFStringEncodingUTF8))
    return {};
  return bytes.data();
}

/** [main-thread] The preset the editor loaded becomes the unit's present
 *  preset: a host's preset menu shows its name, as it does a factory one's,
 *  numbered -1 when it is the user's own. */
inline void announcePresetSelected(Unit* unit) {
  const PresetManager::Selection& selection = unit->shared.presets.selection();
  CFStringRef name = newString(selection.name.c_str());
  if (!name) return;
  if (unit->currentPreset.presetName) CFRelease(unit->currentPreset.presetName);
  unit->currentPreset.presetNumber =
      selection.origin == PresetManager::Origin::Factory ? (SInt32) selection.factoryIndex : -1;
  unit->currentPreset.presetName = name; // the create's reference is the unit's
  notifyListeners(unit, kAudioUnitProperty_PresentPreset);
}

// ── Parameters ───────────────────────────────────────────────────────────────
// AU speaks PLAIN values, like ours: no normalisation, unlike VST3. The unit
// enum is the only translation, and picking the wrong one makes a host display
// "3.5 dB" for a frequency.

inline AudioUnitParameterUnit unitFor(const ParamInfo& p) {
  if (!p.unit || !p.unit[0]) {
    // An on and off a host draws as a box to tick, and sets to 0 or 1: only
    // for a switch those are the two positions of.
    if (p.stepCount == 2 && p.minValue == 0.0f && p.maxValue == 1.0f)
      return kAudioUnitParameterUnit_Boolean;
    return kAudioUnitParameterUnit_Generic;
  }
  if (std::strcmp(p.unit, "dB") == 0) return kAudioUnitParameterUnit_Decibels;
  if (std::strcmp(p.unit, "Hz") == 0) return kAudioUnitParameterUnit_Hertz;
  if (std::strcmp(p.unit, "%") == 0) return kAudioUnitParameterUnit_Percent;
  if (std::strcmp(p.unit, "s") == 0) return kAudioUnitParameterUnit_Seconds;
  if (std::strcmp(p.unit, "ms") == 0) return kAudioUnitParameterUnit_Milliseconds;
  return kAudioUnitParameterUnit_CustomUnit;
}

inline OSStatus getParameter(void* self, AudioUnitParameterID id, AudioUnitScope scope,
                             AudioUnitElement element, AudioUnitParameterValue* value) {
  auto* unit = unitOf(self);
  if (scope != kAudioUnitScope_Global || element != 0 || !value) return kAudioUnitErr_InvalidScope;
  if (id >= (AudioUnitParameterID) SONORE_NUM_PARAMS) return kAudioUnitErr_InvalidParameter;
  *value = clapwrap::shownValue(unit->shared, (int) id);
  return noErr;
}

inline OSStatus setParameter(void* self, AudioUnitParameterID id, AudioUnitScope scope,
                             AudioUnitElement element, AudioUnitParameterValue value, UInt32) {
  auto* unit = unitOf(self);
  if (scope != kAudioUnitScope_Global || element != 0) return kAudioUnitErr_InvalidScope;
  if (id >= (AudioUnitParameterID) SONORE_NUM_PARAMS) return kAudioUnitErr_InvalidParameter;
  unit->ramps[id].pending.store(false, std::memory_order_relaxed); // this came after it
  unit->shared.params[id] = clampToRange(kDesc.params[id], value);
  return noErr;
}

/**
 * [audio-thread] Automation for the block that is rendered next.
 *
 * Block granularity, which is what the toolkit's smoothers exist to make
 * inaudible: a parameter has the value it ends the block with. Which of
 * several events that is goes by where they are in the block, for a host
 * promises no order. An event for another scope or element is not ours: one
 * for the input scope moved the global parameter with the same number.
 */
inline OSStatus scheduleParameters(void* self, const AudioUnitParameterEvent* events,
                                   UInt32 numEvents) {
  auto* unit = unitOf(self);
  if (!events && numEvents > 0) return kAudioUnitErr_InvalidParameter;
  SInt32 heardAt[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
  for (SInt32& at : heardAt) at = INT32_MIN;
  for (UInt32 i = 0; i < numEvents; ++i) {
    const auto& e = events[i];
    if (e.scope != kAudioUnitScope_Global || e.element != 0) continue;
    if (e.parameter >= (AudioUnitParameterID) SONORE_NUM_PARAMS) continue;
    const bool ramped = e.eventType == kParameterEvent_Ramped;
    const SInt32 at = ramped ? e.eventValues.ramp.startBufferOffset
                             : (SInt32) e.eventValues.immediate.bufferOffset;
    if (at < heardAt[e.parameter]) continue;
    heardAt[e.parameter] = at;
    Unit::Ramp& ramp = unit->ramps[e.parameter];
    if (ramped) {
      ramp.startOffset = at;
      ramp.duration = e.eventValues.ramp.durationInFrames;
      ramp.startValue = e.eventValues.ramp.startValue;
      ramp.endValue = e.eventValues.ramp.endValue;
      ramp.pending.store(true, std::memory_order_release);
      unit->anyRamp.store(true, std::memory_order_release);
    } else {
      ramp.pending.store(false, std::memory_order_relaxed);
      unit->shared.params[e.parameter] =
          clampToRange(kDesc.params[e.parameter], e.eventValues.immediate.value);
    }
  }
  return noErr;
}

/** [audio-thread] Where the scheduled ramps have got to by the end of a block
 *  this long. A ramp may be longer than the block, and the host sends it again
 *  with each block it goes through, starting further and further back. Every
 *  one was taken at its end value, so a fade over a bar was a jump at its
 *  first block. */
inline void followRamps(Unit* unit, UInt32 frames) {
  if (!unit->anyRamp.exchange(false, std::memory_order_acquire)) return;
  for (int i = 0; i < SONORE_NUM_PARAMS; ++i) {
    Unit::Ramp& ramp = unit->ramps[i];
    if (!ramp.pending.exchange(false, std::memory_order_acquire)) continue;
    const double through = ramp.duration > 0
                               ? ((double) frames - (double) ramp.startOffset) / (double) ramp.duration
                               : 1.0;
    float value = ramp.endValue;
    if (through < 1.0)
      value = (float) (ramp.startValue +
                       (ramp.endValue - ramp.startValue) * (through > 0.0 ? through : 0.0));
    unit->shared.params[i] = clampToRange(kDesc.params[i], value);
  }
}

/** Private property: hands the Cocoa view factory the Unit* behind a host's
 *  AudioUnit handle. That handle is an opaque wrapper owned by the
 *  AudioComponent framework; CASTING it is a crash, so the view asks the
 *  instance itself, through the one channel a host guarantees to route:
 *  AudioUnitGetProperty. Custom property IDs live at 64000 and above. */
constexpr AudioUnitPropertyID kSonorePropertyUnitPointer = 64901;

/** The Cocoa view factory's class name, unique to THIS binary.
 *
 *  The name is handed to the host through kAudioUnitProperty_CocoaUI and
 *  registered with the Objective-C runtime by au_view.h; both read it here
 *  so they cannot disagree. Unique per image, because the runtime has one
 *  class namespace per process and two plugins built from different SDK
 *  versions would otherwise share one class whose methods live in whichever
 *  binary registered first -- see cocoa::uniqueClassName. */
inline const char* auViewFactoryClassName() {
  struct Name {
    char text[96];
  };
  static const Name name = [] { // whole before any thread sees it
    Name made = {};
    std::snprintf(made.text, sizeof(made.text), "SonoreAUViewFactory_%llx",
                  (unsigned long long) (uintptr_t) (void*) &auViewFactoryClassName);
    return made;
  }();
  return name.text;
}

/** What makes the view: au_view.h, when the plugin includes it. */
using ViewMaker = void* (*)(void* audioUnit, double width, double height);
inline ViewMaker& viewMaker() {
  static ViewMaker maker = nullptr;
  return maker;
}

/** The class cmake/au_view_factory.mm compiled in, which a host can find in the
 *  bundle as well as by name. Null in a plugin built without sonore_add_au(),
 *  and then the one au_view.h registers is the best there is. */
inline const char*& compiledViewClass() {
  static const char* name = nullptr;
  return name;
}

// ── Properties ───────────────────────────────────────────────────────────────

inline void fillStreamFormat(AudioStreamBasicDescription* format, double sampleRate,
                             UInt32 channels) {
  std::memset(format, 0, sizeof(*format));
  format->mSampleRate = sampleRate;
  format->mFormatID = kAudioFormatLinearPCM;
  // Non-interleaved float is what every AU host expects and what our planar DSP
  // already speaks; interleaving would mean a copy per block for nothing.
  format->mFormatFlags = kAudioFormatFlagsNativeFloatPacked | kAudioFormatFlagIsNonInterleaved;
  format->mBytesPerPacket = sizeof(float);
  format->mFramesPerPacket = 1;
  format->mBytesPerFrame = sizeof(float);
  format->mChannelsPerFrame = channels;
  format->mBitsPerChannel = 32;
}

/** The main bus of a plugin that can be wider than stereo. For any other the
 *  answer is never in doubt. */
inline bool hasLayout(AudioUnitScope scope, AudioUnitElement element) {
  return clapwrap::maxMainChannels() > 2 && scope != kAudioUnitScope_Global && element == 0 &&
         validScope(scope, element);
}

/** What the main bus's channels are, as the host set it or as they are taken
 *  to be; `bytes` of it. */
inline const AudioChannelLayout* currentLayout(const Unit* unit, AudioUnitScope scope, AudioChannelLayout* usual,
                                               UInt32* bytes) {
  const UInt32 width = scope == kAudioUnitScope_Input ? unit->mainInChans : unit->mainOutChans;
  const auto* set = reinterpret_cast<const AudioChannelLayout*>(unit->mainLayout.data());
  if (!unit->mainLayout.empty() && apple::channelsOfLayout(set, unit->mainLayoutBytes) == width) {
    *bytes = unit->mainLayoutBytes;
    return set;
  }
  *usual = AudioChannelLayout{};
  usual->mChannelLayoutTag = apple::usualLayoutTag(width);
  *bytes = (UInt32) apple::kLayoutHead;
  return usual;
}

inline OSStatus getPropertyInfo(void* self, AudioUnitPropertyID property, AudioUnitScope scope,
                                AudioUnitElement element, UInt32* outSize, Boolean* outWritable) {
  auto* unit = unitOf(self);
  UInt32 size = 0;
  Boolean writable = false;

  switch (property) {
    case kAudioUnitProperty_StreamFormat:
      if (!validScope(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(AudioStreamBasicDescription);
      // Writable only while UNINITIALISED, as AUBase is: prepare() has already
      // been given a width and a rate, and changing them underneath it would
      // leave the DSP sized for a format the host is no longer sending.
      writable = !unit->initialised;
      break;
    case kAudioUnitProperty_SampleRate:
      if (!validScope(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(Float64);
      writable = !unit->initialised; // a stream format's half: see StreamFormat
      break;
    case kAudioUnitProperty_MaximumFramesPerSlice:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(UInt32);
      writable = true;
      break;
    case kAudioUnitProperty_ParameterList:
      // Every parameter we have is global. Reporting the same list on the
      // input and output scopes told auval there were four parameters there,
      // it asked AudioUnitGetParameter for each, and got InvalidScope back
      // four times -- a contradiction we published ourselves. A scope with no
      // parameters answers with an EMPTY list, which is what AUBase does.
      size = globalOnly(scope, element)
                 ? (UInt32) (sizeof(AudioUnitParameterID) * SONORE_NUM_PARAMS)
                 : 0;
      break;
    case kAudioUnitProperty_ParameterInfo:
      size = sizeof(AudioUnitParameterInfo);
      break;
    // The text of a value, both ways: what CLAP's value_to_text and VST3's
    // getParamStringByValue already gave. Without them an AU host showed the
    // raw number -- a filter type as "2.00", a mode as "1.00" -- and could
    // not take typed text at all.
    case kAudioUnitProperty_ParameterValueStrings:
      // The element is the parameter. Only a named choice has a list.
      if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
      if (element >= (AudioUnitElement) kDesc.numParams || !isNamedChoice(kDesc.params[element]))
        return kAudioUnitErr_InvalidProperty;
      size = sizeof(CFArrayRef);
      break;
    case kAudioUnitProperty_ParameterStringFromValue:
      if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
      size = sizeof(AudioUnitParameterStringFromValue);
      break;
    case kAudioUnitProperty_ParameterValueFromString:
      if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
      size = sizeof(AudioUnitParameterValueFromString);
      break;
    case kAudioUnitProperty_ParameterClumpName:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(AudioUnitParameterNameInfo);
      break;
    case kAudioUnitProperty_ElementCount:
      size = sizeof(UInt32);
      break;
    case kAudioUnitProperty_ElementName:
      // What a host writes beside a bus. It was refused, so the outputs of a
      // plugin with several had numbers where every other format had names.
      if ((scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output) ||
          !validScope(scope, element))
        return kAudioUnitErr_InvalidScope;
      size = sizeof(CFStringRef);
      break;
    case kAudioUnitProperty_Latency:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(Float64);
      break;
    case kAudioUnitProperty_TailTime:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(Float64);
      break;
    case kAudioUnitProperty_BypassEffect:
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(UInt32);
      writable = true;
      break;
    case kAudioUnitProperty_SupportsMPE:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(UInt32);
      break;
    case kAudioUnitProperty_OfflineRender:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(UInt32);
      writable = true;
      break;
    case kAudioUnitProperty_HostCallbacks:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(HostCallbackInfo);
      writable = true;
      break;
    case kAudioUnitProperty_ContextName:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(CFStringRef);
      writable = true;
      break;
    case kAudioUnitProperty_AUHostIdentifier:
      // Write only, as Apple documents it: the host names itself (see
      // setProperty). A get falls to getPropertyBody's default, refused.
      if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
      size = sizeof(AUHostVersionIdentifier);
      writable = true;
      break;
    case kAudioUnitProperty_MIDIOutputCallbackInfo:
      if (!kDesc.producesMidi) return kAudioUnitErr_InvalidProperty;
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(CFArrayRef);
      break;
    case kAudioUnitProperty_MIDIOutputCallback:
      if (!kDesc.producesMidi) return kAudioUnitErr_InvalidProperty;
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(AUMIDIOutputCallbackStruct);
      writable = true;
      break;
    case kAudioUnitProperty_SupportedNumChannels:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(AUChannelInfo) *
             (clapwrap::maxMainChannels() - clapwrap::minMainChannels() + 1);
      break;
    case kAudioUnitProperty_SupportedChannelLayoutTags:
      if (clapwrap::maxMainChannels() <= 2) return kAudioUnitErr_InvalidProperty;
      if (!hasLayout(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(UInt32) * (clapwrap::maxMainChannels() - clapwrap::minMainChannels() + 1);
      break;
    case kAudioUnitProperty_AudioChannelLayout: {
      if (clapwrap::maxMainChannels() <= 2) return kAudioUnitErr_InvalidProperty;
      if (!hasLayout(scope, element)) return kAudioUnitErr_InvalidScope;
      AudioChannelLayout usual;
      currentLayout(unit, scope, &usual, &size);
      writable = !unit->initialised;
      break;
    }
    case kAudioUnitProperty_SetRenderCallback:
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      if (scope != kAudioUnitScope_Input) return kAudioUnitErr_InvalidScope;
      size = sizeof(AURenderCallbackStruct);
      writable = true;
      break;
    case kAudioUnitProperty_MakeConnection:
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      if (!validScope(scope, element) || scope != kAudioUnitScope_Input)
        return kAudioUnitErr_InvalidScope;
      size = sizeof(AudioUnitConnection);
      writable = true;
      break;
    case kAudioUnitProperty_FactoryPresets:
      if (kDesc.numPresets <= 0) return kAudioUnitErr_InvalidProperty;
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(CFArrayRef);
      break;
    case kAudioUnitProperty_PresentPreset:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(AUPreset);
      writable = true;
      break;
    case kAudioUnitProperty_ClassInfo:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(CFPropertyListRef);
      writable = true;
      break;
    case kSonorePropertyUnitPointer:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      size = sizeof(void*);
      break;
    case kAudioUnitProperty_CocoaUI:
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      if (!viewMaker()) return kAudioUnitErr_InvalidProperty; // no view is no answer
      size = sizeof(AudioUnitCocoaViewInfo);
      break;
    case kRenderContextObserver:
      // Offered only by a DSP that asked to hear its workgroup: the property
      // is how a unit tells the OS it renders on helper threads of its own.
      // CLAP, VST3 and LV2 have no equivalent, so there the hook is never
      // called -- said in audio_workgroup.h.
      // The trait by `if constexpr`: MSVC 2022 calls `!Trait || x` a constant
      // condition (C4127) for a DSP without the hook.
      if constexpr (!::sonore::detail::HasWorkgroupHook<SonoreDsp>::value) {
        return kAudioUnitErr_InvalidProperty;
      } else {
        if (!unit->contextObserverReady) return kAudioUnitErr_InvalidProperty;
        if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
        size = sizeof(void*);
        break;
      }
    default:
      return kAudioUnitErr_InvalidProperty;
  }
  (void) unit;
  if (outSize) *outSize = size;
  if (outWritable) *outWritable = writable;
  return noErr;
}

/** The plugin's state as a CFDictionary, which is what AU persists. The bytes
 *  inside are the SAME versioned `SNRS` blob the other formats write, so one
 *  product has one state format however it was loaded. Null when the DSP's
 *  saveState() threw. */
inline CFPropertyListRef buildClassInfo(Unit* unit) {
  CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
      nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

  // The four identity fields are not optional: auval refuses the dictionary
  // outright ("Class Data does not have required field:<type> ==
  // componentType") and a host cannot tell one plugin's .aupreset from
  // another's without them.
  auto putNumber = [dict](const char* key, SInt32 value) {
    CFNumberRef ref = CFNumberCreate(nullptr, kCFNumberSInt32Type, &value);
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFDictionarySetValue(dict, k, ref);
    CFRelease(k);
    CFRelease(ref);
  };
  putNumber(kAUPresetVersionKey, (SInt32) clapwrap::kStateVersion);
  putNumber(kAUPresetTypeKey, (SInt32) unit->componentDesc.componentType);
  putNumber(kAUPresetSubtypeKey, (SInt32) unit->componentDesc.componentSubType);
  putNumber(kAUPresetManufacturerKey, (SInt32) unit->componentDesc.componentManufacturer);

  // The name is what a host shows in its preset menu. Without it the current
  // preset reads as an unnamed slot 0, whatever the unit actually has loaded.
  CFStringRef presetName = unit->currentPreset.presetName;
  CFDictionarySetValue(dict, CFSTR(kAUPresetNameKey),
                       presetName ? presetName : CFSTR("Default"));

  // The FULL versioned SNRS blob, built by the one shared serializer -- params,
  // bypass, selected preset, editor size AND the DSP's StateBag -- so a
  // sampler's loaded file survives a Logic/Live session. This used to store
  // only the params array plus a bypass flag, silently dropping the bag (and
  // the preset and the editor size) that every other format keeps; the doc
  // comment above claimed the SNRS blob while the code wrote neither the bag
  // nor the header. One CFData now, the same bytes CLAP/VST3/LV2 write.
  std::vector<uint8_t> blob;
  const bool saved = clapwrap::saveStateBody(&unit->shared, [&blob](const void* d, size_t n) -> size_t {
    const auto* p = (const uint8_t*) d;
    blob.insert(blob.end(), p, p + n);
    return n;
  });
  if (!saved) {
    CFRelease(dict);
    return nullptr;
  }
  CFDataRef data = CFDataCreate(nullptr, blob.empty() ? nullptr : blob.data(),
                                (CFIndex) blob.size());
  CFDictionarySetValue(dict, CFSTR("SonoreState"), data);
  CFRelease(data);
  return dict;
}

inline OSStatus applyClassInfo(Unit* unit, CFPropertyListRef plist) {
  if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) return kAudioUnitErr_InvalidPropertyValue;
  auto dict = (CFDictionaryRef) plist;

  // A class-info dictionary is a .aupreset, and a .aupreset carries whose it
  // is. Loading another plugin's file would apply that plugin's parameter
  // values to ours by index -- plausible numbers, wrong meaning -- so the
  // identity is checked before a byte of state is read. A dictionary that
  // simply omits the fields is accepted: our own older blobs did.
  auto matches = [dict](const char* key, OSType mine) {
    CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    auto number = (CFNumberRef) CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (!number || CFGetTypeID(number) != CFNumberGetTypeID()) return true;
    SInt32 theirs = 0;
    CFNumberGetValue(number, kCFNumberSInt32Type, &theirs);
    return (OSType) theirs == mine;
  };
  if (!matches(kAUPresetTypeKey, unit->componentDesc.componentType) ||
      !matches(kAUPresetSubtypeKey, unit->componentDesc.componentSubType) ||
      !matches(kAUPresetManufacturerKey, unit->componentDesc.componentManufacturer))
    return kAudioUnitErr_InvalidPropertyValue;

  auto data = (CFDataRef) CFDictionaryGetValue(dict, CFSTR("SonoreState"));
  if (!data || CFGetTypeID(data) != CFDataGetTypeID()) return kAudioUnitErr_InvalidPropertyValue;

  const UInt8* bytes = CFDataGetBytePtr(data);
  const CFIndex length = CFDataGetLength(data);
  // The same shared parser every other format uses: params, bypass, preset,
  // editor size and the StateBag, tolerant of a changed param count and handing
  // an empty bag to a DSP whose blob predates bags. Walk the CFData by offset;
  // the get callback returns 0 (EOF) once the bag has consumed the rest, which
  // is how the serializer knows the bag ended.
  size_t offset = 0;
  const bool bypassed = unit->shared.bypass.engaged;
  const bool loaded =
      clapwrap::loadStateBody(&unit->shared,
                              [bytes, length, &offset](void* dst, size_t want) -> size_t {
                                const size_t remaining = (size_t) length - offset;
                                const size_t n = want < remaining ? want : remaining;
                                if (n) std::memcpy(dst, bytes + offset, n);
                                offset += n;
                                return n;
                              });
  // A blob the parser refused is an error the host should hear. This
  // returned noErr whatever happened, so a damaged session or a truncated
  // .aupreset "loaded" and left the plugin as it was, with nothing said.
  if (!loaded) return kAudioUnitErr_InvalidPropertyValue;

  // The preset's NAME, as saved: a host's preset menu shows it, and it read
  // "Default" -- or whatever was loaded before -- after every reopen. Number
  // -1, as for any preset that is not one of the factory list's.
  auto name = (CFStringRef) CFDictionaryGetValue(dict, CFSTR(kAUPresetNameKey));
  if (name && CFGetTypeID(name) == CFStringGetTypeID()) {
    if (unit->currentPreset.presetName) CFRelease(unit->currentPreset.presetName);
    unit->currentPreset.presetNumber = -1;
    unit->currentPreset.presetName = name;
    CFRetain(name);
  }

  unit->shared.uiEchoValid = false;
  notifyAllParametersChanged(unit);
  notifyListeners(unit, kAudioUnitProperty_PresentPreset);
  // The state brings its bypass, and the host's own button has to follow.
  if (!kDesc.isInstrument && bypassed != unit->shared.bypass.engaged)
    notifyListeners(unit, kAudioUnitProperty_BypassEffect);
  return noErr;
}

/** Fills the buffer. The size check is its CALLER's job -- see getProperty. */
inline OSStatus getPropertyBody(void* self, AudioUnitPropertyID property, AudioUnitScope scope,
                                AudioUnitElement element, void* outData) {
  auto* unit = unitOf(self);
  if (!outData) return kAudioUnitErr_InvalidPropertyValue;

  switch (property) {
    case kAudioUnitProperty_StreamFormat:
      if (!validScope(scope, element)) return kAudioUnitErr_InvalidScope;
      // An AUX output has its OWN declared width -- reporting the main bus's
      // for all of them would tell a host to wire a stereo band split into a
      // mono bus, or the reverse. Element 0 of any scope is the main bus.
      fillStreamFormat((AudioStreamBasicDescription*) outData, unit->sampleRate,
                       (scope == kAudioUnitScope_Output && element > 0)
                           ? clapwrap::auxBusChannels(element - 1)
                       : scope == kAudioUnitScope_Input
                           ? (element == 1 ? unit->scInChans : unit->mainInChans)
                           : unit->mainOutChans);
      return noErr;

    case kAudioUnitProperty_SampleRate:
      *(Float64*) outData = unit->sampleRate;
      return noErr;

    case kAudioUnitProperty_MaximumFramesPerSlice:
      *(UInt32*) outData = unit->maxFrames;
      return noErr;

    case kAudioUnitProperty_ElementCount:
      *(UInt32*) outData = elementCountFor(scope);
      return noErr;

    case kAudioUnitProperty_ElementName: {
      if ((scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output) ||
          !validScope(scope, element))
        return kAudioUnitErr_InvalidScope;
      const bool input = scope == kAudioUnitScope_Input;
      const char* name = element == 0 ? (input ? "Input" : "Output")
                         : input      ? "Sidechain"
                                      : kDesc.auxOutputs[element - 1].name;
      // The host's to release, as every CFString a unit hands out is.
      CFStringRef text = newString(name);
      if (!text) return kAudioUnitErr_InvalidPropertyValue;
      *(CFStringRef*) outData = text;
      return noErr;
    }

    case kAudioUnitProperty_ParameterList: {
      if (!globalOnly(scope, element)) return noErr; // an empty list, as promised
      auto* ids = (AudioUnitParameterID*) outData;
      for (int i = 0; i < SONORE_NUM_PARAMS; ++i) ids[i] = (AudioUnitParameterID) i;
      return noErr;
    }

    case kAudioUnitProperty_ParameterClumpName: {
      // inID carries the clump the host wants named; ids are 1-based.
      auto* clump = (AudioUnitParameterNameInfo*) outData;
      const GroupTable& groups = clapwrap::descriptorGroups();
      const int index = (int) clump->inID - 1;
      if (index < 0 || index >= groups.count) return kAudioUnitErr_InvalidPropertyValue;
      clump->outName =
          newString(groups.names[index]);
      return noErr;
    }

    case kAudioUnitProperty_ParameterInfo: {
      // The host passes the id in as the element.
      if (element >= (AudioUnitElement) kDesc.numParams) return kAudioUnitErr_InvalidParameter;
      const ParamInfo& p = kDesc.params[element];
      auto* info = (AudioUnitParameterInfo*) outData;
      std::memset(info, 0, sizeof(*info));
      copyUtf8(info->name, sizeof(info->name), p.label);
      info->cfNameString = newString(p.label);
      info->unit = unitFor(p);
      // A named choice is Indexed, and its names come from
      // ParameterValueStrings: a host draws it as a menu.
      if (isNamedChoice(p)) info->unit = kAudioUnitParameterUnit_Indexed;
      if (info->unit == kAudioUnitParameterUnit_CustomUnit)
        info->unitName = newString(p.unit);
      info->minValue = p.minValue;
      info->maxValue = p.maxValue;
      info->defaultValue = p.defaultValue;
      info->flags = kAudioUnitParameterFlag_IsReadable |
                    kAudioUnitParameterFlag_HasCFNameString |
                    kAudioUnitParameterFlag_CFNameRelease;
      // AU has one flag where CLAP and VST3 have two: writable or not.
      //
      //   readOnly     maps exactly -- drop IsWritable and the host displays
      //                the value without offering to set it, and MeterReadOnly
      //                has it read again as it draws, which is how a reading
      //                moves in a format whose hosts come and ask.
      //   automatable  has no equivalent. AU hosts automate anything
      //                writable, so a parameter that says it should not be
      //                automated stays writable and is automated anyway.
      //                Refusing to make it writable would be worse: the user
      //                could no longer change it either.
      //   hidden       has no equivalent either; AU's parameter list is the
      //                whole list.
      info->flags |= p.readOnly ? kAudioUnitParameterFlag_MeterReadOnly : kAudioUnitParameterFlag_IsWritable;
      // Every value has text, from ParameterStringFromValue: the same text
      // the other formats show.
      info->flags |= kAudioUnitParameterFlag_ValuesHaveStrings;
      // Without it a host may move a parameter in the 128 steps of a MIDI
      // control: a semitone each, over the range of a filter.
      if (!p.readOnly && (p.stepCount == 0 || p.stepCount > 128))
        info->flags |= kAudioUnitParameterFlag_IsHighResolution;
      // AU has display CURVES rather than an exponent: the host picks the
      // shape from a flag. Logarithmic is the one that matches a skew below
      // one, which is every frequency and time control there is. A skew
      // ABOVE one has no AU flag and falls back to linear rather than being
      // approximated by the wrong curve.
      if (p.skew > 0.0f && p.skew < 1.0f)
        info->flags |= kAudioUnitParameterFlag_DisplayLogarithmic;
      // AU groups parameters into numbered "clumps"; the host asks for each
      // clump's name separately. Clump 0 means ungrouped, so ids start at 1.
      {
        const GroupTable& groups = clapwrap::descriptorGroups();
        const int g = groups.indexOf(p.group);
        if (g >= 0) {
          info->clumpID = (UInt32) (g + 1);
          info->flags |= kAudioUnitParameterFlag_HasClump;
        }
      }
      return noErr;
    }

    case kAudioUnitProperty_ParameterValueStrings: {
      const ParamInfo& p = kDesc.params[element]; // checked by getPropertyInfo
      CFStringRef names[256];
      const int count = p.stepCount < 256 ? p.stepCount : 256;
      for (int k = 0; k < count; ++k)
        names[k] = newString(p.valueNames[k]);
      // The array keeps its own references; the caller releases the array.
      CFArrayRef array = CFArrayCreate(nullptr, (const void**) names, count, &kCFTypeArrayCallBacks);
      for (int k = 0; k < count; ++k) CFRelease(names[k]);
      *(CFArrayRef*) outData = array;
      return noErr;
    }

    case kAudioUnitProperty_ParameterStringFromValue: {
      auto* request = (AudioUnitParameterStringFromValue*) outData;
      if (request->inParamID >= (AudioUnitParameterID) kDesc.numParams)
        return kAudioUnitErr_InvalidParameter;
      // No value given means the current one.
      const float value =
          request->inValue ? (float) *request->inValue
                           : clapwrap::shownValue(unit->shared, (int) request->inParamID);
      char text[96];
      formatParamValue(kDesc.params[request->inParamID], value, text, sizeof(text));
      request->outString = newString(text);
      return noErr;
    }

    case kAudioUnitProperty_ParameterValueFromString: {
      auto* request = (AudioUnitParameterValueFromString*) outData;
      if (request->inParamID >= (AudioUnitParameterID) kDesc.numParams)
        return kAudioUnitErr_InvalidParameter;
      char text[128] = {};
      if (!request->inString ||
          !CFStringGetCString(request->inString, text, sizeof(text), kCFStringEncodingUTF8))
        return kAudioUnitErr_InvalidPropertyValue;
      float value = 0.0f;
      if (!parseParamValue(kDesc.params[request->inParamID], text, &value))
        return kAudioUnitErr_InvalidPropertyValue;
      request->outValue = value;
      return noErr;
    }

    case kAudioUnitProperty_Latency: {
      const uint32_t latency = clapwrap::askLatency(unit->shared.dsp);
      // What the host knows now, so no listener fires to tell it again.
      unit->shared.reportedLatency = latency;
      *(Float64*) outData =
          unit->sampleRate > 0.0 ? (Float64) latency / unit->sampleRate : 0.0;
      return noErr;
    }

    case kAudioUnitProperty_TailTime: {
      const uint32_t tail = clapwrap::askTail(unit->shared.dsp);
      unit->reportedTail = tail; // as the latency above
      *(Float64*) outData = unit->sampleRate > 0.0 ? (Float64) tail / unit->sampleRate : 0.0;
      return noErr;
    }

    case kAudioUnitProperty_BypassEffect:
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      *(UInt32*) outData = unit->shared.bypass.engaged ? 1 : 0;
      return noErr;

    case kAudioUnitProperty_SupportsMPE:
      // Whether a host may send it a finger to a channel.
      *(UInt32*) outData = kDesc.supportsMpe ? 1 : 0;
      return noErr;

    case kAudioUnitProperty_OfflineRender:
      *(UInt32*) outData = unit->shared.offline ? 1 : 0;
      return noErr;

    case kAudioUnitProperty_HostCallbacks:
      *(HostCallbackInfo*) outData = unit->wiring.hostCallbacks;
      return noErr;

    case kAudioUnitProperty_ContextName:
      // The host's to release.
      *(CFStringRef*) outData =
          unit->shared.trackInfo.hasName ? newString(unit->shared.trackInfo.name.c_str()) : nullptr;
      return noErr;

    case kAudioUnitProperty_MIDIOutputCallbackInfo: {
      // The names of the MIDI streams we emit; a host lists these for routing.
      if (!kDesc.producesMidi) return kAudioUnitErr_InvalidProperty;
      CFStringRef name = CFSTR("MIDI Out");
      CFArrayRef array = CFArrayCreate(nullptr, (const void**) &name, 1,
                                       &kCFTypeArrayCallBacks);
      *(CFArrayRef*) outData = array; // the host owns it from here
      return noErr;
    }

    case kAudioUnitProperty_SupportedNumChannels: {
      // One entry per supported width; auval reads exactly the byte count the
      // property-info promised, so the two must agree.
      auto* info = (AUChannelInfo*) outData;
      int i = 0;
      for (uint32_t n = clapwrap::minMainChannels(); n <= clapwrap::maxMainChannels();
           ++n, ++i) {
        info[i].inChannels = kDesc.isInstrument ? 0 : (SInt16) n;
        info[i].outChannels = (SInt16) n;
      }
      return noErr;
    }

    case kAudioUnitProperty_SupportedChannelLayoutTags: {
      auto* tags = (UInt32*) outData;
      for (uint32_t n = clapwrap::minMainChannels(); n <= clapwrap::maxMainChannels(); ++n)
        *tags++ = apple::usualLayoutTag(n);
      return noErr;
    }

    case kAudioUnitProperty_AudioChannelLayout: {
      AudioChannelLayout usual;
      UInt32 bytes = 0;
      const AudioChannelLayout* layout = currentLayout(unit, scope, &usual, &bytes);
      std::memcpy(outData, layout, bytes);
      return noErr;
    }

    case kAudioUnitProperty_FactoryPresets: {
      if (kDesc.numPresets <= 0) return kAudioUnitErr_InvalidProperty;
      // The convention is a CFArray of AUPreset POINTERS: hosts cast each
      // element straight to (const AUPreset*). The structs therefore live in
      // process-lifetime static storage, and the array stores raw pointers
      // (null callbacks). An earlier version wrapped them in CFData, which
      // hands the host a pointer to the WRAPPER, misread as a preset.
      static const AUPreset* presets = [] {
        auto* list = new AUPreset[kDesc.numPresets];
        for (int i = 0; i < kDesc.numPresets; ++i) {
          list[i].presetNumber = i;
          list[i].presetName = newString(kDesc.presets[i].name);
        }
        return (const AUPreset*) list;
      }();
      CFMutableArrayRef array = CFArrayCreateMutable(nullptr, kDesc.numPresets, nullptr);
      if (!array) return kAudioUnitErr_InvalidPropertyValue;
      for (int i = 0; i < kDesc.numPresets; ++i) CFArrayAppendValue(array, &presets[i]);
      *(CFArrayRef*) outData = array; // the host releases the array
      return noErr;
    }

    case kAudioUnitProperty_PresentPreset:
      *(AUPreset*) outData = unit->currentPreset;
      if (unit->currentPreset.presetName) CFRetain(unit->currentPreset.presetName);
      return noErr;

    case kAudioUnitProperty_ClassInfo:
      *(CFPropertyListRef*) outData = buildClassInfo(unit);
      return *(CFPropertyListRef*) outData ? noErr : (OSStatus) kAudioUnitErr_InvalidPropertyValue;

    case kSonorePropertyUnitPointer:
      *(Unit**) outData = unit;
      return noErr;

    case kRenderContextObserver:
      // The value IS the block, by pointer. A global block, so whether the
      // OS copies it, retains it or releases it, it stays this one.
      if (!unit->contextObserverReady) return kAudioUnitErr_InvalidProperty;
      *(void**) outData = (void*) &unit->contextObserver;
      return noErr;

    case kAudioUnitProperty_CocoaUI: {
      // The editor's factory class, compiled in by sonore_add_au() or
      // registered at runtime by au_view.h; naming it here is what makes a
      // host open our editor.
      // The bundle URL must be REAL (hosts CFRetain and resolve it, and a
      // null crashes them), so it is recovered from this module's own path:
      // .../Foo.component/Contents/MacOS/Foo, three levels above the binary.
      Dl_info dl{};
      if (!dladdr((const void*) &SonoreAUFactory, &dl) || !dl.dli_fname)
        return kAudioUnitErr_InvalidProperty;
      CFURLRef url = CFURLCreateFromFileSystemRepresentation(
          nullptr, (const UInt8*) dl.dli_fname, (CFIndex) std::strlen(dl.dli_fname), false);
      for (int up = 0; url && up < 3; ++up) {
        CFURLRef parent = CFURLCreateCopyDeletingLastPathComponent(nullptr, url);
        CFRelease(url);
        url = parent;
      }
      if (!url) return kAudioUnitErr_InvalidProperty;
      auto* info = (AudioUnitCocoaViewInfo*) outData;
      info->mCocoaAUViewBundleLocation = url; // the host releases it
      info->mCocoaAUViewClass[0] =
          CFStringCreateWithCString(nullptr, compiledViewClass() ? compiledViewClass() : auViewFactoryClassName(),
                                    kCFStringEncodingUTF8);
      return noErr;
    }

    default:
      return kAudioUnitErr_InvalidProperty;
  }
}

/** kAudioUnitGetPropertySelect. The size argument is not decoration: the
 *  contract is Apple's own DoGetProperty -- ask what the property actually
 *  needs, REFUSE a buffer that cannot hold it, and report the real size back on
 *  success. Ours took five arguments where the selector passes six, so
 *  ioDataSize was never read and never written: a host asking for eight bytes
 *  of a sixteen-byte property was handed sixteen and told it had asked
 *  correctly. auval calls that "GetProperty() call accepts & returns bad data
 *  size", and it said it about Latency, Tail Time and Bypass Effect alike --
 *  one defect, three symptoms. */
inline OSStatus getProperty(void* self, AudioUnitPropertyID property, AudioUnitScope scope,
                            AudioUnitElement element, void* outData, UInt32* ioDataSize) {
  if (!ioDataSize) return kAudioUnitErr_InvalidPropertyValue;
  UInt32 needed = 0;
  Boolean writable = false;
  const OSStatus info = getPropertyInfo(self, property, scope, element, &needed, &writable);
  if (info != noErr) return info;
  // A caller may ask for the SIZE ALONE by passing a null buffer; that is not
  // an error, and answering it is how a host learns what to allocate.
  if (!outData) {
    *ioDataSize = needed;
    return noErr;
  }
  if (*ioDataSize < needed) return kAudioUnitErr_InvalidPropertyValue;
  const OSStatus result = getPropertyBody(self, property, scope, element, outData);
  if (result == noErr) *ioDataSize = needed;
  return result;
}

/** [main-thread] Change what is plugged in, all of it at once as far as a
 *  block can tell. */
template <typename Change>
inline void rewire(Unit* unit, const Change& change) {
  unit->wiringGate.enter();
  change(unit->wiring);
  unit->rewired.store(true, std::memory_order_relaxed);
  unit->wiringGate.leave();
}

inline OSStatus setProperty(void* self, AudioUnitPropertyID property, AudioUnitScope scope,
                            AudioUnitElement element, const void* inData, UInt32 size) {
  auto* unit = unitOf(self);

  switch (property) {
    case kAudioUnitProperty_StreamFormat: {
      if (!validScope(scope, element) || !inData || size < sizeof(AudioStreamBasicDescription))
        return kAudioUnitErr_InvalidPropertyValue;
      const auto* format = (const AudioStreamBasicDescription*) inData;
      // Float LPCM only -- accepting anything else would mean silently
      // mis-reading the host's buffers. The WIDTH, though, is whatever the
      // descriptor allows: hardcoding stereo here contradicted the channel
      // list this same wrapper publishes, so a 1..8 plugin advertised eight
      // layouts and then refused seven of them.
      //
      // And only what render() can read: 32-bit samples, one buffer per
      // channel. Any float LPCM passed, so a host asking for Float64 or
      // interleaved stereo was accepted and then had its buffers read as one
      // non-interleaved Float32 channel each -- noise, or half a buffer
      // processed as mono. AUBase's own ValidFormat refuses them likewise.
      if (format->mFormatID != kAudioFormatLinearPCM ||
          !(format->mFormatFlags & kAudioFormatFlagIsFloat) || format->mBitsPerChannel != 32 ||
          (format->mFormatFlags & kAudioFormatFlagIsBigEndian) != 0 ||
          (format->mChannelsPerFrame > 1 &&
           !(format->mFormatFlags & kAudioFormatFlagIsNonInterleaved)))
        return kAudioUnitErr_FormatNotSupported;
      const UInt32 want = format->mChannelsPerFrame;
      const bool auxBus = scope == kAudioUnitScope_Output && element > 0;
      const bool sidechain = scope == kAudioUnitScope_Input && element == 1;
      if (auxBus) {
        if (want != clapwrap::auxBusChannels(element - 1))
          return kAudioUnitErr_FormatNotSupported;
      } else if (sidechain) {
        // A key input, mono or stereo, whatever the main bus is: the DSP is
        // handed a stereo key either way, a mono one in both channels.
        if (want < 1 || want > 2) return kAudioUnitErr_FormatNotSupported;
      } else if (want < clapwrap::minMainChannels() || want > clapwrap::maxMainChannels()) {
        return kAudioUnitErr_FormatNotSupported;
      }
      // A rate of zero is not a request, it is a missing answer -- and an AU
      // that stores one then reports it back describes a format no host can
      // render. Refuse it rather than carry it.
      // An infinite one, or one past ten megahertz, sizes buffers past memory.
      if (!clapwrap::canPrepareFor(format->mSampleRate, 1)) return kAudioUnitErr_FormatNotSupported;
      // While initialised, only the format the bus already has -- which is
      // no change, and AUBase accepts it: it compares before it asks whether
      // the format is writable. This refused it, so a host re-stating the
      // format of a running unit -- harmless against every AUBase plugin --
      // was told the property is not writable.
      if (unit->initialised) {
        UInt32 current = unit->mainOutChans; // what getPropertyBody reports
        if (auxBus) current = clapwrap::auxBusChannels(element - 1);
        else if (sidechain) current = unit->scInChans;
        else if (scope == kAudioUnitScope_Input) current = unit->mainInChans;
        return format->mSampleRate == unit->sampleRate && want == current
                   ? noErr
                   : kAudioUnitErr_PropertyNotWritable;
      }
      unit->sampleRate = format->mSampleRate;
      // The main bus width follows the format; the sidechain (element 1) is a
      // key input and does not decide how wide the plugin runs.
      // Record what the host declared, per bus. Which of them the plugin can
      // actually RUN at is settled at initialize(), where both are known --
      // deciding here would mean judging a pair on half the evidence.
      // A sidechain is a key input and an aux output is a fixed-width tap;
      // neither is the main bus.
      if (auxBus) {
        // nothing to record: an aux width is fixed by the descriptor
      } else if (sidechain) {
        unit->scInChans = want;
      } else if (scope == kAudioUnitScope_Input) {
        unit->mainInChans = want;
      } else {
        unit->mainOutChans = want;
      }
      // A layout is of so many channels, and is not kept for another width.
      if (!auxBus && !sidechain && want != apple::channelsOfLayout(
              reinterpret_cast<const AudioChannelLayout*>(unit->mainLayout.data()), unit->mainLayoutBytes)) {
        unit->mainLayout.clear();
        unit->mainLayoutBytes = 0;
      }
      notifyListeners(unit, kAudioUnitProperty_StreamFormat, scope, element);
      return noErr;
    }

    case kAudioUnitProperty_AudioChannelLayout: {
      if (!hasLayout(scope, element)) return kAudioUnitErr_InvalidScope;
      const auto* layout = (const AudioChannelLayout*) inData;
      const uint32_t channels = apple::channelsOfLayout(layout, size);
      const UInt32 width = scope == kAudioUnitScope_Input ? unit->mainInChans : unit->mainOutChans;
      if (channels == 0 || channels != width) return kAudioUnitErr_InvalidPropertyValue;
      // Speakers it has no name for are refused, and the host goes on to a
      // layout it was offered. Two channels are two channels whatever they are
      // called: headphones are a layout of their own.
      if (channels > 2 && apple::rolesOfLayout(layout, size).size() != channels)
        return kAudioUnitErr_InvalidPropertyValue;
      const bool list = layout->mChannelLayoutTag == kAudioChannelLayoutTag_UseChannelDescriptions;
      const UInt32 bytes = (UInt32) (apple::kLayoutHead + (list ? channels * sizeof(AudioChannelDescription) : 0));
      if (unit->initialised) {
        AudioChannelLayout usual;
        UInt32 has = 0;
        const AudioChannelLayout* now = currentLayout(unit, scope, &usual, &has);
        return has == bytes && std::memcmp(now, layout, bytes) == 0 ? noErr : kAudioUnitErr_PropertyNotWritable;
      }
      unit->mainLayout.assign((size_t) bytes / sizeof(UInt32), 0);
      std::memcpy(unit->mainLayout.data(), layout, bytes);
      if (!list) // of no meaning beside a tag
        reinterpret_cast<AudioChannelLayout*>(unit->mainLayout.data())->mNumberChannelDescriptions = 0;
      unit->mainLayoutBytes = bytes;
      notifyListeners(unit, kAudioUnitProperty_AudioChannelLayout, scope, element);
      return noErr;
    }

    case kAudioUnitProperty_SampleRate:
      if (!inData || size < sizeof(Float64)) return kAudioUnitErr_InvalidPropertyValue;
      if (!clapwrap::canPrepareFor(*(const Float64*) inData, 1))
        return kAudioUnitErr_InvalidPropertyValue;
      // A NEW rate only while uninitialised, as the stream format above and
      // as AUBase answers it: prepare() ran at the old one. Taken while
      // initialised, the unit reported 96 kHz to a host rendering at 96 kHz
      // through a DSP still prepared at 44.1 -- every filter and delay in the
      // wrong place, and the latency and tail stated against the wrong rate.
      if (unit->initialised && *(const Float64*) inData != unit->sampleRate)
        return kAudioUnitErr_PropertyNotWritable;
      unit->sampleRate = *(const Float64*) inData;
      notifyListeners(unit, kAudioUnitProperty_SampleRate, scope, element);
      return noErr;

    case kAudioUnitProperty_MaximumFramesPerSlice:
      if (!inData || size < sizeof(UInt32)) return kAudioUnitErr_InvalidPropertyValue;
      // Only while uninitialised, as AUBase's CanSetMaxFrames says: prepare()
      // and the scratch buffers were sized to the old value, and render()
      // admits a slice up to whatever this holds. Raised while initialised,
      // a DSP prepared for 512 frames was handed 4096. The slice it already
      // has is no change, though, and AUBase accepts it before it asks
      // CanSetMaxFrames; refusing it too failed a host that states the slice
      // again without uninitialising first.
      if (unit->initialised)
        return *(const UInt32*) inData == unit->maxFrames ? noErr : kAudioUnitErr_Initialized;
      // A slice nothing can be prepared for: four thousand million frames of
      // scratch is a bad_alloc out of AudioUnitInitialize, and the host dies.
      if (!clapwrap::canPrepareFor(unit->sampleRate, *(const UInt32*) inData))
        return kAudioUnitErr_InvalidPropertyValue;
      unit->maxFrames = *(const UInt32*) inData;
      // A property a host can SET is a property a host can be WATCHING, and an
      // editor sizing its meters to the block length has no other way to hear
      // about this one. Only PresentPreset ever announced itself, which auval
      // states plainly: "Changing max frames property did not fire off a
      // property changed notification".
      notifyListeners(unit, kAudioUnitProperty_MaximumFramesPerSlice);
      return noErr;

    case kAudioUnitProperty_SetRenderCallback:
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      if (!inData || size < sizeof(AURenderCallbackStruct))
        return kAudioUnitErr_InvalidPropertyValue;
      // An input the unit does not have. It was taken for the main one, which
      // then played whatever was meant for the other.
      if (element >= elementCountFor(kAudioUnitScope_Input)) return kAudioUnitErr_InvalidElement;
      rewire(unit, [&](audetail::Wiring& w) {
        w.inputCallback[element] = *(const AURenderCallbackStruct*) inData;
        w.hasInputCallback[element] = w.inputCallback[element].inputProc != nullptr;
        w.hasInputConnection[element] = false; // one source per input
      });
      return noErr;

    case kAudioUnitProperty_MakeConnection: {
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      if (scope != kAudioUnitScope_Input) return kAudioUnitErr_InvalidScope;
      if (!inData || size < sizeof(AudioUnitConnection))
        return kAudioUnitErr_InvalidPropertyValue;
      const auto* conn = (const AudioUnitConnection*) inData;
      // destInputNumber is the element the host means; the scope element is
      // the same thing, and a host may set either. Trust the struct.
      const UInt32 el = conn->destInputNumber < 2 ? conn->destInputNumber : element;
      if (el >= elementCountFor(kAudioUnitScope_Input)) return kAudioUnitErr_InvalidElement;
      rewire(unit, [&](audetail::Wiring& w) {
        w.inputConnection[el] = *conn;
        // A null source is how a host DISCONNECTS. Treating it as a connection
        // would make the next render pull from nothing.
        w.hasInputConnection[el] = conn->sourceAudioUnit != nullptr;
        if (w.hasInputConnection[el]) w.hasInputCallback[el] = false;
      });
      return noErr;
    }

    case kAudioUnitProperty_PresentPreset: {
      if (!inData || size < sizeof(AUPreset)) return kAudioUnitErr_InvalidPropertyValue;
      // Below zero is the user's own, of which there is only the name. From
      // there up it is one of ours, or there is no such thing: a number past
      // the list was accepted, and the unit said it was on a preset it had
      // not loaded.
      AUPreset chosen = *(const AUPreset*) inData;
      const AUPreset* preset = &chosen;
      if (preset->presetNumber >= 0) {
        if (preset->presetNumber >= kDesc.numPresets || !kDesc.presets)
          return kAudioUnitErr_InvalidPropertyValue;
        // Through the bounded helper, as CLAP and VST3 load one: a release
        // build loads a descriptor that declares more parameters than
        // SONORE_NUM_PARAMS, and copying its preset straight into the
        // parameters wrote past their end. Refused, as a stale preset is.
        float values[SONORE_NUM_PARAMS > 0 ? SONORE_NUM_PARAMS : 1];
        if (!clapwrap::factoryPresetValues(kDesc, (int) preset->presetNumber, values,
                                           SONORE_NUM_PARAMS))
          return kAudioUnitErr_InvalidPropertyValue;
        clapwrap::writeParamsTogether(&unit->shared, [&] {
          for (int i = 0; i < kDesc.numParams; ++i) unit->shared.params[i] = values[i];
        });
        // The editor's preset bar names what the host chose.
        clapwrap::presetsOf(&unit->shared).noteFactoryPresetApplied((int) preset->presetNumber);
        // By the name it has. A host may give the number alone, and the unit
        // then had a preset with no name, which its session was saved without.
        chosen.presetName = newString(kDesc.presets[preset->presetNumber].name);
      } else if (chosen.presetName) {
        CFRetain(chosen.presetName); // before letting go: it may be the same one
      }
      if (unit->currentPreset.presetName) CFRelease(unit->currentPreset.presetName);
      unit->currentPreset = chosen;
      unit->shared.uiEchoValid = false;
      notifyListeners(unit, kAudioUnitProperty_PresentPreset);
      notifyAllParametersChanged(unit);
      // A preset rewrites every parameter at once: one of the likeliest ways
      // for the latency to move.
      notifyHostOfChanges(unit);
      return noErr;
    }

    case kAudioUnitProperty_BypassEffect:
      if (kDesc.isInstrument) return kAudioUnitErr_InvalidProperty;
      if (!inData || size < sizeof(UInt32)) return kAudioUnitErr_InvalidPropertyValue;
      unit->shared.bypass.engaged = *(const UInt32*) inData != 0;
      notifyListeners(unit, kAudioUnitProperty_BypassEffect);
      return noErr;

    case kAudioUnitProperty_OfflineRender:
      // A bounce faster than real time. Logic sets this, and a DSP that
      // raises its quality for an export (ProcessSpec::offline, ctx.offline)
      // never heard it in AU: the property was refused. Recorded only; the
      // DSP reads it per block through ctx.offline, and spec.offline at the
      // next initialize or reset. Not re-prepared here: a host may set it
      // while rendering, and prepare() racing render is what ThreadSanitizer
      // caught the CLAP wrapper doing.
      if (!inData || size < sizeof(UInt32)) return kAudioUnitErr_InvalidPropertyValue;
      unit->shared.offline = *(const UInt32*) inData != 0;
      notifyListeners(unit, kAudioUnitProperty_OfflineRender);
      return noErr;

    case kAudioUnitProperty_HostCallbacks: {
      // An older host hands over the struct without its last member, so what
      // arrives is copied as far as it goes and the rest stays null. One
      // taking its callbacks away may hand over nothing.
      HostCallbackInfo callbacks{};
      if (inData) std::memcpy(&callbacks, inData, size < sizeof(callbacks) ? size : sizeof(callbacks));
      rewire(unit, [&](audetail::Wiring& w) { w.hostCallbacks = callbacks; });
      notifyListeners(unit, kAudioUnitProperty_HostCallbacks);
      return noErr;
    }

    case kAudioUnitProperty_ContextName: {
      // The track the unit is on, by the only thing an AUv2 host says about
      // it. The property was refused, so setTrackInfo() was never called here
      // while CLAP, AUv3 and AAX call it. The words are kept and not the
      // string, which is the host's.
      if (!globalOnly(scope, element)) return kAudioUnitErr_InvalidScope;
      if (inData && size < sizeof(CFStringRef)) return kAudioUnitErr_InvalidPropertyValue;
      TrackInfo info;
      if (inData) info.name = utf8Of(*(const CFStringRef*) inData);
      info.hasName = !info.name.empty();
      unit->shared.trackInfo = info;
      clapwrap::sendTrackInfo(unit->shared.dsp, unit->shared.trackInfo);
      notifyListeners(unit, kAudioUnitProperty_ContextName);
      return noErr;
    }

    case kAudioUnitProperty_AUHostIdentifier: {
      // The host naming itself, which Apple asks every host to do as early
      // in a unit's life as it can, and Logic does. It is the one way an AU
      // learns its real host where the process is not it: Logic on Apple
      // silicon runs Audio Units in AUHostingService. The property was
      // refused, so under AU a DSP with setHostInfo() was never told, and
      // PluginHostType classified that process as unknown. Now the name and
      // the version go to the DSP the way CLAP's clap_host and VST3's
      // IHostApplication do, through the same hostInfo and sendHostInfo().
      //
      // A missing or short buffer is refused before anything is read. The
      // name is copied out here: the CFString is the host's, and Apple says
      // a unit that keeps it must retain it. A null name, one that is not a
      // string, or one too long for the buffer is no name.
      if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
      if (!inData || size < sizeof(AUHostVersionIdentifier))
        return kAudioUnitErr_InvalidPropertyValue;
      AUHostVersionIdentifier identifier;
      std::memcpy(&identifier, inData, sizeof(identifier));
      char name[512];
      name[0] = '\0';
      if (identifier.hostName && CFGetTypeID(identifier.hostName) == CFStringGetTypeID() &&
          !CFStringGetCString(identifier.hostName, name, (CFIndex) sizeof(name),
                              kCFStringEncodingUTF8))
        name[0] = '\0';
      unit->shared.hostInfo = ::sonore::detail::auHostInfo(name, identifier.hostVersion);
      clapwrap::sendHostInfo(unit->shared.dsp, unit->shared.hostInfo);
      return noErr;
    }

    case kAudioUnitProperty_MIDIOutputCallback:
      if (!kDesc.producesMidi) return kAudioUnitErr_InvalidProperty;
      if (!inData || size < sizeof(AUMIDIOutputCallbackStruct))
        return kAudioUnitErr_InvalidPropertyValue;
      rewire(unit, [&](audetail::Wiring& w) {
        w.midiOutCallback = *(const AUMIDIOutputCallbackStruct*) inData;
        w.hasMidiOutCallback = w.midiOutCallback.midiOutputCallback != nullptr;
      });
      return noErr;

    case kAudioUnitProperty_ClassInfo: {
      if (!inData || size < sizeof(CFPropertyListRef)) return kAudioUnitErr_InvalidPropertyValue;
      const OSStatus status = applyClassInfo(unit, *(const CFPropertyListRef*) inData);
      // A restored session may run at another latency; it is not an edit, so
      // whatever the DSP flagged while loading is not reported as one.
      unit->stateDirtyPending.store(false, std::memory_order_relaxed);
      notifyHostOfChanges(unit);
      return status;
    }

    default:
      return kAudioUnitErr_InvalidProperty;
  }
}

inline OSStatus addPropertyListener(void* self, AudioUnitPropertyID property,
                                    AudioUnitPropertyListenerProc proc, void* userData) {
  auto* unit = unitOf(self);
  unit->listeners.push_back({property, proc, userData});
  return noErr;
}

/** Every listener with this property and proc -- and this user data, when
 *  the host gave one -- as AUBase's RemovePropertyListener removes them, in
 *  order. It removed the first match only, and the call without user data
 *  matched only a null one, which no host registers: a host that took its
 *  listener away that way, or had added it twice, was still called after it
 *  had freed what the user data pointed at. */
inline OSStatus removeListeners(Unit* unit, AudioUnitPropertyID property,
                                AudioUnitPropertyListenerProc proc, void* userData,
                                bool userDataGiven) {
  size_t kept = 0;
  for (size_t i = 0; i < unit->listeners.size(); ++i) {
    const Unit::Listener l = unit->listeners[i];
    const bool match = l.property == property && l.proc == proc &&
                       (!userDataGiven || l.userData == userData);
    if (!match) unit->listeners[kept++] = l;
  }
  unit->listeners.resize(kept);
  return noErr;
}

inline OSStatus removePropertyListenerWithUserData(void* self, AudioUnitPropertyID property,
                                                   AudioUnitPropertyListenerProc proc,
                                                   void* userData) {
  return removeListeners(unitOf(self), property, proc, userData, true);
}

/** The pre-10.5 call, which names no user data: AUBase takes that as "any". */
inline OSStatus removePropertyListener(void* self, AudioUnitPropertyID property,
                                       AudioUnitPropertyListenerProc proc) {
  return removeListeners(unitOf(self), property, proc, nullptr, false);
}

/** An edit of the render-notify list, as one change render sees whole or
 *  not at all (see takeRenderNotifies). The host's calls, never render's. */
template <typename Edit>
inline void editRenderNotifies(Unit* unit, Edit&& edit) {
  const uint32_t seq = unit->renderNotifySeq.load(std::memory_order_relaxed);
  unit->renderNotifySeq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  edit();
  unit->renderNotifySeq.store(seq + 2, std::memory_order_release);
}

inline OSStatus addRenderNotify(void* self, AURenderCallback proc, void* userData) {
  auto* unit = unitOf(self);
  if (!proc) return kAudioUnitErr_InvalidParameter;
  const int n = unit->numRenderNotifies.load(std::memory_order_relaxed);
  for (int i = 0; i < n; ++i)
    if (unit->renderNotifies[i].proc.load(std::memory_order_relaxed) == proc &&
        unit->renderNotifies[i].userData.load(std::memory_order_relaxed) == userData)
      return noErr; // already registered; adding twice would notify twice
  if (n >= Unit::kMaxRenderNotifies) return kAudioUnitErr_InvalidParameter;
  editRenderNotifies(unit, [&] {
    unit->renderNotifies[n].proc.store(proc, std::memory_order_relaxed);
    unit->renderNotifies[n].userData.store(userData, std::memory_order_relaxed);
    unit->numRenderNotifies.store(n + 1, std::memory_order_relaxed);
  });
  return noErr;
}

inline OSStatus removeRenderNotify(void* self, AURenderCallback proc, void* userData) {
  auto* unit = unitOf(self);
  const int n = unit->numRenderNotifies.load(std::memory_order_relaxed);
  for (int i = 0; i < n; ++i) {
    if (unit->renderNotifies[i].proc.load(std::memory_order_relaxed) != proc ||
        unit->renderNotifies[i].userData.load(std::memory_order_relaxed) != userData)
      continue;
    editRenderNotifies(unit, [&] {
      for (int j = i; j + 1 < n; ++j) {
        unit->renderNotifies[j].proc.store(
            unit->renderNotifies[j + 1].proc.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        unit->renderNotifies[j].userData.store(
            unit->renderNotifies[j + 1].userData.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
      }
      unit->renderNotifies[n - 1].proc.store(nullptr, std::memory_order_relaxed);
      unit->renderNotifies[n - 1].userData.store(nullptr, std::memory_order_relaxed);
      unit->numRenderNotifies.store(n - 1, std::memory_order_relaxed);
    });
    return noErr;
  }
  return noErr;
}

/** [audio-thread] The host's list as this render calls it, copied once. A
 *  copy taken while the host was editing it is dropped, and this render
 *  notifies nobody -- never waits, and never calls a half-moved entry. A
 *  notification removed after the copy is still called by this render, and
 *  not by the next: AUBase's own list takes edits at the top of a render. */
inline void takeRenderNotifies(Unit* unit) {
  const uint32_t before = unit->renderNotifySeq.load(std::memory_order_acquire);
  int n = unit->numRenderNotifies.load(std::memory_order_relaxed);
  if (n > Unit::kMaxRenderNotifies) n = Unit::kMaxRenderNotifies;
  for (int i = 0; i < n; ++i) {
    unit->renderNotifiesBlock[i].proc = unit->renderNotifies[i].proc.load(std::memory_order_relaxed);
    unit->renderNotifiesBlock[i].userData =
        unit->renderNotifies[i].userData.load(std::memory_order_relaxed);
  }
  std::atomic_thread_fence(std::memory_order_acquire);
  const uint32_t after = unit->renderNotifySeq.load(std::memory_order_relaxed);
  unit->numRenderNotifiesBlock = ((before & 1u) == 0 && before == after) ? n : 0;
}

/** Fire the render notifications for one phase, from this render's copy.
 *  The flags word is the host's own: it tells each callback WHICH phase
 *  this is. */
inline void notifyRender(Unit* unit, AudioUnitRenderActionFlags phase,
                         const AudioTimeStamp* timestamp, UInt32 bus, UInt32 frames,
                         AudioBufferList* io) {
  for (int i = 0; i < unit->numRenderNotifiesBlock; ++i) {
    AudioUnitRenderActionFlags flags = phase;
    const Unit::RenderNotify& n = unit->renderNotifiesBlock[i];
    if (n.proc) n.proc(n.userData, &flags, timestamp, bus, frames, io);
  }
}

// ── Lifecycle and rendering ──────────────────────────────────────────────────

/** The session as this unit knows it, into the shared Instance that
 *  prepareDsp() builds its ProcessSpec from. */
inline void setSharedSpec(Unit* unit) {
  unit->shared.sampleRate = unit->sampleRate;
  unit->shared.maxFrames = (uint32_t) unit->maxFrames;
  unit->shared.mainChannels = (uint32_t) unit->chans;
}

/**
 * [audio-thread] The host's transport, read through the callbacks it gave.
 *
 * Every one of them is optional, and a host offering none is a host with no
 * timeline: the defaults say so. Beats are quarter notes, as in every other
 * format's reading (and JUCE's of these same calls); the bar start is the
 * downbeat of the current measure, in the same units.
 */
inline TransportInfo readHostTransport(const Unit* unit) {
  TransportInfo info;
  const HostCallbackInfo& h = unit->heard.hostCallbacks;
  Float64 beat = 0.0, tempo = 0.0;
  if (h.beatAndTempoProc && h.beatAndTempoProc(h.hostUserData, &beat, &tempo) == noErr) {
    if (tempo > 0.0) {
      info.tempo = tempo;
      info.hasTempo = true;
    }
    info.positionBeats = beat;
    info.hasBeats = true;
  }
  UInt32 toNextBeat = 0, denominator = 0;
  Float32 numerator = 0.0f;
  Float64 downBeat = 0.0;
  if (h.musicalTimeLocationProc &&
      h.musicalTimeLocationProc(h.hostUserData, &toNextBeat, &numerator, &denominator,
                                &downBeat) == noErr) {
    transportdetail::setSignature(info, (double) numerator, (double) denominator);
    info.barStartBeats = downBeat;
    // Which bar that is, which AU does not say: counted from the song's
    // start in bars of the current signature. It was left at 0.
    info.barNumber = transportdetail::barAt(downBeat, info.beatsPerBar());
  }
  Boolean playing = 0, recording = 0, changed = 0, cycling = 0;
  Float64 sample = 0.0, cycleStart = 0.0, cycleEnd = 0.0;
  bool haveState = false;
  if (h.transportStateProc2)
    haveState = h.transportStateProc2(h.hostUserData, &playing, &recording, &changed, &sample,
                                      &cycling, &cycleStart, &cycleEnd) == noErr;
  // The older question, for a host that has the newer one and does not answer.
  if (!haveState) recording = 0;
  if (!haveState && h.transportStateProc)
    haveState = h.transportStateProc(h.hostUserData, &playing, &changed, &sample, &cycling,
                                     &cycleStart, &cycleEnd) == noErr;
  if (haveState) {
    info.isPlaying = playing != 0;
    info.isRecording = recording != 0;
    info.isLooping = cycling != 0;
    // The cycle's ends, in beats, which a DSP never saw.
    if (cycling && cycleEnd > cycleStart) {
      info.loopStartBeats = cycleStart;
      info.loopEndBeats = cycleEnd;
      info.hasLoop = true;
    }
    if (unit->sampleRate > 0.0) {
      info.positionSeconds = sample / unit->sampleRate;
      info.hasSeconds = true;
    }
  }
  transportdetail::keepFinite(info); // a number that is not finite is not sent
  return info;
}

/** What the last block left for an output not yet collected. A song that starts
 *  over has the same times again, and is not that block. */
inline void forgetHeldOutputs(Unit* unit) {
  unit->auxRenderedAt = -1.0;
  unit->mainHeldFrames = 0;
}

inline OSStatus initialize(void* self) {
  auto* unit = unitOf(self);
  const ::sonore::detail::NoBlock quiet(unit->turn);
  if (!quiet) return kAudioUnitErr_CannotDoInCurrentContext;

  // Cleared FIRST. Initialize can fail below, and a unit whose initialisation
  // failed is not an initialised unit -- leaving the flag set from an earlier
  // successful call is what made auval report "Initialised Unit incorrectly
  // set to InputChans:3 OutputChans:1" about a call we had just refused.
  unit->initialised = false;

  // REFUSE a configuration we never advertised. Our AUChannelInfo says the
  // input and output widths are equal (N in, N out, for N in the descriptor's
  // range), so an asymmetric pair has to be declined HERE -- initialize is the
  // only moment both buses are known, and accepting one leaves a host
  // rendering into a bus the DSP will not fill.
  const UInt32 out = unit->mainOutChans;
  if (out < clapwrap::minMainChannels() || out > clapwrap::maxMainChannels())
    return kAudioUnitErr_FormatNotSupported;
  if (!kDesc.isInstrument && unit->mainInChans != out)
    return kAudioUnitErr_FormatNotSupported;
  unit->chans = out;

  // Through prepareDsp, as every other format: it is where held notes are
  // let go, the load meter learns the rate and a licensed build's gate does
  // too. This unit called dsp.prepare() itself and kept only the meter, so
  // a re-initialise at a new rate left the gate timing at the old one. The
  // shared spec fields are written first because prepareDsp reads them.
  setSharedSpec(unit);
  {
    AudioChannelLayout usual;
    UInt32 bytes = 0;
    const AudioChannelLayout* layout = currentLayout(unit, kAudioUnitScope_Output, &usual, &bytes);
    const std::vector<uint8_t> roles = apple::rolesOfLayout(layout, bytes);
    unit->shared.setMainLayout(out, roles.size() == out ? roles.data() : nullptr);
  }
  const bool ready = clapwrap::makeReady(&unit->shared, [unit] {
    clapwrap::prepareDsp(&unit->shared); // the one place allocation is allowed
    unit->shared.reportedLatency = unit->seenLatency = clapwrap::dspLatency(unit->shared.dsp);
    unit->reportedTail = unit->seenTail = clapwrap::dspTail(unit->shared.dsp);
    unit->shared.bypass.prepare(
        unit->sampleRate, unit->maxFrames, clapwrap::dspLatency(unit->shared.dsp), unit->chans,
        clapwrap::HasLatency<SonoreDsp>::value
            ? clapwrap::BypassState::roomFor(clapwrap::dspLatency(unit->shared.dsp), unit->sampleRate)
            : 0);
    // Reserved here so render() never has to allocate for a host that passes a
    // null-buffer AudioBufferList. As wide as the bus just settled, which is as
    // wide as render() ever reads: it takes at most `chans` channels, and the
    // width of an initialised unit cannot change (StreamFormat refuses it until
    // uninitialize). It was all eight a unit could have: 128 KB of scratch at a
    // 4096-frame slice where a stereo unit reads 32.
    unit->outScratch.assign((size_t) unit->chans * unit->maxFrames, 0.0f);
    // The sidechain and aux scratch too, at the largest slice: render() grew
    // them on demand, which is a malloc on the audio thread the first time a
    // host renders. The sidechain's only for a DSP render() pulls one for.
    if constexpr (clapwrap::TakesSidechain<SonoreDsp>::value) // not `&&` with it: C4127
      if (!kDesc.isInstrument)
        for (auto& v : unit->scScratch) v.assign(unit->maxFrames, 0.0f);
    {
      uint32_t flat = 0;
      for (uint32_t b = 0; b < clapwrap::numAuxOutputs(); ++b)
        for (uint32_t c = 0; c < clapwrap::auxBusChannels(b); ++c, ++flat)
          unit->auxScratch[flat].assign(unit->maxFrames, 0.0f);
    }
  });
  if (!ready) return kAudioUnitErr_FailedInitialization;
  forgetHeldOutputs(unit);
  unit->initialised = true;
  return noErr;
}

/** What the host has sent and no render has played: none of it is for a render
 *  after a stop, where a note-on would start by itself and nothing end it.
 *  Under the unit's turn, being the render's to read. */
inline void discardHostMidi(Unit* unit) {
  unit->hostMidi.clear();
  unit->hostSysex.clear();
  clapwrap::discardEvents(&unit->shared);
}

inline OSStatus uninitialize(void* self) {
  const ::sonore::detail::NoBlock quiet(unitOf(self)->turn);
  if (!quiet) return kAudioUnitErr_CannotDoInCurrentContext;
  unitOf(self)->initialised = false;
  // Here and not in initialize(): a program change sent to a unit that is not
  // initialised yet is for its first render.
  discardHostMidi(unitOf(self));
  // A main-thread call every host makes, for a session with no editor open:
  // the output guard's report, if one is still owed.
  clapwrap::reportOutputGuard(&unitOf(self)->shared);
  return noErr;
}

inline OSStatus reset(void* self, AudioUnitScope, AudioUnitElement) {
  auto* unit = unitOf(self);
  const ::sonore::detail::NoBlock quiet(unit->turn);
  if (!quiet) return kAudioUnitErr_CannotDoInCurrentContext;
  discardHostMidi(unit);
  forgetHeldOutputs(unit);
  setSharedSpec(unit);
  // The DSP's reset() if it has one, prepare() if not.
  const bool ready = clapwrap::resetDsp(&unit->shared) && clapwrap::makeReady(&unit->shared, [unit] {
    unit->shared.bypass.prepare(
        unit->sampleRate, unit->maxFrames, clapwrap::dspLatency(unit->shared.dsp), unit->chans,
        clapwrap::HasLatency<SonoreDsp>::value
            ? clapwrap::BypassState::roomFor(clapwrap::dspLatency(unit->shared.dsp), unit->sampleRate)
            : 0);
  });
  if (ready) return noErr;
  unit->initialised = false; // to be initialised again before it renders
  return kAudioUnitErr_FailedInitialization;
}

/** Apply UI edits on the audio thread. The host was already told from the main
 *  thread (see au_view.h), so this only has to reach the DSP. */
inline void drainUiEvents(Unit* unit) {
  UiEventQueue::Event e;
  while (unit->shared.uiEvents.pop(&e)) {
    switch (e.kind) {
      case UiEventQueue::Event::Kind::ParamSet:
        // Written on the main thread already, before it was queued. Written
        // again here it went over whatever the host had set since: a knob
        // turned while stopped, undone in the host, came back at the next
        // block.
        break;
      case UiEventQueue::Event::Kind::NoteOn: {
        const int velocity = (int) e.value;
        unit->shared.midi.addEvent(
            MidiMessage::noteOn(0, e.index, velocity < 1 ? 1 : velocity), 0);
        break;
      }
      case UiEventQueue::Event::Kind::NoteOff:
        unit->shared.midi.addEvent(MidiMessage::noteOff(0, e.index), 0);
        break;
      case UiEventQueue::Event::Kind::Midi:
        unit->shared.midi.addEvent(e.message(), 0);
        break;
      default:
        break; // gestures already went to the host
    }
  }
}

/** [audio-thread] The host's MIDI since the last render, into this block. An
 *  event the block has no room for stays queued for the next one: a block
 *  late, which beats a note-off lost. The buffer is empty here -- render
 *  clears it -- so a SysEx no larger than its arena always fits. */
inline void drainHostMidi(Unit* unit, UInt32 frames) {
  MidiBuffer& midi = unit->shared.midi;
  while (const Unit::PendingMidi* e = unit->hostMidi.peek()) {
    if (midi.isFull()) break;
    midi.addEvent(e->message, e->offset);
    if (e->tuning != 0.0f) {
      unit->shared.expression.noteStarted(e->message.getNoteNumber(), e->message.getChannel() - 1);
      NoteExpressionBuffer::Entry tuned;
      tuned.key = (int16_t) e->message.getNoteNumber();
      tuned.channel = (int16_t) (e->message.getChannel() - 1);
      tuned.expression = kExprTuning;
      tuned.value = e->tuning;
      const int last = frames > 0 ? (int) frames - 1 : 0;
      tuned.samplePosition = e->offset < 0 ? 0 : e->offset > last ? last : e->offset;
      unit->shared.expression.addEvent(tuned);
    }
    unit->hostMidi.pop();
  }
  while (const Unit::PendingSysex* s = unit->hostSysex.peek()) {
    if (!midi.addSysex(s->bytes, s->length, 0)) break;
    unit->hostSysex.pop();
  }
}

/** [any thread] One short message from the host, for the next render. */
inline void queueHostMidi(Unit* unit, const MidiMessage& message, UInt32 offset,
                          float tuning = 0.0f) {
  unit->hostMidi.push([&](Unit::PendingMidi& slot) {
    slot.message = message;
    slot.tuning = tuning;
    slot.offset = (int) offset; // clamped into the block by render
  });
}

/** Fill `list` with element `el`'s input, from whichever source the host
 *  wired: a render callback, a graph connection, or nothing at all (in which
 *  case the buffer is left as the caller prepared it, which for the sidechain
 *  is silence). ONE function, because "where does the input come from" had two
 *  answers and only one of them was ever asked. */
inline OSStatus pullInput(Unit* unit, UInt32 el, const AudioTimeStamp* timestamp, UInt32 frames,
                          AudioBufferList* list) {
  AudioUnitRenderActionFlags flags = 0;
  const audetail::Wiring& w = unit->heard;
  if (w.hasInputConnection[el]) {
    const AudioUnitConnection& c = w.inputConnection[el];
    return AudioUnitRender(c.sourceAudioUnit, &flags, timestamp, c.sourceOutputNumber, frames,
                           list);
  }
  if (w.hasInputCallback[el])
    return w.inputCallback[el].inputProc(w.inputCallback[el].inputProcRefCon, &flags, timestamp, el,
                                         frames, list);
  // Nothing wired. The buffer a host hands an effect is an OUTPUT buffer, so
  // leaving it alone would feed the DSP whatever was last in that memory --
  // denormals and NaN included. An unconnected input is silence.
  for (UInt32 c = 0; c < list->mNumberBuffers; ++c)
    if (list->mBuffers[c].mData) std::memset(list->mBuffers[c].mData, 0, sizeof(float) * frames);
  return noErr;
}

/** Pull element `el` into `dst`, one buffer to a channel.
 *
 *  Through a list of our own. A source may answer by pointing the list at
 *  buffers of ITS own instead of filling ours, and passing the host's output
 *  list down did two wrong things then: the DSP ran on what was in that buffer
 *  before, and the host's list came back pointing somewhere else. */
inline OSStatus pullInto(Unit* unit, UInt32 el, const AudioTimeStamp* timestamp, UInt32 frames,
                         float* const* dst, UInt32 channels) {
  // AudioBufferList declares mBuffers[1] and expects callers to allocate the
  // real length behind it: the classic CoreAudio variable-size struct.
  struct {
    AudioBufferList list;
    AudioBuffer more[clapwrap::kMaxAudioChannels];
  } storage{};
  AudioBufferList* const list = &storage.list;
  AudioBuffer* const buffers = list->mBuffers;
  const UInt32 bytes = frames * (UInt32) sizeof(float);
  list->mNumberBuffers = channels;
  for (UInt32 c = 0; c < channels; ++c) buffers[c] = {1, bytes, dst[c]};
  const OSStatus result = pullInput(unit, el, timestamp, frames, list);
  if (result != noErr) return result;
  for (UInt32 c = 0; c < channels; ++c) {
    if (buffers[c].mData == dst[c]) continue;
    if (buffers[c].mData) std::memmove(dst[c], buffers[c].mData, bytes);
    else std::memset(dst[c], 0, bytes);
  }
  return noErr;
}

/** [audio-thread] A block: every output of it, the main one into `io` and the
 *  others into storage of ours. */
inline OSStatus renderMain(Unit* unit, const AudioTimeStamp* timestamp, UInt32 frames,
                           AudioBufferList* io) {
  const auto blockStart = std::chrono::steady_clock::now(); // the load meter's clock
  const uint32_t nAux = clapwrap::numAuxOutputs();
  uint32_t nch = unit->chans;
  if (io->mNumberBuffers < nch) nch = io->mNumberBuffers;
  if (nch > clapwrap::kMaxAudioChannels) nch = clapwrap::kMaxAudioChannels;
  float* chans[clapwrap::kMaxAudioChannels];
  // NULL mData means "use your own buffer and hand it back", not "no buffer".
  // Only channel 0 was ever checked, so a host doing this got a refusal on the
  // first channel and a null dereference on any other.
  const size_t wanted = (size_t) nch * frames;
  for (uint32_t c = 0; c < nch; ++c) {
    if (!io->mBuffers[c].mData) {
      // Allocating here would be a malloc on the audio thread; if initialize()
      // did not reserve enough, decline rather than allocate.
      if (unit->outScratch.size() < wanted) return kAudioUnitErr_TooManyFramesToProcess;
      io->mBuffers[c].mData = unit->outScratch.data() + (size_t) c * frames;
    }
    io->mBuffers[c].mDataByteSize = frames * (UInt32) sizeof(float);
    chans[c] = (float*) io->mBuffers[c].mData;
  }

  if (kDesc.isInstrument) {
    for (uint32_t c = 0; c < nch; ++c) std::memset(chans[c], 0, sizeof(float) * frames);
  } else {
    // An AU PULLS its input. Getting this wrong is the classic way an effect
    // ends up processing silence while looking perfectly healthy.
    const OSStatus r = pullInto(unit, 0, timestamp, frames, chans, nch);
    if (r != noErr) return r;
  }

  // The sidechain, when the DSP wants one: pull element 1 into our scratch.
  // No callback wired means the key input simply stays silent.
  float* scChans[2] = {nullptr, nullptr};
  const bool keyed = unit->heard.hasInputCallback[1] || unit->heard.hasInputConnection[1];
  // The trait by `if constexpr`, the rest by `if`: MSVC 2022 calls `Trait && x`
  // a constant condition (C4127) for a DSP with no sidechain.
  if constexpr (clapwrap::TakesSidechain<SonoreDsp>::value) {
    if (!kDesc.isInstrument) {
      // Sized at initialize(); a slice past it is refused there, so this holds.
      if (unit->scScratch[0].size() < frames || unit->scScratch[1].size() < frames)
        return kAudioUnitErr_TooManyFramesToProcess;
      scChans[0] = unit->scScratch[0].data();
      scChans[1] = unit->scScratch[1].data();
      std::memset(scChans[0], 0, sizeof(float) * frames);
      std::memset(scChans[1], 0, sizeof(float) * frames);
      if (keyed) {
        // At the width the host declared for it: one buffer for a mono key.
        const UInt32 scWidth = unit->scInChans == 1 ? 1 : 2;
        if (pullInto(unit, 1, timestamp, frames, scChans, scWidth) != noErr) {
          // Whatever it had begun to write is not a key.
          for (float* c : scChans) std::memset(c, 0, sizeof(float) * frames);
        } else if (scWidth == 1) {
          std::memcpy(scChans[1], scChans[0], sizeof(float) * frames);
        }
      }
    }
  }

  unit->shared.expression.clear();
  drainHostMidi(unit, frames);
  drainUiEvents(unit);

  // AU has no restart either: the host re-reads kAudioUnitProperty_Latency
  // and re-compensates while the unit runs, so the dry path follows too.
  if (clapwrap::HasLatency<SonoreDsp>::value)
    unit->shared.bypass.follow(clapwrap::dspLatency(unit->shared.dsp));
  clapwrap::bypassCapture(unit->shared.bypass, chans, nch, frames);
  unit->shared.spectrumIn.push(chans, nch, frames);
  AudioBlock<float> block(chans, nch, (size_t) frames);
  AudioBlock<float> scBlock(scChans, scChans[0] ? 2 : 0, scChans[0] ? (size_t) frames : 0);

  // Aux buses render into our own storage; the host collects them element by
  // element afterwards.
  AudioBlock<float> auxBlocks[clapwrap::kMaxAuxOutputs] = {};
  float* auxPtrs[clapwrap::kMaxAuxOutputs][clapwrap::kMaxAudioChannels] = {};
  {
    uint32_t flat = 0;
    for (uint32_t b = 0; b < nAux; ++b) {
      const uint32_t width = clapwrap::auxBusChannels(b);
      for (uint32_t c = 0; c < width; ++c, ++flat) {
        auto& buf = unit->auxScratch[flat];
        if (buf.size() < frames) return kAudioUnitErr_TooManyFramesToProcess; // sized at initialize()
        auxPtrs[b][c] = buf.data();
      }
      auxBlocks[b] = AudioBlock<float>(auxPtrs[b], width, (size_t) frames);
    }
  }

  unit->shared.midiOut.clear();
  uint8_t roles[clapwrap::kMaxAudioChannels];
  const uint32_t numRoles = unit->shared.mainRoles(roles, clapwrap::kMaxAudioChannels);
  // The offsets came with the MIDI, before this call said how long the block
  // is: one at or past its end was never reached, and the note hung.
  unit->shared.midi.clampPositions((int) frames);
  followRamps(unit, frames);
  // The block's parameters, once: what the MPE decode reads the bend range
  // from and what the DSP is handed.
  clapwrap::snapshotParams(&unit->shared);
  clapwrap::decodeMpe(&unit->shared, unit->shared.midi, unit->shared.paramsBlock);
  ProcessContext ctx{block,
                     auxBlocks,
                     nAux,
                     scBlock,
                     unit->shared.midi,
                     unit->shared.midiOut,
                     numRoles ? roles : nullptr,
                     &unit->shared.expression,
                     nullptr, // AU has no port activation: every aux is in use
                     keyed,
                     unit->shared.offline};
  trackNotes(unit->shared.notes, ctx.midi);
  if (clapwrap::WantsTransport<SonoreDsp>::value)
    clapwrap::sendTransport(unit->shared.dsp, readHostTransport(unit));
  clapwrap::runDspCtx(unit->shared.dsp, ctx, unit->shared.paramsBlock, clapwrap::demoClockOf(unit->shared));
  clapwrap::publishReadouts(&unit->shared); // AU hosts read a meter when they draw it

  // AU delivers emitted MIDI through a host callback taking a CoreMIDI packet
  // list. MIDIPacketList declares one packet and expects the caller to
  // allocate the rest -- the same variable-length convention as
  // AudioBufferList, and the same trap.
  if (kDesc.producesMidi && unit->heard.hasMidiOutCallback && !unit->shared.midiOut.isEmpty()) {
    auto* list = (MIDIPacketList*) unit->midiOutStorage; // 4-aligned, as the list needs
    MIDIPacket* packet = MIDIPacketListInit(list);
    const auto add = [&](int position, const uint8_t* bytes, size_t length) {
      if (!packet) return; // full: deliver what fits rather than overrun
      packet = MIDIPacketListAdd(list, sizeof(unit->midiOutStorage), packet,
                                 (MIDITimeStamp) (position < 0 ? 0 : position), (ByteCount) length, bytes);
    };
    forEachInOrder(unit->shared.midiOut, [&](const MidiBuffer::Entry& e) {
      const uint8_t bytes[3] = {(uint8_t) e.message.getRawStatus(),
                                (uint8_t) e.message.getRawData1(),
                                (uint8_t) e.message.getRawData2()};
      // At its real length: a program change or channel pressure is two
      // bytes and a clock one. Three each gave a receiver using running
      // status extra events to read.
      const int length = shortMessageLength(bytes[0]);
      if (length > 0) add(e.samplePosition, bytes, (size_t) length);
    }, [&](const MidiBuffer::SysexEntry& e) {
      add(e.samplePosition, unit->shared.midiOut.sysexData(e), e.length);
    });
    const AUMIDIOutputCallbackStruct& to = unit->heard.midiOutCallback;
    to.midiOutputCallback(to.userData, timestamp, 0, list);
  }
  unit->auxRenderedAt = timestamp ? timestamp->mSampleTime : -1.0;
  // Recorded, not announced: render may not call a listener.
  bool news = clapwrap::dspConsumeStateDirty(unit->shared.dsp);
  if (news) unit->stateDirtyPending.store(true, std::memory_order_release);
  const uint32_t latency = clapwrap::dspLatency(unit->shared.dsp);
  const uint32_t tail = clapwrap::dspTail(unit->shared.dsp);
  news = news || latency != unit->seenLatency || tail != unit->seenTail;
  unit->seenLatency = latency;
  unit->seenTail = tail;
  if (news) unit->news.post();
  clapwrap::bypassApply(unit->shared.bypass, chans, nch, frames);
  unit->shared.midi.clear();
  // NaN or infinity on any bus leaves as silence (output_guard.h): the main
  // bus in the host's buffers, the aux buses in the scratch their elements
  // are copied out of. Told from the main thread by notifyHostOfChanges.
  clapwrap::guardOutputs(&unit->shared, chans, nch, auxBlocks, nAux, frames);
  unit->shared.spectrumOut.push(chans, nch, frames);

  {
    // Vectorised: one pass each for peak and energy. Measured 1.7x native
    // and 1.4x in WebAssembly over the hand-rolled loop, and the meters run
    // on every block whether or not an editor is open.
    unit->shared.meter.push(measureBlock(chans[0], (size_t) frames));
    // The scope and the load meter the editor shows, as CLAP and VST3 feed
    // them. Fed only the level meter, an AU editor's scope never moved and
    // its CPU read 0.
    unit->shared.scope.push(chans, 1, (uint32_t) frames);
    unit->shared.load.record(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - blockStart).count(),
        (uint32_t) frames);
  }
  return noErr;
}

/** Is there room for that many samples in what the host brought? One without a
 *  buffer is lent ours. Apple's own base class refuses the block, and it is the
 *  last chance to: past here a short buffer is somebody else's memory. */
inline bool roomFor(const AudioBufferList* io, UInt32 frames) {
  for (UInt32 c = 0; c < io->mNumberBuffers; ++c)
    if (io->mBuffers[c].mData && io->mBuffers[c].mDataByteSize / sizeof(float) < frames) return false;
  return true;
}

/** One output, copied out of storage of ours, or lent: a null buffer means "use
 *  your own". */
inline void handOver(AudioBufferList* io, const float* const* from, uint32_t channels,
                     UInt32 frames) {
  for (UInt32 c = 0; c < io->mNumberBuffers && c < channels; ++c) {
    if (!io->mBuffers[c].mData) io->mBuffers[c].mData = (void*) from[c];
    else std::memcpy(io->mBuffers[c].mData, from[c], sizeof(float) * frames);
    io->mBuffers[c].mDataByteSize = frames * (UInt32) sizeof(float);
  }
}

/** An output beside the main one. The block is rendered once for all of them,
 *  when the first is asked for, and nothing says that is the main one: a host
 *  whose mixer has this on an earlier strip asks here first. It got silence
 *  for it, block after block. */
inline OSStatus renderAux(Unit* unit, const AudioTimeStamp* timestamp, uint32_t bus, UInt32 frames,
                          AudioBufferList* io) {
  if (timestamp && unit->auxRenderedAt != timestamp->mSampleTime) {
    struct {
      AudioBufferList list;
      AudioBuffer more[clapwrap::kMaxAudioChannels];
    } own{};
    own.list.mNumberBuffers = unit->chans;
    const OSStatus r = renderMain(unit, timestamp, frames, &own.list);
    if (r != noErr) return r;
    unit->mainHeldAt = timestamp->mSampleTime;
    unit->mainHeldFrames = frames;
  }
  uint32_t first = 0;
  for (uint32_t i = 0; i < bus; ++i) first += clapwrap::auxBusChannels(i);
  const float* from[clapwrap::kMaxAudioChannels] = {};
  const uint32_t width = clapwrap::auxBusChannels(bus);
  for (uint32_t c = 0; c < width; ++c) {
    auto& storage = unit->auxScratch[first + c];
    if (!timestamp) std::memset(storage.data(), 0, sizeof(float) * frames); // which block, then?
    from[c] = storage.data();
  }
  handOver(io, from, width, frames);
  return noErr;
}

/** [audio-thread] One output of a block, with nobody remaking what it works
 *  on: see render(). */
inline OSStatus renderBus(Unit* unit, AudioUnitRenderActionFlags* flags,
                          const AudioTimeStamp* timestamp, UInt32 outputBus, UInt32 frames,
                          AudioBufferList* io) {
  // Rendering an uninitialised unit is a host bug, and answering it with audio
  // would hide one: prepare() has not run, so the DSP's buffers are whatever
  // the constructor left. Initialize() is also where the channel pair is
  // settled, so before it there is no agreed width to render at.
  if (!unit->initialised) return kAudioUnitErr_Uninitialized;
  if (outputBus > clapwrap::numAuxOutputs() || !io || io->mNumberBuffers < 1)
    return kAudioUnitErr_InvalidParameter;
  if (frames > unit->maxFrames) return kAudioUnitErr_TooManyFramesToProcess;
  if (!roomFor(io, frames)) return kAudio_ParamError; // as AUBase answers it
  // No block at all. The MIDI for the next one went into it and was lost.
  if (frames == 0) return noErr;

  if (unit->rewired.load(std::memory_order_relaxed) && unit->wiringGate.tryEnter()) {
    unit->heard = unit->wiring;
    unit->rewired.store(false, std::memory_order_relaxed);
    unit->wiringGate.leave();
  }

  // Before anything is pulled or computed: a host watching this bus is
  // entitled to see the block on its way in as well as on its way out. One
  // copy of the host's list for both, taken here.
  takeRenderNotifies(unit);
  notifyRender(unit, kAudioUnitRenderAction_PreRender, timestamp, outputBus, frames, io);
  OSStatus result = noErr;
  if (outputBus > 0) {
    result = renderAux(unit, timestamp, outputBus - 1, frames, io);
  } else if (timestamp && unit->mainHeldFrames == frames &&
             unit->mainHeldAt == timestamp->mSampleTime) {
    const float* from[clapwrap::kMaxAudioChannels] = {};
    for (uint32_t c = 0; c < unit->chans; ++c)
      from[c] = unit->outScratch.data() + (size_t) c * frames;
    handOver(io, from, unit->chans, frames);
    unit->mainHeldFrames = 0; // collected
  } else {
    unit->mainHeldFrames = 0;
    result = renderMain(unit, timestamp, frames, io);
  }
  // Whoever was told that the block began is told how it ended. A host that
  // locks something in the one and lets go of it in the other was left holding
  // it when the input could not be had.
  if (result != noErr) {
    notifyRender(unit, kAudioUnitRenderAction_PostRender | kAudioUnitRenderAction_PostRenderError,
                 timestamp, outputBus, frames, io);
    return result;
  }
  if (flags) *flags &= ~kAudioUnitRenderAction_OutputIsSilence;
  notifyRender(unit, kAudioUnitRenderAction_PostRender, timestamp, outputBus, frames, io);
  return noErr;
}

inline OSStatus render(void* self, AudioUnitRenderActionFlags* flags,
                       const AudioTimeStamp* timestamp, UInt32 outputBus, UInt32 frames,
                       AudioBufferList* io) {
  auto* unit = unitOf(self);
  if (!unit->turn.begin()) {
    // It is being reset, and there is nothing to work with. That is a block of
    // silence, for a host that brought somewhere to put it.
    if (!io) return kAudioUnitErr_InvalidParameter;
    if (!roomFor(io, frames)) return kAudio_ParamError;
    for (UInt32 c = 0; c < io->mNumberBuffers; ++c) {
      if (!io->mBuffers[c].mData) return kAudioUnitErr_CannotDoInCurrentContext;
      std::memset(io->mBuffers[c].mData, 0, sizeof(float) * frames);
      io->mBuffers[c].mDataByteSize = frames * (UInt32) sizeof(float);
    }
    if (flags) *flags |= kAudioUnitRenderAction_OutputIsSilence;
    return noErr;
  }
  const OSStatus result = renderBus(unit, flags, timestamp, outputBus, frames, io);
  unit->turn.end();
  return result;
}

/** Notes, for instruments. AU delivers raw MIDI bytes, on the render thread
 *  or any other (see Unit::hostMidi), so they are queued for render. */
inline OSStatus midiEvent(void* self, UInt32 status, UInt32 data1, UInt32 data2, UInt32 offset) {
  auto* unit = unitOf(self);
  // NOT masked to the high nibble first: 0xF8 & 0xF0 is 0xF0, so masking
  // turned every realtime byte into something the old test rejected.
  if (!deliverableToDsp((int) status)) return noErr;
  queueHostMidi(unit, MidiMessage((int) status, (int) data1, (int) data2), offset);
  return noErr;
}

/**
 * SysEx, which AU delivers through its OWN entry point.
 *
 * Not the MIDI callback above: MusicDeviceSysEx is a separate selector taking
 * a pointer and a length, because a SysEx does not fit in the three UInt32s
 * midiEvent carries. That is why this was the last format in the SDK with no
 * SysEx path -- the bytes were never arriving anywhere the MIDI code looked.
 *
 * Apple does not promise a complete message per call. A host may hand over
 * whatever it received, so the bytes go through the same SysexAssembler the
 * three MIDI backends use, and a DSP still only ever sees a finished message.
 *
 * Compiled on macOS; still unrun against a device, because auval sends no
 * SysEx and a CI runner has no MIDI hardware. What makes it worth having is
 * that the risky part -- deciding what a byte MEANS -- is the assembler, which
 * is shared with three backends and has 20 checks against it. What is new
 * here is only where the bytes come from.
 */
inline OSStatus sysExEvent(void* self, const UInt8* inData, UInt32 inLength) {
  auto* unit = unitOf(self);
  if (!inData || inLength == 0) return noErr;
  unit->sysex.pushBlock(inData, (size_t) inLength,
                        [unit](const uint8_t* bytes, size_t n) {
                          // Frame 0 at render: MusicDeviceSysEx carries no
                          // frame position, and inventing one would be worse
                          // than the honest answer that it arrived this block.
                          if (n < 2 || n > (size_t) MidiBuffer::kSysexCapacity) return;
                          unit->hostSysex.push([&](Unit::PendingSysex& slot) {
                            std::memcpy(slot.bytes, bytes, n);
                            slot.length = (uint16_t) n;
                          });
                        });
  return noErr;
}

/** A note by its pitch, which need not be a key's: the nearest key, and for a
 *  DSP that takes per-note expression the rest as its tuning. The group is the
 *  MIDI channel.
 *
 *  Which note to stop is said with the id, so it has to be one: not zero, and
 *  not the same for a key on two channels. The key is its low seven bits. */
inline OSStatus startNote(void* self, MusicDeviceInstrumentID, MusicDeviceGroupID group,
                          NoteInstanceID* outNote, UInt32 offset,
                          const MusicDeviceNoteParams* params) {
  auto* unit = unitOf(self);
  if (!params) return kAudioUnitErr_InvalidParameter;
  // A key no keyboard has is refused: MIDI keeps seven bits of it, so 200
  // played key 72, and NaN whatever the cast made of it. A velocity past 127
  // is 127; masked, 300 played at 44.
  if (!(params->mPitch >= 0.0f && params->mPitch < 127.5f)) return kAudioUnitErr_InvalidParameter;
  const int channel = (int) (group & 15);
  const int note = (int) (params->mPitch + 0.5f);
  int velocity = params->mVelocity >= 127.0f ? 127 : (int) params->mVelocity;
  if (velocity < 1) velocity = 1;
  queueHostMidi(unit, MidiMessage::noteOn(channel, note, velocity), offset,
                kDesc.supportsMpe ? params->mPitch - (float) note : 0.0f);
  if (outNote) *outNote = (NoteInstanceID) ((channel + 1) << 8 | note);
  return noErr;
}

/** Stops the note startNote() gave that id. A plain key number is taken too, on
 *  the group's channel. */
inline OSStatus stopNote(void* self, MusicDeviceGroupID group, NoteInstanceID id, UInt32 offset) {
  auto* unit = unitOf(self);
  if ((id & 0x80) != 0 || id > 0x107F) return kAudioUnitErr_InvalidParameter; // none it gave out
  const int channel = id > 127 ? (int) (id >> 8) - 1 : (int) (group & 15);
  queueHostMidi(unit, MidiMessage::noteOff(channel, (int) (id & 127)), offset);
  return noErr;
}

// ── The component plug-in interface ──────────────────────────────────────────

inline OSStatus componentOpen(void* self, AudioUnit hostInstance) {
  // The instance storage BEGINS AT the mInstanceStorage field: Apple's own
  // dispatch does `(AUBase*)&ACPI->mInstanceStorage`. Reading the field's
  // VALUE instead (an earlier version did) dereferences uninitialised memory
  // on the first call a host ever makes.
  auto* unit = unitOf(self);
  if (!clapwrap::unlessThrown(false, [unit] { return new (unit) Unit(), true; }))
    return kAudioUnitErr_FailedInitialization;
  // Which Close has to know, should it be called for one that did not open.
  ((AudioComponentPlugInInstance*) self)->mPad[0] = unit;
  // The render-context observer, for a DSP that wants its workgroup. The
  // os_workgroup calls are found here, off the render thread: dlsym takes a
  // lock, and the observer's first call is on the render thread.
  if (::sonore::detail::HasWorkgroupHook<SonoreDsp>::value) {
    (void) AudioWorkgroup::isSupported();
    unit->contextObserverReady =
        ::sonore::detail::makeGlobalBlock(unit->contextObserver, &renderContextChanged, unit);
  }
  // The host-side handle, kept for everything that must speak to the host in
  // its own terms: AUParameterSet and property-listener notifications. Our
  // internal pointer is NOT that handle, and passing it out would hand the
  // host a pointer it never issued.
  unit->hostInstance = hostInstance;
  // A preset loaded from the editor is told to the host through the unit's
  // own listeners, not through the clap host the shared instance has none of.
  unit->shared.formatContext = unit;
  unit->shared.onOwnStateLoad = [](void* context) { announceOwnStateLoad(static_cast<Unit*>(context)); };
  unit->shared.onPresetSelected = [](void* context) { announcePresetSelected(static_cast<Unit*>(context)); };
  // Asked of the framework rather than guessed from the CMake plist: the two
  // could drift, and only one of them is what the host actually loaded.
  if (hostInstance)
    AudioComponentGetDescription(AudioComponentInstanceGetComponent(hostInstance),
                                 &unit->componentDesc);
  unit->chans = clapwrap::defaultMainChannels();
  unit->mainInChans = unit->chans;
  unit->mainOutChans = unit->chans;
  for (int i = 0; i < SONORE_NUM_PARAMS && i < kDesc.numParams; ++i)
    unit->shared.params[i] = kDesc.params[i].defaultValue;
  unit->currentPreset.presetNumber = -1;
  unit->currentPreset.presetName =
      CFStringCreateWithCString(nullptr, "Default", kCFStringEncodingUTF8);
  unit->news.open([unit] { notifyHostOfChanges(unit); });
  return noErr;
}

inline OSStatus componentClose(void* self) {
  auto* unit = unitOf(self);
  if (!((AudioComponentPlugInInstance*) self)->mPad[0]) { // its DSP's constructor threw: there is no Unit
    ::sonore::detail::freeAlignedBlock(self);
    return noErr;
  }
  unit->news.close();
  if (unit->currentPreset.presetName) CFRelease(unit->currentPreset.presetName);
  unit->~Unit();
  // The block is OURS: the factory allocated it, so Close is the only place it
  // can be given back. Destroying the Unit and leaving the allocation behind
  // leaked an entire instance -- DSP state included, which for a reverb is a
  // third of a megabyte -- every time a host scanned or closed the plugin.
  ::sonore::detail::freeAlignedBlock(self);
  return noErr;
}

/** AU dispatch: the host asks for one selector at a time and calls what it gets
 *  back. An unknown selector must return null rather than something plausible:
 *  a wrong function pointer here is a crash inside the host. */
inline AudioComponentMethod componentLookup(SInt16 selector) {
  switch (selector) {
    case kAudioUnitInitializeSelect: return (AudioComponentMethod) initialize;
    case kAudioUnitUninitializeSelect: return (AudioComponentMethod) uninitialize;
    case kAudioUnitGetPropertyInfoSelect: return (AudioComponentMethod) getPropertyInfo;
    case kAudioUnitGetPropertySelect: return (AudioComponentMethod) getProperty;
    case kAudioUnitSetPropertySelect: return (AudioComponentMethod) setProperty;
    case kAudioUnitAddPropertyListenerSelect: return (AudioComponentMethod) addPropertyListener;
    case kAudioUnitRemovePropertyListenerSelect:
      return (AudioComponentMethod) removePropertyListener;
    case kAudioUnitRemovePropertyListenerWithUserDataSelect:
      return (AudioComponentMethod) removePropertyListenerWithUserData;
    case kAudioUnitAddRenderNotifySelect: return (AudioComponentMethod) addRenderNotify;
    case kAudioUnitRemoveRenderNotifySelect: return (AudioComponentMethod) removeRenderNotify;
    case kAudioUnitGetParameterSelect: return (AudioComponentMethod) getParameter;
    case kAudioUnitSetParameterSelect: return (AudioComponentMethod) setParameter;
    case kAudioUnitScheduleParametersSelect: return (AudioComponentMethod) scheduleParameters;
    case kAudioUnitRenderSelect: return (AudioComponentMethod) render;
    case kAudioUnitResetSelect: return (AudioComponentMethod) reset;
    // Only a plugin that actually READS MIDI answers these. Publishing them
    // unconditionally made every effect look like a music effect that had
    // filed itself under the wrong type: "AU implements MusicDeviceMIDIEvent
    // but is of type 'aufx' (it should be 'aumf')". An unimplemented selector
    // is answered by the framework, which is the honest reply for a saturator.
    case kMusicDeviceMIDIEventSelect:
      return clapwrap::wantsMidiIn() ? (AudioComponentMethod) midiEvent : nullptr;
    case kMusicDeviceSysExSelect:
      return clapwrap::wantsMidiIn() ? (AudioComponentMethod) sysExEvent : nullptr;
    case kMusicDeviceStartNoteSelect:
      return kDesc.isInstrument ? (AudioComponentMethod) startNote : nullptr;
    case kMusicDeviceStopNoteSelect:
      return kDesc.isInstrument ? (AudioComponentMethod) stopNote : nullptr;
    default: return nullptr;
  }
}

} // namespace au
} // namespace sonore

// For cmake/au_view_factory.mm, which is compiled without these headers.
extern "C" __attribute__((visibility("hidden"))) void sonoreAuCompiledViewIs(const char* name) {
  sonore::au::compiledViewClass() = name;
}
extern "C" __attribute__((visibility("hidden"))) void* sonoreAuMakeView(void* audioUnit, double width,
                                                                        double height) {
  if (const sonore::au::ViewMaker maker = sonore::au::viewMaker()) return maker(audioUnit, width, height);
  return nullptr;
}

/** The factory the bundle's Info.plist names. One per product. */
extern "C" __attribute__((visibility("default"))) AudioComponentPlugInInterface*
SonoreAUFactory(const AudioComponentDescription*) {
  // QUALIFIED. This struct is ours -- declared in sonore::au because Apple
  // stopped shipping AudioComponentPlugInInstance in the public headers -- and
  // this function is at global scope, where the bare name finds nothing.
  //
  // So on a current macOS SDK this line did not compile, and on an older one
  // it silently picked up APPLE's layout while componentOpen addressed the
  // instance using ours. Neither is what was meant. Found by the first
  // successful parse of this file, which is also the first time any compiler
  // had read it.
  using Block = sonore::au::AudioComponentPlugInInstance;
  // The Unit begins at the storage, not at the block, and it is the Unit whose
  // alignment counts.
  constexpr size_t kStorage = offsetof(Block, mInstanceStorage);
  constexpr size_t kBytes = kStorage + sizeof(sonore::au::Unit);
  auto* instance =
      (Block*) sonore::detail::allocateAlignedBlock(kBytes, alignof(sonore::au::Unit), kStorage);
  if (!instance) return nullptr;
  std::memset((void*) instance, 0, kBytes);
  instance->PlugInInterface.Open = sonore::au::componentOpen;
  instance->PlugInInterface.Close = sonore::au::componentClose;
  instance->PlugInInterface.Lookup = sonore::au::componentLookup;
  instance->PlugInInterface.reserved = nullptr;
  return &instance->PlugInInterface;
}
