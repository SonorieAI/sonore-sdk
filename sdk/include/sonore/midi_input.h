// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: live MIDI input for the standalone build.
//
// A standalone instrument that cannot be played by a keyboard is a demo, not
// an application. This is the smallest honest implementation of "the notes a
// device sends reach the DSP": one platform backend each, everything loaded at
// runtime so a machine without MIDI still builds and runs.
//
// The device thread and the audio thread never share anything but a
// lock-free ring, because the audio callback must not wait for a driver.

#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "audio.h"
#include "core_midi_packets.h"
#include "path_io.h"
#include "sysex.h"

#if defined(_WIN32) && !defined(SONORE_APPLE_SYNTAX_CHECK)
// windows.h defines min/max as MACROS, which breaks std::min/std::max in any
// translation unit that includes this header after <algorithm>.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// WIN32_LEAN_AND_MEAN excludes mmsystem.h, which is where HMIDIIN lives.
#include <mmsystem.h>
#elif defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)
#include <CoreMIDI/CoreMIDI.h>
#include <dlfcn.h>
#elif defined(__ANDROID__) && !defined(SONORE_APPLE_SYNTAX_CHECK)
#include <dlfcn.h>
#include <sys/types.h>
#include <algorithm>
#include <chrono>
#include <mutex>
#include "android_jni.h"
#elif defined(__linux__) && !defined(SONORE_APPLE_SYNTAX_CHECK)
#include <dlfcn.h>
#include "alsa_sequencer.h"
#include <errno.h> // and program_invocation_short_name, the name a patchbay shows
#include <poll.h>  // the reader thread waits in poll(), not a blocking read
#include <time.h>
#include <type_traits>
#include <utility>
#endif

namespace sonore {
namespace midiin {

/** Single-producer/single-consumer ring of 3-byte messages. The device thread
 *  writes, the audio thread drains; neither ever blocks the other. */
class MessageQueue {
public:
  static constexpr int kCapacity = 512; ///< Ring slots; one stays empty, so 511 messages wait at most.

  /** The clock arrivals are stamped by, in seconds: steady, and the same on
   *  every thread. */
  static double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  /** [driver-thread] One short message, as the device sent it. Dropped
   *  without a word when the ring is full: the device thread never waits. */
  void push(uint8_t status, uint8_t d1, uint8_t d2) { push(status, d1, d2, now()); }
  /** [driver-thread] The same, that came at `arrived`, in now()'s seconds. */
  void push(uint8_t status, uint8_t d1, uint8_t d2, double arrived) {
    const uint32_t w = write_.load(std::memory_order_relaxed);
    const uint32_t next = (w + 1) % kCapacity;
    if (next == read_.load(std::memory_order_acquire)) return; // full: drop, never block
    slots_[w] = {status, d1, d2, arrived};
    write_.store(next, std::memory_order_release);
  }

