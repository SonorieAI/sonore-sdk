// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: Linux audio output (ALSA, dlopened).
//
// Same policy as the GTK webview: libasound is resolved at RUNTIME, so the SDK
// builds with no ALSA dev package and a machine without sound (CI, WSL) fails
// gracefully with a named reason instead of failing to build or crashing.
//
// The stream is plain blocking writei on "default" at the device's preference:
// PulseAudio/PipeWire sit behind that PCM on every desktop distro, so this is
// the path that actually reaches speakers.
#pragma once

#if defined(__linux__)

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace sonore {
namespace standalone {

namespace alsadetail {

/** Where the kernel describes its sound cards. A test points it elsewhere. */
inline std::string& cardsFolder() {
  static std::string folder = "/proc/asound";
  return folder;
}

/** A small text file whole, or nothing. */
inline std::string readText(const std::string& path) {
  std::string text;
  if (std::FILE* f = std::fopen(path.c_str(), "r")) {
    char part[1024];
    size_t got = 0;
    while (text.size() < 65536 && (got = std::fread(part, 1, sizeof(part), f)) > 0) text.append(part, got);
    std::fclose(f);
  }
  return text;
}

/** `text` between `from` and `to`, without the spaces around it. */
inline std::string between(const std::string& text, size_t from, size_t to) {
  to = to < text.size() ? to : text.size();
  while (from < to && (text[from] == ' ' || text[from] == '\t')) ++from;
  while (to > from && (text[to - 1] == ' ' || text[to - 1] == '\t')) --to;
  return text.substr(from, to > from ? to - from : 0);
}

/** One thing a card plays or records through. */
struct CardDevice {
  std::string label; ///< "Scarlett 2i2 USB (plughw:CARD=USB,DEV=0)"
  std::string pcm;   ///< "plughw:CARD=USB,DEV=0": what snd_pcm_open() takes.
};

/**
 * Every card's outputs, or inputs, from the kernel's own list: nothing is
 * opened, so it can be asked every couple of seconds.
 *
 * By the card's ID and not its number: the numbers go by which was found first
 * as the machine started, and a name written down for the next launch must be
 * the same card's then. Through plughw, as listDevices() says.
 */
inline std::vector<CardDevice> cardDevices(bool capture) {
  struct Found {
    int card, device;
    std::string name;
  };
  std::vector<Found> found;
  // "02-00: USB Audio : USB Audio : playback 1 : capture 1"
  const std::string pcms = readText(cardsFolder() + "/pcm");
  for (size_t at = 0; at < pcms.size();) {
    size_t end = pcms.find('\n', at);
    if (end == std::string::npos) end = pcms.size();
    const std::string line = pcms.substr(at, end - at);
    at = end + 1;
    Found f{-1, -1, {}};
    if (std::sscanf(line.c_str(), "%d-%d:", &f.card, &f.device) != 2 || f.card < 0 || f.device < 0) continue;
    if (line.find(capture ? ": capture " : ": playback ") == std::string::npos) continue;
    const size_t name = line.find(':') + 1;
    f.name = between(line, name, line.find(" : ", name));
    found.push_back(f);
  }
  std::vector<CardDevice> out;
  const std::string cards = "\n" + readText(cardsFolder() + "/cards");
  for (const Found& f : found) {
    const std::string id = [&] {
      const std::string text = readText(cardsFolder() + "/card" + std::to_string(f.card) + "/id");
      return between(text, 0, text.find('\n'));
    }();
    const std::string pcm = "plughw:CARD=" + (id.empty() ? std::to_string(f.card) : id) +
                            ",DEV=" + std::to_string(f.device);
    // " 2 [USB            ]: USB-Audio - Scarlett 2i2 USB"
    std::string card = id;
    for (size_t at = 0; at < cards.size();) {
      const size_t line = at + 1;
      size_t end = cards.find('\n', line);
      if (end == std::string::npos) end = cards.size();
      int number = -1;
      char open = 0;
      if (std::sscanf(cards.substr(line, end - line).c_str(), " %d %c", &number, &open) == 2 && open == '[' &&
          number == f.card) {
        const size_t kind = cards.find("]: ", line);
        const size_t dash = kind < end ? cards.find(" - ", kind) : std::string::npos;
        if (dash < end) card = between(cards, dash + 3, end);
        break;
      }
      at = end;
    }
    // What part of the card, where it has more than one: HDMI beside analog.
    int same = 0;
    for (const Found& other : found) same += other.card == f.card;
    if (same > 1 && !f.name.empty()) card += ", " + f.name;
    out.push_back({card + " (" + pcm + ")", pcm});
  }
  return out;
}

/** The names that are the same on every machine, always first and in this
 *  order: a number saved or typed goes on meaning what it did. */
inline std::vector<std::string> fixedNames() {
  // plughw, not hw: a raw hw: device takes only the formats its codec
  // speaks, and nearly no codec speaks float, so the two card entries were
  // refused on almost every machine. The plug layer converts format, rate
  // and channel count, and is still that card with no mixer in between.
  return {"default", "sysdefault", "plughw:0,0", "plughw:1,0", "pulse", "pipewire"};
}

/** fixedNames(), then every card there is. */
inline std::vector<std::string> names(bool capture) {
  std::vector<std::string> all = fixedNames();
  for (const CardDevice& d : cardDevices(capture)) all.push_back(d.label);
  return all;
}

/** What snd_pcm_open() is given for an entry of names(). */
inline std::string pcmOf(const std::string& name) {
  const size_t open = name.rfind(" (plughw:");
  if (open == std::string::npos || name.back() != ')') return name;
  return name.substr(open + 2, name.size() - open - 3);
}

} // namespace alsadetail

class AlsaOutput {
public:
  using RenderFn = std::function<void(float* interleaved, uint32_t frames, uint32_t channels)>;

  ~AlsaOutput() { stop(); }

  double sampleRate() const { return sampleRate_; }
  uint32_t channels() const { return channels_; }
  const std::string& error() const { return error_; }

  /** ALSA's names that exist on every install, then each output of each card,
   *  by the card's own name. The first two cards by number were all there
   *  was: an interface that came third, behind the graphics card's HDMI and
   *  the one on the board, could not be chosen. */
  static std::vector<std::string> listDevices() { return alsadetail::names(/*capture=*/false); }

  void setDeviceIndex(int index) { deviceIndex_ = index; }
  const std::string& deviceName() const { return deviceName_; }

  /** Negotiate the device; no audio flows until run(). */
  bool open(RenderFn render) {
    // Whatever was open goes first, as the WASAPI and ASIO outputs' open()
    // do: a second open() replaced render_ under a running stream and leaked
    // the first PCM, which keeps a hw device busy for the second. And the
    // last failure is not this one's.
    stop();
    error_.clear();
    render_ = std::move(render);

    // Versioned soname only: the unversioned .so lives in dev packages.
    lib_ = dlopen("libasound.so.2", RTLD_LAZY);
    if (!lib_) {
      error_ = "libasound.so.2 is not available";
      return false;
    }

    open_ = (OpenFn) dlsym(lib_, "snd_pcm_open");
    setParams_ = (SetParamsFn) dlsym(lib_, "snd_pcm_set_params");
    writei_ = (WriteiFn) dlsym(lib_, "snd_pcm_writei");
    recover_ = (RecoverFn) dlsym(lib_, "snd_pcm_recover");
    close_ = (CloseFn) dlsym(lib_, "snd_pcm_close");
    if (!open_ || !setParams_ || !writei_ || !recover_ || !close_) {
      error_ = "libasound is missing expected symbols";
      return false;
    }

    const std::vector<std::string> devices = listDevices();
    deviceName_ = (deviceIndex_ > 0 && (size_t) deviceIndex_ < devices.size())
                      ? devices[(size_t) deviceIndex_]
                      : devices[0];
    // A named device that is not there, or that opens and then will not play
    // this, falls back to "default" rather than leaving the app silent.
    if (openDevice(deviceName_)) return true;
    if (deviceName_ == devices[0]) return false;
    deviceName_ = devices[0];
    return openDevice(deviceName_);
  }

  /** True once since the device failed in a way recovery could not mend. */
  bool takeDeviceLost() { return lost_.exchange(false, std::memory_order_acq_rel); }

  bool run() {
    if (!pcm_) return false;
    lost_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);
    block_.assign((size_t) kBlock * channels_, 0.0f);
    thread_ = std::thread([this] { renderLoop(); });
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
    // The library handle is deliberately kept: dlclosing audio libraries that
    // register atexit handlers is a classic shutdown crash.
  }

private:
  bool openDevice(const std::string& name) {
    pcm_ = nullptr;
    if (open_(&pcm_, alsadetail::pcmOf(name).c_str(), 0 /* playback */, 0) < 0 || !pcm_) {
      pcm_ = nullptr;
      error_ = "no ALSA playback device (is a sound server running?)";
      return false;
    }
    // FLOAT_LE interleaved stereo at 48 kHz with ~40 ms of buffer. 48 kHz is a
    // request, not an assumption: set_params negotiates, and the DSP is
    // prepared at whatever the device actually granted.
    constexpr int kFormatFloatLe = 14; // SND_PCM_FORMAT_FLOAT_LE
    constexpr int kAccessRwInterleaved = 3; // SND_PCM_ACCESS_RW_INTERLEAVED
    if (setParams_(pcm_, kFormatFloatLe, kAccessRwInterleaved, channels_, (unsigned) sampleRate_,
                   1 /* allow resample */, 40000 /* usec */) < 0) {
      error_ = "the device refused float stereo playback";
      close_(pcm_);
      pcm_ = nullptr;
      return false;
    }
    error_.clear(); // of a named device that refused before this one took it
    return true;
  }

  /** Frames per write. The buffer for them is sized in run(), before the
   *  thread exists, so the loop itself never allocates. */
  static constexpr uint32_t kBlock = 256;

  void renderLoop() {
    float* const buffer = block_.data();
    while (running_.load(std::memory_order_acquire)) {
      render_(buffer, kBlock, channels_);
      // A short write is legal (the device took what fitted); the rest is
      // written in a second call rather than dropped, which was a click per
      // period on a device whose period is not a multiple of the block.
      uint32_t done = 0;
      while (done < kBlock && running_.load(std::memory_order_acquire)) {
        const long wrote =
            writei_(pcm_, buffer + (size_t) done * channels_, kBlock - done);
        if (wrote >= 0) {
          done += (uint32_t) wrote;
          continue;
        }
        // An underrun or a suspend is recovered (snd_pcm_prepare behind the
        // call) and the block retried. A device that cannot be recovered --
        // unplugged, server gone -- used to make this loop spin at full CPU,
        // and then to wait quietly until stop(), "open" and silent. It is
        // reported now, and the loop ends: the standalone reopens a device.
        if (recover_(pcm_, (int) wrote, 1) < 0) {
          lost_.store(true, std::memory_order_release);
          return;
        }
      }
    }
  }

  using OpenFn = int (*)(void**, const char*, int, int);
  using SetParamsFn = int (*)(void*, int, int, unsigned, unsigned, int, unsigned);
  using WriteiFn = long (*)(void*, const void*, unsigned long);
  using RecoverFn = int (*)(void*, int, int);
  using CloseFn = int (*)(void*);

  RenderFn render_;
  std::vector<float> block_;
  int deviceIndex_ = 0;
  std::string deviceName_;
  void* lib_ = nullptr;
  void* pcm_ = nullptr;
  OpenFn open_ = nullptr;
  SetParamsFn setParams_ = nullptr;
  WriteiFn writei_ = nullptr;
  RecoverFn recover_ = nullptr;
  CloseFn close_ = nullptr;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> lost_{false};
  double sampleRate_ = 48000.0;
  uint32_t channels_ = 2;
  std::string error_;
};

} // namespace standalone
} // namespace sonore

#endif // __linux__
