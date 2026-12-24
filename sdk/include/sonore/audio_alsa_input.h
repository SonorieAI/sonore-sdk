// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: Linux audio capture (ALSA, dlopened).
//
// The mirror of audio_alsa.h, with the same policy for the same reason:
// libasound is resolved at RUNTIME, so the SDK builds with no ALSA dev package
// and a machine with no sound card (CI, WSL) fails gracefully with a named
// reason rather than failing to build.
//
// snd_pcm_set_params is asked to allow resampling, which is what lets a 44.1k
// interface feed a 48k session -- the same job AUTOCONVERTPCM does on Windows,
// and the same reason: the output picked the rate before capture was opened
// and the DSP is already prepared at it.
#pragma once

#if defined(__linux__)

#include <dlfcn.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "audio_ring.h"

namespace sonore {
namespace standalone {

class AlsaInput {
public:
  /** True once since a read failed past recovery -- a USB microphone
   *  unplugged, the server under the alias gone. Polled by the standalone,
   *  which then closes the input. */
  bool takeDeviceLost() { return lost_.exchange(false, std::memory_order_acq_rel); }

  ~AlsaInput() { stop(); }

  /** The same names the output backend offers. Enumerating the real card list
   *  needs the config API; these are the aliases that exist on every install. */
  static std::vector<std::string> listDevices() {
    void* lib = dlopen("libasound.so.2", RTLD_LAZY);
    if (!lib) return {};
    // Not dlclosed: audio libraries register atexit handlers and unloading
    // them is a classic shutdown crash.
    // plughw, as the output's list says why.
    return {"default", "sysdefault", "plughw:0,0", "plughw:1,0", "pulse", "pipewire"};
  }

  double sampleRate() const { return sampleRate_; }
  const std::string& deviceName() const { return deviceName_; }
  const std::string& error() const { return error_; }
  uint64_t droppedFrames() const { return ring_.droppedFrames(); }
  uint64_t starvedFrames() const { return ring_.starvedFrames(); }
  /** Frames read() would deliver now -- none while the cushion is filling:
   *  what a reader paced by the device, rather than by the computer's clock,
   *  waits for. [reader] */
  size_t availableFrames() const { return ring_.readable(); }

  bool open(int deviceIndex, double wantedRate) {
    // Whatever was open goes first, as the WASAPI input's open() does: a
    // second open() leaked the first PCM and reset the ring under a running
    // capture thread. And the last failure is not this one's.
    stop();
    error_.clear();
    lib_ = dlopen("libasound.so.2", RTLD_LAZY);
    if (!lib_) {
      error_ = "libasound.so.2 is not available";
      return false;
    }
    open_ = (OpenFn) dlsym(lib_, "snd_pcm_open");
    setParams_ = (SetParamsFn) dlsym(lib_, "snd_pcm_set_params");
    readi_ = (ReadiFn) dlsym(lib_, "snd_pcm_readi");
    recover_ = (RecoverFn) dlsym(lib_, "snd_pcm_recover");
    close_ = (CloseFn) dlsym(lib_, "snd_pcm_close");
    start_ = (StartFn) dlsym(lib_, "snd_pcm_start");
    if (!open_ || !setParams_ || !readi_ || !recover_ || !close_) {
      error_ = "libasound is missing expected symbols";
      return false;
    }

    const std::vector<std::string> devices = listDevices();
    deviceName_ = (deviceIndex > 0 && (size_t) deviceIndex < devices.size())
                      ? devices[(size_t) deviceIndex]
                      : devices[0];
    sampleRate_ = wantedRate > 0.0 ? wantedRate : 48000.0;
    // As the output: one that is not there, or opens and then refuses, falls
    // back to the default.
    if (!openDevice(deviceName_)) {
      if (deviceName_ == devices[0]) return false;
      deviceName_ = devices[0];
      if (!openDevice(deviceName_)) return false;
    }

    ring_.reset(kBlock * 8 + AudioRing::kLargestRead);
    // The cushion the WASAPI input has, for the same two clocks: the reader
    // waits for two blocks before its first read, and again after a short
    // one, rather than coming up short at start-up and wherever the phases
    // of capture and playback cross -- a crackle each time.
    ring_.setPrime(kBlock * 2);
    block_.assign(kBlock * 2, 0.0f);
    return true;
  }

  bool run() {
    if (!pcm_) return false;
    running_.store(true, std::memory_order_release);
    lost_.store(false, std::memory_order_relaxed);
    if (start_) start_(pcm_);
    thread_ = std::thread([this] { captureLoop(); });
    return true;
  }

  void stop() {
    if (running_.exchange(false)) {
      if (thread_.joinable()) thread_.join();
    }
    if (pcm_ && close_) {
      close_(pcm_);
      pcm_ = nullptr;
    }
  }

  void read(float* left, float* right, uint32_t frames) { ring_.read(left, right, frames); }

private:
  static constexpr uint32_t kBlock = 256;

  bool openDevice(const std::string& name) {
    constexpr int kStreamCapture = 1;       // SND_PCM_STREAM_CAPTURE
    constexpr int kFormatFloatLe = 14;      // SND_PCM_FORMAT_FLOAT_LE
    constexpr int kAccessRwInterleaved = 3; // SND_PCM_ACCESS_RW_INTERLEAVED
    pcm_ = nullptr;
    if (open_(&pcm_, name.c_str(), kStreamCapture, 0) < 0 || !pcm_) {
      pcm_ = nullptr;
      error_ = "no ALSA capture device (is a sound server running?)";
      return false;
    }
    if (setParams_(pcm_, kFormatFloatLe, kAccessRwInterleaved, 2, (unsigned) sampleRate_,
                   1 /* allow resample */, 40000 /* usec */) < 0) {
      error_ = "the device refused float stereo capture";
      close_(pcm_);
      pcm_ = nullptr;
      return false;
    }
    error_.clear();
    return true;
  }

  using OpenFn = int (*)(void**, const char*, int, int);
  using SetParamsFn = int (*)(void*, int, int, unsigned, unsigned, int, unsigned);
  using ReadiFn = long (*)(void*, void*, unsigned long);
  using RecoverFn = int (*)(void*, int, int);
  using CloseFn = int (*)(void*);
  using StartFn = int (*)(void*);

  void captureLoop() {
    float* const buffer = block_.data(); // sized in open(), before the thread
    while (running_.load(std::memory_order_acquire)) {
      const long got = readi_(pcm_, buffer, kBlock);
      if (got < 0) {
        // An overrun is normal under load and recoverable; anything the
        // recovery does not fix ends the loop rather than spinning on an
        // error forever. It used to end it silently, leaving the input
        // "open" with a ring nothing would fill again; it is reported now.
        if (!recover_ || recover_(pcm_, (int) got, 1) < 0) {
          lost_.store(true, std::memory_order_release);
          return;
        }
        continue;
      }
      if (got > 0) ring_.write(buffer, (size_t) got);
    }
  }

  void* lib_ = nullptr;
  void* pcm_ = nullptr;
  OpenFn open_ = nullptr;
  SetParamsFn setParams_ = nullptr;
  ReadiFn readi_ = nullptr;
  RecoverFn recover_ = nullptr;
  CloseFn close_ = nullptr;
  StartFn start_ = nullptr;

  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> lost_{false};
  AudioRing ring_;
  std::vector<float> block_;
  double sampleRate_ = 0.0;
  std::string deviceName_, error_;
};

using PlatformAudioInput = AlsaInput;

} // namespace standalone
} // namespace sonore

#endif // __linux__