  /**
   * A complete SysEx message, from whichever backend assembled it.
   *
   * Its own ring, because the messages are variable length and the three-byte
   * slots above cannot hold one. Same discipline: the producer is a driver
   * callback or a reader thread, the consumer is the audio thread, and a full
   * ring drops rather than blocks.
   *
   * Copied on the way in. Every backend hands over a pointer it owns -- a
   * winmm MIDIHDR that is about to be recycled, a CoreMIDI packet that lives
   * only for the callback -- and keeping any of them would be reading freed
   * memory a block later.
   */
  bool pushSysex(const uint8_t* data, size_t bytes) {
    if (!data || bytes < 2 || bytes > kSysexBytes) return false;
    const uint32_t w = sysexWrite_.load(std::memory_order_relaxed);
    const uint32_t next = (w + 1) % kSysexSlots;
    if (next == sysexRead_.load(std::memory_order_acquire)) {
      droppedSysex_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    SysexSlot& slot = sysex_[w];
    for (size_t i = 0; i < bytes; ++i) slot.bytes[i] = data[i];
    slot.length = (uint16_t) bytes;
    slot.arrived = now();
    sysexWrite_.store(next, std::memory_order_release);
    return true;
  }

  /** How many SysEx messages were dropped for want of room. A plugin that
   *  quietly stops answering MIDI-CI should be able to say why. */
  uint32_t droppedSysex() const { return droppedSysex_.load(std::memory_order_relaxed); }

  /** Drain what fits into a block's MIDI buffer. Events land at offset 0: a
   *  USB keyboard's jitter is already larger than one block, so pretending
   *  to know the sample offset would be false precision.
   *
   *  What does NOT fit stays in the ring for the next block. It used to be
   *  taken out regardless and dropped by the full buffer -- note-offs
   *  included, which is a stuck note -- when waiting one block costs a few
   *  milliseconds of a latency the comment above already calls jitter. */
  void drain(MidiBuffer& out) {
    drainUntil(out, 0, 0.0, 0.0);
  }

  /** [reader] Throw away everything that is waiting, while no block is coming
   *  to drain it. True when there was anything. */
  bool clear() {
    const uint32_t w = write_.load(std::memory_order_acquire);
    const uint32_t sw = sysexWrite_.load(std::memory_order_acquire);
    const bool any = read_.load(std::memory_order_relaxed) != w || sysexRead_.load(std::memory_order_relaxed) != sw;
    read_.store(w, std::memory_order_release);
    sysexRead_.store(sw, std::memory_order_release);
    return any;
  }

  /**
   * The same for a block of `numFrames` at `sampleRate` begun at
   * `nowSeconds`, and what a SEQUENCER sends lands where it came.
   *
   * Offset 0 is right for a keyboard and wrong for a clock. Its tempo is the
   * time between two of its bytes, and with every byte at the start of a block
   * that is a whole number of blocks: 120 BPM read as 107.7 at 512 frames and
   * 44.1 kHz, 174 as 215, and anything at all as 53.8 at 2048.
   *
   * So while clock, transport or song position bytes come -- one in the last
   * two seconds -- everything keeps its distance from what came before it, and
   * sounds one device buffer after it arrived, instead of anywhere up to one.
   * Notes too: a sequencer's note goes with its clock. A keyboard that sends
   * none of these is at offset 0 as before.
   *
   * A device asks for its buffer in several blocks back to back, so the time a
   * block is called says little of the time it stands for. That is counted in
   * frames instead, from the earliest call of the last quarter to half second.
   */
  void drain(MidiBuffer& out, int numFrames, double sampleRate, double nowSeconds) {
    if (numFrames <= 0 || !(sampleRate > 0.0)) return drain(out);
    // To the END of the block: slices of 256 and 224 frames then meet.
    rendered_ += (double) numFrames / sampleRate;
    const double offset = nowSeconds - rendered_;
    if (nowSeconds >= earliestUntil_ || !(offset - earliest_ < 0.25)) {
      // A quarter second's stop is another start: nothing before it counts.
      const bool goesOn = offset - earliest_ < 0.25 && nowSeconds < earliestUntil_ + 0.25;
      earlier_ = goesOn ? earliest_ : offset;
      earliest_ = offset;
      earliestUntil_ = nowSeconds + 0.25;
    } else if (offset < earliest_) {
      earliest_ = offset;
    }
    const double ends = rendered_ + (earliest_ < earlier_ ? earliest_ : earlier_);
    if (drainUntil(out, numFrames, sampleRate, ends)) sequencerAt_ = nowSeconds;
    sequenced_ = nowSeconds - sequencerAt_ < 2.0;
  }

private:
  /** Where in a block that stands for the time up to `ends` what came at
   *  `arrived` belongs; numFrames or more for one that belongs to the next. */
  static int frameOf(double arrived, double ends, int numFrames, double sampleRate) {
    const double at = std::floor((double) numFrames + (arrived - ends) * sampleRate + 0.5);
    if (!(at > 0.0)) return 0;
    return at >= (double) numFrames ? numFrames : (int) at;
  }

  /** drain(), and whether anything of a sequencer's came. With no frames,
   *  everything there is, at offset 0. */
  bool drainUntil(MidiBuffer& out, int numFrames, double sampleRate, double ends) {
    bool sequencer = false;
    uint32_t r = read_.load(std::memory_order_relaxed);
    const uint32_t w = write_.load(std::memory_order_acquire);
    while (r != w) {
      const Slot& s = slots_[r];
      if (deliverableToDsp(s.status)) {
        if (out.isFull()) break;
        const bool sequencers = s.status == 0xF8 || (s.status >= 0xFA && s.status <= 0xFC) || s.status == 0xF2;
        int at = 0;
        if (numFrames > 0 && (sequenced_ || sequencer || sequencers)) {
          at = frameOf(s.arrived, ends, numFrames, sampleRate);
          if (at >= numFrames) break; // the next block's, and so is all that came after it
        }
        sequencer = sequencer || sequencers;
        out.addEvent(MidiMessage(s.status, s.d1, s.d2), at);
      }
      r = (r + 1) % kCapacity;
    }
    read_.store(r, std::memory_order_release);

    // The same rule for SysEx: a message the block cannot take waits for the
    // next one. The slot was released whether addSysex took it or not, so
    // two 1500-byte messages in one block lost the second -- uncounted, since
    // droppedSysex() only sees a full RING.
    uint32_t sr = sysexRead_.load(std::memory_order_relaxed);
    const uint32_t sw = sysexWrite_.load(std::memory_order_acquire);
    while (sr != sw) {
      const SysexSlot& slot = sysex_[sr];
      const int at = numFrames > 0 && (sequenced_ || sequencer) ? frameOf(slot.arrived, ends, numFrames, sampleRate) : 0;
      if (at > 0 && at >= numFrames) break;
      if (!out.addSysex(slot.bytes, slot.length, at)) break;
      sr = (sr + 1) % kSysexSlots;
    }
    sysexRead_.store(sr, std::memory_order_release);
    return sequencer;
  }

  /** One short message as the driver gave it, unfiltered: drain() is where
   *  a status a DSP does not take is skipped. */
  struct Slot {
    uint8_t status = 0, ///< The status byte.
        d1 = 0,         ///< The first data byte, or 0.
        d2 = 0;         ///< The second, or 0.
    double arrived = 0.0; ///< When, in now()'s seconds.
  };
  // Four in flight is generous for what actually arrives: MIDI-CI is a
  // negotiation of a few messages, not a stream. FIVE slots for four: a ring
  // keeps one empty to tell full from empty, and four held three. Each slot
  // holds what one empty block can carry, so a message that waits always
  // fits in the next block.
  static constexpr int kSysexSlots = 5;
  static constexpr int kSysexBytes = MidiBuffer::kSysexCapacity;
  /** One complete SysEx, copied in, F0 to F7. Sized to a whole block's SysEx
   *  arena, so a message that waits always fits the next block. */
  struct SysexSlot {
    uint8_t bytes[kSysexBytes] = {0}; ///< The message, F0 to F7.
    uint16_t length = 0;              ///< Its length in bytes.
    double arrived = 0.0;             ///< When it was whole, in now()'s seconds.
  };
  Slot slots_[kCapacity];
  std::atomic<uint32_t> write_{0};
  std::atomic<uint32_t> read_{0};
  SysexSlot sysex_[kSysexSlots];
  std::atomic<uint32_t> sysexWrite_{0};
  std::atomic<uint32_t> sysexRead_{0};
  std::atomic<uint32_t> droppedSysex_{0};
  // The audio thread's own, for where in a block what arrived belongs.
  double rendered_ = 0.0;                  // seconds of audio asked for so far
  double earliest_ = 0.0, earlier_ = 0.0;  // the least of (call - rendered_), in this quarter second and the last
  double earliestUntil_ = 0.0;             // when this quarter second ends
  double sequencerAt_ = -1.0e9;            // when a sequencer was last heard
  bool sequenced_ = false;                 // and whether that was just now
};

/**
 * Bytes in, messages out, for ONE source.
 *
 * The byte-stream backends -- ALSA rawmidi, and CoreMIDI, whose packets are
 * byte runs that may split a SysEx -- each had a parser of their own, and
 * each got different things wrong:
 *
 *   * Linux treated every 0xF1..0xF7 status as a three-byte message that set
 *     running status. MTC quarter frames, song select and tune request never
 *     came out, and the bytes after a SysEx came out as [F7 xx yy] events.
 *   * macOS shared one SysEx assembler between every source, so a note from
 *     one keyboard in the middle of another's SysEx was lost with the SysEx;
 *     it dropped a clock byte inside a SysEx packet and anything after the
 *     F7 in the same packet; and it read a data byte past the packet's end.
 *
 * One parser, then, with the rules written once: realtime bytes pass
 * through wherever they fall, SysEx is collected until its F7 or until a
 * status byte ends it (which then starts its own message), system common
 * messages are sized by shortMessageLength and cancel running status, and
 * channel messages keep it. Platform-free, so it is tested on any machine.
 */
class StreamParser {
public:
  /** `onShort(status, d1, d2)` for each complete short message,
   *  `onSysex(bytes, length)` for each complete SysEx. */
  template <typename OnShort, typename OnSysex>
  void feed(uint8_t byte, OnShort&& onShort, OnSysex&& onSysex) {
    if (byte >= 0xF8) { // realtime: anywhere, even inside a SysEx
      onShort(byte, 0, 0);
      return;
    }
    if (isSysexStart(byte) || sysex_.inProgress()) {
      if (sysex_.push(byte)) onSysex(sysex_.data(), sysex_.size());
      if (byte >= 0x80) have_ = 0; // a SysEx cancels running status
      if (byte < 0x80 || isSysexStart(byte) || byte == 0xF7) return;
      // Any other status byte ended the SysEx unfinished, and is still the
      // start of a message of its own.
    }
    if (byte >= 0x80) {
      const int length = shortMessageLength(byte);
      have_ = 0;
      if (length == 0) return; // 0xF4, 0xF5, a stray 0xF7: not messages
      if (length == 1) {       // tune request
        onShort(byte, 0, 0);
        return;
      }
      message_[0] = byte;
      have_ = 1;
      wanted_ = length;
      return;
    }
    if (have_ == 0) return; // a data byte with no status in front of it
    message_[have_++] = byte;
    if (have_ == wanted_) {
      onShort(message_[0], message_[1], wanted_ == 3 ? message_[2] : 0);
      // Running status is for channel messages; a system common message
      // leaves none behind.
      have_ = message_[0] < 0xF0 ? 1 : 0;
    }
  }

  /** Into a queue, as every backend wants. */
  void feed(uint8_t byte, MessageQueue& queue) {
    feed(
        byte, [&queue](uint8_t s, uint8_t d1, uint8_t d2) { queue.push(s, d1, d2); },
        [&queue](const uint8_t* bytes, size_t n) { queue.pushSysex(bytes, n); });
  }

  /** Forget a message part way through, SysEx included, and running
   *  status: for a source that was disconnected and reconnected. */
  void reset() {
    sysex_.reset();
    have_ = 0;
    wanted_ = 0;
  }

private:
  SysexAssembler sysex_;
  uint8_t message_[3] = {0, 0, 0};
  int have_ = 0, wanted_ = 0;
};

// ── Windows: winmm ───────────────────────────────────────────────────────────
#if defined(_WIN32) && !defined(SONORE_APPLE_SYNTAX_CHECK)

/**
 * One open MIDI input, feeding a MessageQueue: winmm here, ALSA rawmidi on
 * Linux, CoreMIDI on macOS, the same five calls on each.
 *
 * open() and close() belong to the main thread; the bytes arrive on the
 * driver's thread (a winmm callback, a CoreMIDI read proc, a reader thread of
 * this class's own on Linux), which pushes into the queue, and the audio
 * thread drains the queue. The queue is the caller's: it must outlive the
 * device's open life, and only one Device may feed it, since it has one
 * producer side. open() closes whatever was open first; the destructor
 * closes too. It owns OS handles: do not copy one.
 *
 * On failure open() returns false and error() says why in a sentence fit for
 * a user; an open() that succeeds leaves it empty. No device at all is the
 * common case and an ordinary answer.
 */
class Device {
public:
  /** Every MIDI input the machine has, in UTF-8 and in the order
   *  --midi-input numbers them. Empty is a normal answer, not a failure: most
   *  machines have none. */
  static std::vector<std::string> listDevices() {
    std::vector<std::string> names;
    HMODULE lib = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return names;
    auto numDevs = (UINT(WINAPI*)()) (void*) GetProcAddress(lib, "midiInGetNumDevs");
    // The wide call: the A one answers in the ANSI code page, not UTF-8, so
    // an accented name came out as bytes no UTF-8 reader takes and one
    // outside the code page as question marks.
    auto getCaps = (MMRESULT(WINAPI*)(UINT_PTR, MIDIINCAPSW*, UINT))
        (void*) GetProcAddress(lib, "midiInGetDevCapsW");
    if (numDevs && getCaps) {
      const UINT count = numDevs();
      for (UINT i = 0; i < count; ++i) {
        MIDIINCAPSW caps{};
        if (getCaps(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
          names.push_back(::sonore::pathio::narrow(caps.szPname, MAXPNAMELEN));
        else names.push_back("MIDI input " + std::to_string(i));
      }
    }
    FreeLibrary(lib);
    return names;
  }

  /** The name of the input open() chose, for a picker or a status line;
   *  empty before the first open(). */
  const std::string& deviceName() const { return deviceName_; }

  /** [main-thread] Close whatever was open, then open input `index`, as
   *  listDevices() numbers them, and start delivering into `queue`. -1, or
   *  an index that is not there, takes the first input on Windows, every
   *  source at once on macOS and every keyboard at once on Linux.
   *  False, with error() saying why, when there is no device or it refused. */
  bool open(MessageQueue* queue, int index = -1) {
    // Idempotent, because a second open() used to OVERWRITE the handle and
    // leave the first one still delivering -- the same note arriving twice,
    // then three times, with no sign of where the copies came from. Closing
    // first costs nothing when nothing is open.
    close();
    // And forget why the LAST open failed: error() is empty while healthy,
    // and a device that opened after a refusal -- plugged in since, say --
    // went on reporting the refusal. midiout's Device did the same.
    error_.clear();
    lost_.store(false, std::memory_order_relaxed);
    queue_ = queue;
    lib_ = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib_) {
      error_ = "winmm.dll is not available";
      return false;
    }
    auto getNumDevs = (UINT(WINAPI*)()) (void*) GetProcAddress(lib_, "midiInGetNumDevs");
    midiInOpen_ = (MMRESULT(WINAPI*)(HMIDIIN*, UINT, DWORD_PTR, DWORD_PTR, DWORD))
        (void*) GetProcAddress(lib_, "midiInOpen");
    midiInStart_ = (MMRESULT(WINAPI*)(HMIDIIN)) (void*) GetProcAddress(lib_, "midiInStart");
    midiInPrepareHeader_ = (MMRESULT(WINAPI*)(HMIDIIN, MIDIHDR*, UINT))
        (void*) GetProcAddress(lib_, "midiInPrepareHeader");
    midiInUnprepareHeader_ = (MMRESULT(WINAPI*)(HMIDIIN, MIDIHDR*, UINT))
        (void*) GetProcAddress(lib_, "midiInUnprepareHeader");
    midiInAddBuffer_ = (MMRESULT(WINAPI*)(HMIDIIN, MIDIHDR*, UINT))
        (void*) GetProcAddress(lib_, "midiInAddBuffer");
    midiInReset_ = (MMRESULT(WINAPI*)(HMIDIIN)) (void*) GetProcAddress(lib_, "midiInReset");
    midiInStop_ = (MMRESULT(WINAPI*)(HMIDIIN)) (void*) GetProcAddress(lib_, "midiInStop");
    midiInClose_ = (MMRESULT(WINAPI*)(HMIDIIN)) (void*) GetProcAddress(lib_, "midiInClose");
    if (!getNumDevs || !midiInOpen_ || !midiInStart_) {
      error_ = "winmm is missing its MIDI entry points";
      return false;
    }
    if (getNumDevs() == 0) {
      error_ = "no MIDI input device is connected";
      return false;
    }
    // The device the caller asked for, or the first one.
    //
    // This used to be hard-coded to 0, with a comment saying the standalone
    // had no UI to ask the question with. It has had one since the audio
    // device picker was built, so the reason expired and the code did not --
    // which is a thing to look for wherever a decision is written down
    // alongside its justification.
    const UINT count = getNumDevs();
    UINT chosen = (index >= 0 && (UINT) index < count) ? (UINT) index : 0;
    deviceName_ = nameOf(chosen);
    if (midiInOpen_(&handle_, chosen, (DWORD_PTR) &callback, (DWORD_PTR) this,
                    CALLBACK_FUNCTION) !=
        MMSYSERR_NOERROR) {
      error_ = "the MIDI input device refused to open";
      return false;
    }
    // SysEx buffers, lent to the driver. Without these winmm delivers short
    // messages and silently discards every SysEx -- there is no error and no
    // callback, which is why this was missing for as long as it was.
    //
    // Best effort: a MIDI keyboard that never sends SysEx works exactly the
    // same without them, so a driver that refuses the buffers must not cost
    // the user their notes.
    if (midiInPrepareHeader_ && midiInAddBuffer_) {
      for (int i = 0; i < kSysexBuffers; ++i) {
        std::memset(&headers_[i], 0, sizeof(MIDIHDR));
        headers_[i].lpData = (LPSTR) sysexBuffers_[i];
        headers_[i].dwBufferLength = (DWORD) sizeof(sysexBuffers_[i]);
        if (midiInPrepareHeader_(handle_, &headers_[i], sizeof(MIDIHDR)) == MMSYSERR_NOERROR)
          midiInAddBuffer_(handle_, &headers_[i], sizeof(MIDIHDR));
      }
    }

    midiInStart_(handle_);
    return true;
  }

  /** [main-thread] True once since the input that is open went away under it
   *  and has to be opened again, even if one of the same name is there now. */
  bool takeDeviceLost() { return lost_.exchange(false, std::memory_order_acq_rel); }

  /** [driver-thread] Hand a returned buffer straight back to winmm. Without
   *  this a driver gets one SysEx buffer's worth and then goes quiet, which
   *  looks exactly like a controller that stopped sending. */
  void requeue(MIDIHDR* header) {
    if (!handle_ || !midiInAddBuffer_ || closing_) return;
    midiInAddBuffer_(handle_, header, sizeof(MIDIHDR));
  }

  // RAII: a Device dropped without an explicit close() must still stop the
  // driver and return its buffers, or it leaks the open device and the pinned
  // SysEx headers.
  /** close(). */
  ~Device() { close(); }

  /** [main-thread] Stop the device and give its buffers back; nothing
   *  reaches the queue afterwards. Harmless when nothing is open. */
  void close() {
    closing_ = true;
    if (handle_) {
      if (midiInStop_) midiInStop_(handle_);
      // RESET before unpreparing: it returns every buffer still lent out, and
      // midiInUnprepareHeader refuses a header the driver still holds. Getting
      // this order wrong leaks the buffers and leaves the device open.
      if (midiInReset_) midiInReset_(handle_);
      if (midiInUnprepareHeader_)
        for (int i = 0; i < kSysexBuffers; ++i)
          midiInUnprepareHeader_(handle_, &headers_[i], sizeof(MIDIHDR));
      if (midiInClose_) midiInClose_(handle_);
      handle_ = nullptr;
    }
    closing_ = false;
    if (lib_) {
      FreeLibrary(lib_);
      lib_ = nullptr;
    }
  }

  /** Why the last open() failed, in a sentence fit for a user; empty after
   *  one that succeeded. */
  const std::string& error() const { return error_; }

private:
  friend struct DeviceTest; // midi_stack_test drives the callback with a fake winmm

  static void CALLBACK callback(HMIDIIN, UINT msg, DWORD_PTR instance, DWORD_PTR p1, DWORD_PTR) {
    auto* self = (Device*) instance;
    if (msg == MIM_LONGDATA || msg == MIM_LONGERROR) {
      // A SysEx buffer coming back. winmm fills the MIDIHDR we lent it and
      // returns it here; dwBytesRecorded says how much of it is real, and a
      // message longer than one buffer arrives as several of these.
      //
      // MIM_LONGERROR is the same buffer holding a SysEx the driver saw cut
      // short -- a status byte before its F7. Neither that nor what the
      // assembler holds of it is a message. But the buffer is ours again
      // all the same, and only lending it back keeps SysEx arriving: winmm
      // throws SysEx away, unannounced, while it holds no buffer. This
      // answered MIM_LONGDATA alone, so two cut-short messages took both
      // buffers and the input was deaf to SysEx -- MIDI-CI included --
      // until it was reopened.
      //
      // Zero bytes means the buffer is being returned at CLOSE, not filled.
      // Requeuing it there is how a close hangs for ever.
      if (self && self->queue_) {
        auto* header = (MIDIHDR*) p1;
        if (header && header->dwBytesRecorded > 0) {
          if (msg == MIM_LONGDATA)
            self->assembler_.pushBlock((const uint8_t*) header->lpData,
                                       (size_t) header->dwBytesRecorded,
                                       [self](const uint8_t* bytes, size_t n) {
                                         self->queue_->pushSysex(bytes, n);
                                       });
          else
            self->assembler_.reset();
          self->requeue(header);
        }
      }
      return;
    }
    // Closed, and not by close(): the driver has let go of a device that went.
    if (msg == MIM_CLOSE && self && !self->closing_) self->lost_.store(true, std::memory_order_release);
    if (msg != MIM_DATA) return;
    if (self && self->queue_)
      self->queue_->push((uint8_t) (p1 & 0xff), (uint8_t) ((p1 >> 8) & 0x7f),
                         (uint8_t) ((p1 >> 16) & 0x7f));
  }

  HMODULE lib_ = nullptr;
  HMIDIIN handle_ = nullptr;
  MessageQueue* queue_ = nullptr;
  std::string error_;
  MMRESULT(WINAPI* midiInOpen_)(HMIDIIN*, UINT, DWORD_PTR, DWORD_PTR, DWORD) = nullptr;
  MMRESULT(WINAPI* midiInStart_)(HMIDIIN) = nullptr;
  MMRESULT(WINAPI* midiInPrepareHeader_)(HMIDIIN, MIDIHDR*, UINT) = nullptr;
  MMRESULT(WINAPI* midiInUnprepareHeader_)(HMIDIIN, MIDIHDR*, UINT) = nullptr;
  MMRESULT(WINAPI* midiInAddBuffer_)(HMIDIIN, MIDIHDR*, UINT) = nullptr;
  MMRESULT(WINAPI* midiInReset_)(HMIDIIN) = nullptr;
  /** Two, so the driver always holds one while the other is being emptied. */
  static constexpr int kSysexBuffers = 2;
  MIDIHDR headers_[kSysexBuffers]{};
  uint8_t sysexBuffers_[kSysexBuffers][1024]{};
  SysexAssembler assembler_;
  std::atomic<bool> closing_{false}; // read on the driver's thread
  std::atomic<bool> lost_{false};
  std::string deviceName_;

  /** One device's name, for the log and the picker. */
  std::string nameOf(UINT index) const {
    if (!lib_) return std::string();
    auto getCaps = (MMRESULT(WINAPI*)(UINT_PTR, MIDIINCAPSW*, UINT))
        (void*) GetProcAddress(lib_, "midiInGetDevCapsW");
    MIDIINCAPSW caps{};
    if (getCaps && getCaps(index, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
      return ::sonore::pathio::narrow(caps.szPname, MAXPNAMELEN);
    return "MIDI input " + std::to_string(index);
  }
  MMRESULT(WINAPI* midiInStop_)(HMIDIIN) = nullptr;
  MMRESULT(WINAPI* midiInClose_)(HMIDIIN) = nullptr;
};

// ── Linux: ALSA sequencer, dlopened ─────────────────────────────────────────
#elif defined(__ANDROID__) && !defined(SONORE_APPLE_SYNTAX_CHECK)

namespace amididetail {

/**
 * AMidi, the NDK's way to read a MIDI device Java opened. Android 10 (API 29)
 * and later, in libamidi.so, opened by name: this SDK's Android floor is 9,
 * where an app still loads and simply has no MIDI.
 */
struct Api {
  bool ok = false;
  int32_t (*deviceFromJava)(JNIEnv*, jobject, void**) = nullptr;
  int32_t (*deviceRelease)(const void*) = nullptr;
  ssize_t (*numOutputPorts)(const void*) = nullptr;
  int32_t (*outputPortOpen)(const void*, int32_t, void**) = nullptr;
  ssize_t (*receive)(const void*, int32_t*, uint8_t*, size_t, size_t*, int64_t*) = nullptr;
  void (*outputPortClose)(const void*) = nullptr;
};

inline const Api& api() {
  static Api a = [] {
    Api r;
    void* lib = dlopen("libamidi.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return r;
    bool all = true;
    auto bind = [&](const char* name, void* slot) {
      void* sym = dlsym(lib, name);
      if (!sym) all = false;
      std::memcpy(slot, &sym, sizeof(sym));
    };
    bind("AMidiDevice_fromJava", &r.deviceFromJava);
    bind("AMidiDevice_release", &r.deviceRelease);
    bind("AMidiDevice_getNumOutputPorts", &r.numOutputPorts);
    bind("AMidiOutputPort_open", &r.outputPortOpen);
    bind("AMidiOutputPort_receive", &r.receive);
    bind("AMidiOutputPort_close", &r.outputPortClose);
    r.ok = all;
    return r;
  }();
  return a;
}

/** One output port of one device, and where its byte stream had got to:
 *  a packet may end mid-message, and running status carries across. */
struct Port {
  int id = 0;
  void* device = nullptr;
  void* port = nullptr;
  std::string name;
  uint8_t status = 0;
  uint8_t data[2] = {0, 0};
  int have = 0;
  int need = 0;
  std::vector<uint8_t> sysex;
  bool inSysex = false;
};

/**
 * Every MIDI device Java opened (SonoreBridge.startMidi), read by one thread
 * into whichever queue is listening. Process-wide: there is one MidiManager,
 * and devices come and go whether or not an input is open.
 */
class Hub {
public:
  static Hub& instance() {
    static Hub hub;
    return hub;
  }

  /** [main-thread] Once: the natives bound and MidiManager asked to open
   *  every device that sends MIDI, now and when one is plugged in. */
  bool start(std::string* why) {
    if (started_) return true;
    if (!api().ok) {
      if (why) *why = "MIDI needs Android 10 or later";
      return false;
    }
    JNIEnv* e = android::env();
    jclass bridge = android::bridgeClass();
    ANativeActivity* activity = android::currentActivity();
    if (!e || !bridge || !activity) {
      if (why) *why = "MIDI needs the app's activity (an APK built by sonore_add_standalone)";
      return false;
    }
    static const JNINativeMethod natives[] = {
        {"midiDeviceOpened", "(Ljava/lang/Object;Ljava/lang/String;I)V", (void*) &Hub::nativeOpened},
        {"midiDeviceRemoved", "(I)V", (void*) &Hub::nativeRemoved},
    };
    if (!android::registerNatives(natives, 2)) {
      if (why) *why = "the app's SonoreBridge class has no MIDI methods";
      return false;
    }
    jmethodID startMidi = e->GetStaticMethodID(bridge, "startMidi", "(Landroid/app/Activity;)V");
    if (android::failed(e) || !startMidi) {
      if (why) *why = "SonoreBridge.startMidi is missing";
      return false;
    }
    running_.store(true);
    reader_ = std::thread([this] { readLoop(); });
    reader_.detach(); // the process's: devices outlive any one input
    e->CallStaticVoidMethod(bridge, startMidi, activity->clazz);
    android::failed(e);
    started_ = true;
    return true;
  }

  /** Where everything goes from here on. Under the reader's lock, so that when
   *  this returns the reader has let go of the queue there was. */
  void setQueue(MessageQueue* queue) {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_ = queue;
  }

  /** Nowhere, if it still goes to `queue`: another input may have been opened
   *  since. The queue may be freed once this returns. */
  void leaveQueue(const MessageQueue* queue) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_ == queue) queue_ = nullptr;
  }

  std::vector<std::string> names() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    for (const Port& p : ports_)
      if (std::find(out.begin(), out.end(), p.name) == out.end()) out.push_back(p.name);
    return out;
  }

private:
  Hub() = default;

  static void nativeOpened(JNIEnv* e, jclass, jobject device, jstring name, jint id) {
    instance().opened(e, device, android::utf8(e, name), (int) id);
  }
  static void nativeRemoved(JNIEnv*, jclass, jint id) { instance().removed((int) id); }

  void opened(JNIEnv* e, jobject javaDevice, const std::string& name, int id) {
    const Api& a = api();
    void* device = nullptr;
    if (!a.ok || a.deviceFromJava(e, javaDevice, &device) != 0 || !device) return;
    const ssize_t count = a.numOutputPorts(device);
    std::lock_guard<std::mutex> lock(mutex_);
    for (ssize_t i = 0; i < count; ++i) {
      void* port = nullptr;
      if (a.outputPortOpen(device, (int32_t) i, &port) != 0 || !port) continue;
      Port p;
      p.id = id;
      p.device = device;
      p.port = port;
      p.name = name;
      ports_.push_back(std::move(p));
    }
    devices_.push_back({id, device});
  }

  void removed(int id) {
    const Api& a = api();
    std::lock_guard<std::mutex> lock(mutex_);
    bool played = false;
    for (auto it = ports_.begin(); it != ports_.end();) {
      if (it->id == id) {
        played = true;
        a.outputPortClose(it->port);
        it = ports_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = devices_.begin(); it != devices_.end();) {
      if (it->first == id) {
        a.deviceRelease(it->second);
        it = devices_.erase(it);
      } else {
        ++it;
      }
    }
    // What it was holding will never be let go of by a keyboard that is gone:
    // the pedal, which would keep the notes sounding, and then the notes.
    for (int channel = 0; played && queue_ && channel < 16; ++channel) {
      queue_->push((uint8_t) (0xB0 | channel), 64, 0);
      queue_->push((uint8_t) (0xB0 | channel), 123, 0);
    }
  }

  /** Bytes into whole messages: running status, real-time bytes anywhere,
   *  SysEx between F0 and F7. */
  void parse(Port& p, const uint8_t* bytes, size_t n, MessageQueue* q) {
    for (size_t i = 0; i < n; ++i) {
      const uint8_t b = bytes[i];
      if (b >= 0xF8) {
        q->push(b, 0, 0);
        continue;
      }
      if (b == 0xF0) {
        p.inSysex = true;
        p.sysex.assign(1, b);
        continue;
      }
      if (p.inSysex) {
        if (b == 0xF7) {
          p.sysex.push_back(b);
          q->pushSysex(p.sysex.data(), p.sysex.size());
          p.inSysex = false;
          continue;
        }
        if (b < 0x80) {
          if (p.sysex.size() < 4096) p.sysex.push_back(b);
          continue;
        }
        p.inSysex = false; // a status byte ends a SysEx nobody closed, and is read below
      }
      if (b >= 0x80) {
        p.status = b;
        p.have = 0;
        p.need = shortMessageLength(b) - 1;
        if (p.need <= 0) {
          q->push(b, 0, 0);
          p.status = b >= 0xF0 ? 0 : p.status;
        }
        continue;
      }
      if (!p.status || p.need <= 0) continue; // data with no status: dropped
      p.data[p.have++] = b;
      if (p.have >= p.need) {
        q->push(p.status, p.data[0], p.need > 1 ? p.data[1] : 0);
        p.have = 0;
        if ((p.status & 0xF0) == 0xF0) p.status = 0; // system common has no running status
      }
    }
  }

  /** One thread for every port: AMidi has no blocking read, so it polls,
   *  at a millisecond while something is open. */
  void readLoop() {
    const Api& a = api();
    uint8_t buffer[1024];
    while (running_.load()) {
      bool any = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        MessageQueue* const q = queue_;
        for (Port& p : ports_) {
          any = true;
          for (;;) {
            int32_t opcode = 0;
            size_t got = 0;
            int64_t when = 0;
            const ssize_t r = a.receive(p.port, &opcode, buffer, sizeof(buffer), &got, &when);
            if (r <= 0) break;
            if (opcode == 1 /* AMIDI_OPCODE_DATA */ && q && got > 0) parse(p, buffer, got, q);
          }
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(any ? 1 : 20));
    }
  }

  std::mutex mutex_;
  std::vector<Port> ports_;
  std::vector<std::pair<int, void*>> devices_;
  std::thread reader_;
  std::atomic<bool> running_{false};
  MessageQueue* queue_ = nullptr; // under mutex_, for as long as anything is put in it
  bool started_ = false;
};

} // namespace amididetail

/** The Android Device: every MIDI device plugged in, as one input -- a phone
 *  has no patchbay to choose a port in, and a keyboard plugged in later
 *  plays too. AMidi, through the app's activity (amididetail::Hub). */
class Device {
public:
  static std::vector<std::string> listDevices() { return {std::string("All MIDI devices")}; }
  const std::string& deviceName() const { return deviceName_; }
  bool open(MessageQueue* queue, int = -1) {
    close();
    error_.clear();
    if (!amididetail::Hub::instance().start(&error_)) return false;
    queue_ = queue;
    amididetail::Hub::instance().setQueue(queue);
    deviceName_ = "All MIDI devices";
    return true;
  }
  void close() {
    if (queue_) amididetail::Hub::instance().leaveQueue(queue_);
    queue_ = nullptr;
  }
  /** Never: the Hub opens what comes back by itself, and lets go of what a
   *  device that went was holding. */
  bool takeDeviceLost() { return false; }
  const std::string& error() const { return error_; }
  ~Device() { close(); }

private:
  MessageQueue* queue_ = nullptr;
  std::string error_, deviceName_;
};

#elif defined(__linux__) && !defined(SONORE_APPLE_SYNTAX_CHECK)

/** The Linux Device: the contract of the winmm one above, over one port of its
 *  own in ALSA's sequencer, read by a thread that close() joins.
 *
 *  The sequencer and not the keyboard's own rawmidi: that one belongs to
 *  whoever opened it first, and a desktop's sound server may have. */
class Device {
public:
  /** The port of this program's own, which anything can be connected to with
   *  aconnect or a patchbay, then every port that can be listened to: the
   *  keyboards that are plugged in, and other programs. */
  static std::vector<std::string> listDevices() {
    std::vector<std::string> names{kOwnPort};
    for (const alsaseqdetail::Port& s : alsaseqdetail::ports(alsaseqdetail::Port::plays)) names.push_back(s.name);
    return names;
  }

  const std::string& deviceName() const { return deviceName_; }

  /** Input `index` of listDevices(). With none chosen, or one that is not
   *  there, every keyboard plugged in at once, as on a Mac: only this
   *  program's own port was open, so a keyboard played nothing until somebody
   *  connected the two from a terminal. */
  bool open(MessageQueue* queue, int index = -1) {
    // Idempotent, because a second open() used to OVERWRITE the handle and
    // leave the first one still delivering -- the same note arriving twice,
    // then three times, with no sign of where the copies came from. Closing
    // first costs nothing when nothing is open.
    close();
    error_.clear(); // the last failure is not this open's, as on Windows
    queue_ = queue;
    const std::vector<alsaseqdetail::Port> all = alsaseqdetail::ports(alsaseqdetail::Port::plays);
    const bool chosen = index >= 0 && (size_t) index <= all.size();
    wanted_ = pluggedIn(all);
    lib_ = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!lib_) {
      error_ = "libasound.so.2 is not installed";
      return false;
    }
    if (!resolve()) {
      error_ = "libasound is missing its sequencer entry points";
      return false;
    }
    // NONBLOCK: the read must return rather than park, so poll() owns the
    // waiting and the thread can always notice running_ went false.
    if (api_.open(&handle_, "default", 2 /* SND_SEQ_OPEN_INPUT */, 1 /* SND_SEQ_NONBLOCK */) < 0 || !handle_) {
      handle_ = nullptr;
      error_ = "ALSA's MIDI sequencer is not available";
      return false;
    }
    api_.setClientName(handle_, program_invocation_short_name);
    // Written to by anybody, and subscribed to by anybody.
    const int port = api_.createPort(handle_, "MIDI in", (1u << 1) | (1u << 6) /* WRITE | SUBS_WRITE */,
                                     (1u << 1) | (1u << 20) /* MIDI_GENERIC | APPLICATION */);
    if (port < 0 || api_.newDecoder(kLongest, &decoder_) < 0 || !decoder_) {
      decoder_ = nullptr;
      error_ = "ALSA's MIDI sequencer refused a port";
      return false;
    }
    // Every message with its status: the parser is given whole ones.
    api_.noStatus(decoder_, 1);
    // Told when a port goes. The connection goes with it, and is not made again
    // when the keyboard is back a moment later under the same name and number.
    lost_.store(false, std::memory_order_relaxed);
    sources_.clear();
    (void) api_.connectFrom(handle_, port, 0, 1); // the sequencer's own announcements
    if (chosen && index > 0) {
      const alsaseqdetail::Port& s = all[(size_t) index - 1];
      if (api_.connectFrom(handle_, port, s.client, s.port) < 0) {
        error_ = "the MIDI input device refused to open";
        return false;
      }
      sources_.push_back(s);
      deviceName_ = s.name;
    } else if (chosen) {
      deviceName_ = kOwnPort;
    } else {
      // Of a MIDI 2.0 keyboard its port 0 alone, which is every group of it:
      // connected to a group as well, each note arrived twice.
      const auto whole = [this](const alsaseqdetail::Port& s) {
        for (const alsaseqdetail::Port& c : sources_)
          if (s.ump && c.client == s.client && c.port == 0) return true;
        return false;
      };
      for (const alsaseqdetail::Port& s : wanted_)
        if (!whole(s) && api_.connectFrom(handle_, port, s.client, s.port) >= 0) sources_.push_back(s);
      deviceName_ = "every MIDI keyboard";
    }
    bytes_.assign(kLongest, 0);
    parsers_.clear();
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { pump(); });
    return true;
  }

  // Stops and joins the reader before the object goes away. Without it a
  // joinable std::thread is destroyed -> std::terminate takes the whole app
  // down, and poll() instead of a blocking read is what makes the join
  // actually return rather than hang.
  ~Device() { close(); }

  void close() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
    if (decoder_) api_.freeDecoder(decoder_);
    decoder_ = nullptr;
    if (handle_) api_.close(handle_);
    handle_ = nullptr;
    if (lib_) {
      dlclose(lib_);
      lib_ = nullptr;
    }
  }

  /** [main-thread] True once since a keyboard this was connected to went away:
   *  it has to be opened again, even if one of the same name is there now. */
  bool takeDeviceLost() { return lost_.exchange(false, std::memory_order_acq_rel); }

  /** [main-thread] Whether the keyboards that are plugged in are still the ones
   *  there were at open(), for one that was opened with none chosen:
   *  listDevices() changes with every program that opens a port, too. By what
   *  there was and not by what connected, or one that refused would have it
   *  opened again for ever. */
  bool sameKeyboards() const {
    const std::vector<alsaseqdetail::Port> now = pluggedIn(alsaseqdetail::ports(alsaseqdetail::Port::plays));
    bool same = now.size() == wanted_.size();
    for (size_t i = 0; same && i < now.size(); ++i)
      same = now[i].client == wanted_[i].client && now[i].port == wanted_[i].port;
    return same;
  }

  const std::string& error() const { return error_; }

private:
  /** Every keyboard. Not other programs, whose notes may be meant for somebody
   *  else, nor the kernel's loop from one of them to the next. */
  static std::vector<alsaseqdetail::Port> pluggedIn(const std::vector<alsaseqdetail::Port>& all) {
    std::vector<alsaseqdetail::Port> out;
    for (const alsaseqdetail::Port& s : all)
      if (s.hardware && s.name.compare(0, 12, "Midi Through") != 0) out.push_back(s);
    return out;
  }

  /** Entry 0, by the name it has always had: it is what was remembered. */
  static constexpr const char* kOwnPort = "ALSA virtual rawmidi port";
  /** The longest piece a message comes in. The kernel cuts a keyboard's SysEx
   *  at 4096; another program's may be larger. */
  static constexpr size_t kLongest = 65536;

  /** The slice of libasound this needs, resolved at run time. Handles and
   *  events are its own business and stay behind pointers. */
  struct Api {
    int (*open)(void**, const char*, int, int) = nullptr;
    int (*close)(void*) = nullptr;
    int (*setClientName)(void*, const char*) = nullptr;
    int (*createPort)(void*, const char*, unsigned, unsigned) = nullptr;
    int (*connectFrom)(void*, int, int, int) = nullptr;
    int (*eventInput)(void*, void**) = nullptr;
    int (*pollCount)(void*, short) = nullptr;
    int (*pollDescriptors)(void*, struct pollfd*, unsigned, short) = nullptr;
    int (*newDecoder)(size_t, void**) = nullptr;
    void (*freeDecoder)(void*) = nullptr;
    void (*noStatus)(void*, int) = nullptr;
    long (*decode)(void*, unsigned char*, long, const void*) = nullptr;
  };

  bool resolve() {
    bool all = true;
    const auto find = [&](auto& slot, const char* name) {
      slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib_, name));
      all = all && slot;
    };
    find(api_.open, "snd_seq_open");
    find(api_.close, "snd_seq_close");
    find(api_.setClientName, "snd_seq_set_client_name");
    find(api_.createPort, "snd_seq_create_simple_port");
    find(api_.connectFrom, "snd_seq_connect_from");
    find(api_.eventInput, "snd_seq_event_input");
    find(api_.pollCount, "snd_seq_poll_descriptors_count");
    find(api_.pollDescriptors, "snd_seq_poll_descriptors");
    find(api_.newDecoder, "snd_midi_event_new");
    find(api_.freeDecoder, "snd_midi_event_free");
    find(api_.noStatus, "snd_midi_event_no_status");
    find(api_.decode, "snd_midi_event_decode");
    return all;
  }

  void pump() {
    // The wait happens in poll(), with a timeout: with no MIDI arriving, a
    // read that waited would never come back to look at running_, and quitting
    // the app while not playing is the common case.
    const int count = api_.pollCount(handle_, POLLIN);
    std::vector<struct pollfd> fds(count > 0 ? (size_t) count : 0);
    if (count > 0) api_.pollDescriptors(handle_, fds.data(), (unsigned) count, POLLIN);
    while (running_.load(std::memory_order_acquire)) {
      if (fds.empty()) {
        struct timespec ts{0, 5 * 1000 * 1000}; // 5 ms
        nanosleep(&ts, nullptr);
      } else if (::poll(fds.data(), (nfds_t) fds.size(), 100 /* ms */) <= 0) {
        continue;
      }
      while (running_.load(std::memory_order_acquire)) {
        void* event = nullptr;
        const int got = api_.eventInput(handle_, &event);
        if (got == -ENOSPC) continue; // some were lost: more than there was room for
        if (got < 0 || !event) break; // no more for now
        noteDeparture(static_cast<const uint8_t*>(event));
        // Something other than MIDI -- a port come or gone -- is no bytes.
        const long bytes = api_.decode(decoder_, bytes_.data(), (long) bytes_.size(), event);
        if (bytes <= 0) continue;
        // A parser for each port it came from: a SysEx comes in pieces, and
        // another keyboard's note may come between two of them.
        const uint8_t* const from = static_cast<const uint8_t*>(event) + 12; // snd_seq_event_t's source
        StreamParser& parser = parserFor((uint16_t) (from[0] << 8 | from[1]));
        for (long i = 0; i < bytes; ++i) parser.feed(bytes_[(size_t) i], *queue_);
      }
    }
  }

  /** An announcement that a client or a port has gone, when it is one this was
   *  connected to. The layout is the kernel's: the type, who from at 12, and
   *  whose client and port it is about at 16. */
  void noteDeparture(const uint8_t* event) {
    constexpr uint8_t kClientExit = 61, kPortExit = 64; // SND_SEQ_EVENT_CLIENT_EXIT, _PORT_EXIT
    if (event[12] != 0 || (event[0] != kClientExit && event[0] != kPortExit)) return;
    for (const alsaseqdetail::Port& s : sources_)
      if (s.client == event[16] && (event[0] == kClientExit || s.port == event[17]))
        lost_.store(true, std::memory_order_release);
  }

  StreamParser& parserFor(uint16_t source) {
    for (auto& p : parsers_)
      if (p.first == source) return p.second;
    if (parsers_.size() >= 64) parsers_.clear(); // ports that come and go for ever
    parsers_.emplace_back(source, StreamParser());
    return parsers_.back().second;
  }

  void* lib_ = nullptr;
  void* handle_ = nullptr;
  void* decoder_ = nullptr;
  Api api_;
  MessageQueue* queue_ = nullptr;
  std::string error_;
  std::thread thread_;
  std::vector<uint8_t> bytes_;
  std::vector<std::pair<uint16_t, StreamParser>> parsers_; // the reader's own
  std::vector<alsaseqdetail::Port> sources_; // what open() connected; not touched while the reader runs
  std::vector<alsaseqdetail::Port> wanted_;  // the keyboards there were then
  std::string deviceName_;
  std::atomic<bool> running_{false};
  std::atomic<bool> lost_{false};
};

// ── macOS: CoreMIDI ─────────────────────────────────────────────────────────
#elif defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)

/** The macOS Device: the contract of the winmm one above, over CoreMIDI --
 *  one source, or every source at once when none is chosen, each with a
 *  StreamParser of its own. */
class Device {
public:
  /** Every CoreMIDI source. Compiled on macOS; unrun against a device, because
   *  the CI runner has none. */
  static std::vector<std::string> listDevices() {
    std::vector<std::string> names;
    const ItemCount count = MIDIGetNumberOfSources();
    for (ItemCount i = 0; i < count; ++i) names.push_back(sourceName(MIDIGetSource(i)));
    return names;
  }

  const std::string& deviceName() const { return deviceName_; }

  bool open(MessageQueue* queue, int index = -1) {
    // Idempotent, because a second open() used to OVERWRITE the handle and
    // leave the first one still delivering -- the same note arriving twice,
    // then three times, with no sign of where the copies came from. Closing
    // first costs nothing when nothing is open.
    close();
    error_.clear(); // the last failure is not this open's, as on Windows
    queue_ = queue;
    sourceIndex_ = index;
    if (MIDIGetNumberOfSources() == 0) {
      error_ = "no CoreMIDI source is connected";
      return false;
    }
    CFStringRef name = CFSTR("Sonore");
    if (MIDIClientCreate(name, nullptr, nullptr, &client_) != noErr) {
      error_ = "CoreMIDI refused to create a client";
      return false;
    }
    if (MIDIInputPortCreate(client_, CFSTR("In"), readProc, this, &port_) != noErr) {
      error_ = "CoreMIDI refused to create an input port";
      return false;
    }
    // The source the picker chose, as on every other platform. This said the
    // standalone had no UI to choose with; it has one, and here the choice
    // was ignored -- every source connected, and no name for the picker to
    // show. With no choice (-1, or one that has gone), every source at once:
    // whatever was plugged in should just work.
    //
    // A parser PER SOURCE, handed to CoreMIDI as the connection's refCon. One
    // shared parser meant one shared SysEx in progress: a note from a second
    // keyboard in the middle of the first one's SysEx ended it, and both were
    // lost. Sized before anything connects, so the pointers never move.
    const ItemCount sources = MIDIGetNumberOfSources();
    const bool one = index >= 0 && (ItemCount) index < sources;
    parsers_.assign(one ? 1 : (size_t) sources, StreamParser());
    if (one) {
      const MIDIEndpointRef source = MIDIGetSource((ItemCount) index);
      MIDIPortConnectSource(port_, source, &parsers_[0]);
      deviceName_ = sourceName(source);
    } else {
      for (ItemCount i = 0; i < sources; ++i)
        MIDIPortConnectSource(port_, MIDIGetSource(i), &parsers_[(size_t) i]);
      deviceName_ = sources == 1 ? sourceName(MIDIGetSource(0)) : std::string("every MIDI source");
    }
    return true;
  }

  // RAII: dropping a Device without close() would leak the CoreMIDI port and
  // client, which keep delivering into a queue that is about to disappear.
  ~Device() { close(); }

  void close() {
    if (port_) MIDIPortDispose(port_);
    if (client_) MIDIClientDispose(client_);
    port_ = 0;
    client_ = 0;
  }

  bool takeDeviceLost() { return false; } // nothing here says so; the list of sources does

  const std::string& error() const { return error_; }

private:
  static void readProc(const MIDIPacketList* list, void* refCon, void* connRefCon) {
    auto* self = (Device*) refCon;
    auto* parser = (StreamParser*) connRefCon;
    if (!self || !self->queue_ || !list || !parser) return;
    // Every byte of every packet through this source's own parser. A packet
    // is a byte run: it may hold several messages, a fragment of a SysEx
    // that continues in the next, a clock byte inside either, and a message
    // after a SysEx's F7. The parser keeps its state between packets, and
    // never reads past the bytes a packet actually holds.
    ::sonore::detail::forEachMidiPacket(list, [&](MIDITimeStamp, const uint8_t* data, UInt16 length) {
      for (UInt16 i = 0; i < length; ++i) parser->feed(data[i], *self->queue_);
    });
  }

  MIDIClientRef client_ = 0;
  MIDIPortRef port_ = 0;
  MessageQueue* queue_ = nullptr;
  std::string error_, deviceName_;
  int sourceIndex_ = -1;
  /** One per connected source, held BETWEEN packets: CoreMIDI splits a long
   *  SysEx across several, and two sources must not share one in progress. */
  std::vector<StreamParser> parsers_;

  static std::string sourceName(MIDIEndpointRef endpoint) {
    CFStringRef name = nullptr;
    if (MIDIObjectGetStringProperty(endpoint, kMIDIPropertyDisplayName, &name) != noErr || !name)
      return std::string("MIDI source");
    const CFIndex length = CFStringGetLength(name);
    const CFIndex bytes = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
    std::vector<char> buffer((size_t) bytes, 0);
    const bool ok = CFStringGetCString(name, buffer.data(), bytes, kCFStringEncodingUTF8);
    CFRelease(name);
    return ok ? std::string(buffer.data()) : std::string("MIDI source");
  }
};

#else

/** No MIDI backend for this platform: the same calls, an empty list, and an
 *  open() that says so. */
class Device {
public:
  static std::vector<std::string> listDevices() { return {}; }
  const std::string& deviceName() const { return deviceName_; }
  bool open(MessageQueue*, int = -1) {
    error_ = "no MIDI backend for this platform";
    return false;
  }
  void close() {}
  bool takeDeviceLost() { return false; }
  const std::string& error() const { return error_; }

private:
  std::string error_, deviceName_;
};

#endif

} // namespace midiin
} // namespace sonore
