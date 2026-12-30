// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: hosting OTHER people's plugins.
//
// Everything else in this SDK is about being a plugin. This is the other
// direction: scanning a folder, finding what is in it, loading one, driving it
// with audio and MIDI, reading and writing its state. It is what an application
// needs to put third-party processors in its own signal path.
//
// The machinery is not new. The host tests in sdk/tests have been loading
// built artifacts and driving them as a host does for a long time, and this is
// that code made reusable and given a contract. What it adds is the part a
// test never needed: scanning, enumeration, and a lifetime that survives being
// handed around.
//
// WHAT THIS SUPPORTS, and what it does not:
//
//   CLAP:   complete, and verified against every plugin this SDK builds.
//   VST3:   complete, same. Compiled in only where Steinberg's C API has been
//           vendored, because a user who wants CLAP hosting should not have to
//           fetch a second SDK to make a header compile.
//   AU / AUv3: macOS only, in host_au.h, which this file includes at its
//           end: the system registry scanned by type, AUv2 and AUv3 loaded,
//           rendered, automated, saved and edited. RUN on a Mac by
//           tests/mac_host_selftest.cpp, with Apple's own units; every Apple
//           call reports its failure by name.
//   LV2:    complete, and the reason it took longest: an LV2 host cannot learn
//           a plugin's NAME without parsing RDF, so this needed turtle.h
//           first. Compiled in where the LV2 headers have been vendored.
//   LADSPA: complete for what the format has: audio and control ports, and
//           nothing else -- no MIDI, no editor, no presets. Always compiled
//           in, because ladspa_abi.h declares its ABI and there is no SDK to
//           vendor.
//   VST2:   never. Steinberg no longer licenses its SDK, and a host built on a
//           reconstruction of it carries the same risk a plugin would.
//
// THREADING follows the same rules the wrappers obey. scan(), load(),
// prepare(), state and parameter reads are main-thread. process() is the audio
// thread and allocates nothing: every buffer it needs is sized in prepare().

#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <limits>
#include <thread>
#include <utility>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <algorithm>
#include <string>
#include <vector>

#include <clap/clap.h>

// VST3 hosting is compiled in only where Steinberg's C API has been vendored.
// A user who wants CLAP hosting and nothing else should not have to fetch a
// second SDK to get a header to compile, and #if __has_include says so at the
// point of use rather than in a build file nobody reads.
#if defined(__has_include)
#if __has_include(<vst3_c_api.h>)
#define SONORE_HOST_VST3 1
#include <vst3_c_api.h>
#include "vst3_uid.h"
#endif
#if __has_include(<lv2/core/lv2.h>)
#define SONORE_HOST_LV2 1
#include <lv2/atom/atom.h>
#include <lv2/core/lv2.h>
#include <lv2/midi/midi.h>
#include <lv2/state/state.h>
#include <lv2/urid/urid.h>
#include "lv2_atom.h"
#endif
#endif

#include "audio.h"
#include "ladspa_abi.h"
#include "number_text.h"
#include "transport.h"
#include "turtle.h"
#include "path_io.h"
#include "files.h"

#if defined(_WIN32)
// windows.h defines min and max as MACROS, which turn any later std::min or
// std::max into a syntax error -- and only when this header happens to be
// included FIRST. That made it an include-order landmine rather than a bug:
// gfx/viewport.h compiled for months and then stopped the day plugin_editor.h
// gained one more include, because the new one reached windows.h before
// viewport.h was seen.
//
// WIN32_LEAN_AND_MEAN for the ordinary reason: winsock, RPC, OLE and the shell
// are a large amount of preprocessing nobody here asked for.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/stat.h>
#endif

namespace sonore {
namespace host {

namespace detail {

// ── Between threads ──────────────────────────────────────────────────────────

/** A bounded multi-producer, single-consumer queue: Vyukov's ring, each slot
 *  carrying a sequence number that says whose turn it is. A producer never
 *  waits -- a full queue refuses -- and nothing allocates after
 *  construction, so a UI thread, an automation thread and the audio thread
 *  itself can all push while whoever is running the plugin pops. */
template <typename T, size_t Capacity>
class MpscQueue {
  static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "a power of two");

public:
  /** Empty, with room for Capacity values. The ring is a member array, so
   *  nothing is allocated now or later. */
  MpscQueue() {
    for (size_t i = 0; i < Capacity; ++i) slots_[i].seq.store(i, std::memory_order_relaxed);
  }

  /** [any thread] Copy `value` in. False, with nothing written, when the
   *  queue is full. Lock-free; it never waits for the consumer. */
  bool push(const T& value) {
    size_t pos = head_.load(std::memory_order_relaxed);
    for (;;) {
      Slot& slot = slots_[pos & (Capacity - 1)];
      const size_t seq = slot.seq.load(std::memory_order_acquire);
      const std::ptrdiff_t lag = (std::ptrdiff_t) (seq - pos);
      if (lag == 0) {
        if (head_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
          slot.value = value;
          slot.seq.store(pos + 1, std::memory_order_release);
          return true;
        }
      } else if (lag < 0) {
        return false; // full: the consumer has not reached this slot yet
      } else {
        pos = head_.load(std::memory_order_relaxed);
      }
    }
  }

  /** The one consumer. More than one thread may take that role, but never at
   *  the same time, and the hand-over must itself synchronise. */
  bool pop(T& out) {
    Slot& slot = slots_[tail_ & (Capacity - 1)];
    const size_t seq = slot.seq.load(std::memory_order_acquire);
    if ((std::ptrdiff_t) (seq - (tail_ + 1)) < 0) return false; // empty
    out = slot.value;
    slot.seq.store(tail_ + Capacity, std::memory_order_release);
    ++tail_;
    return true;
  }

private:
  /** One cell of the ring. `seq` is whose turn it is: equal to the position,
   *  a producer may write it; one past, the consumer may read it. */
  struct Slot {
    std::atomic<size_t> seq{0};
    T value{};
  };
  Slot slots_[Capacity];
  std::atomic<size_t> head_{0};
  size_t tail_ = 0;
};

/**
 * The newest value of each parameter that has been set and not yet delivered.
 *
 * A queue has an end, and it was met in the simplest way: a slider dragged
 * while nothing played. What did not fit was the END of the drag, the one value
 * that mattered. Here a later value replaces an earlier one, so there is always
 * room, and they come out in the order they were last set -- a preset chosen
 * and then a knob turned stay in that order.
 *
 * post() from any thread, lock-free; take() from whoever runs the plugin; reset()
 * before either.
 */
class PendingParams {
public:
  void reset(size_t count) {
    count_ = count;
    slots_.reset(new Slot[count > 0 ? count : 1]);
    taken_.clear();
    taken_.reserve(count);
    any_.store(false, std::memory_order_relaxed);
  }
  void post(size_t index, double value) {
    if (index >= count_) return;
    // The value and THEN the mark: whoever takes the mark sees this value or a
    // newer one, and a newer one marks it again.
    slots_[index].value.store(value, std::memory_order_relaxed);
    slots_[index].turn.store(turns_.fetch_add(1, std::memory_order_relaxed) + 1,
                             std::memory_order_release);
    any_.store(true, std::memory_order_release);
  }
  bool any() const { return any_.load(std::memory_order_acquire); }
  /** [any thread] What `index` was last set to, for as long as the plugin has
   *  yet to hear it: waiting, or taken and not heard(). */
  bool peek(size_t index, double& value) const {
    if (index >= count_) return false;
    const Slot& slot = slots_[index];
    // In this order: take() raises the second before it lowers the first.
    if (slot.turn.load(std::memory_order_acquire) == 0 && !slot.taken.load(std::memory_order_acquire))
      return false;
    value = slot.value.load(std::memory_order_relaxed);
    return true;
  }
  /** The plugin has run with what take() handed out. By the same thread. */
  void heard() {
    for (const Taken& t : taken_) slots_[t.index].taken.store(false, std::memory_order_release);
    taken_.clear();
  }
  /** Forget what is waiting: something newer has set everything. */
  void clear() {
    any_.store(false, std::memory_order_seq_cst); // first: a post() meanwhile raises it again
    for (size_t i = 0; i < count_; ++i) slots_[i].turn.store(0, std::memory_order_relaxed);
  }
  /** Calls `deliver(index, value)` for each. Allocates nothing. */
  template <typename Deliver>
  void take(Deliver deliver) {
    if (!any_.exchange(false, std::memory_order_acq_rel)) return;
    heard();
    for (size_t i = 0; i < count_; ++i) {
      if (slots_[i].turn.load(std::memory_order_relaxed) == 0) continue;
      slots_[i].taken.store(true, std::memory_order_release);
      if (const uint64_t turn = slots_[i].turn.exchange(0, std::memory_order_acq_rel))
        taken_.push_back({turn, i});
      else
        slots_[i].taken.store(false, std::memory_order_release); // cleared meanwhile
    }
    std::sort(taken_.begin(), taken_.end(),
              [](const Taken& a, const Taken& b) { return a.turn < b.turn; });
    for (const Taken& t : taken_) deliver(t.index, slots_[t.index].value.load(std::memory_order_relaxed));
  }

private:
  struct Slot {
    std::atomic<double> value{0.0};
    std::atomic<uint64_t> turn{0}; // 0: nothing waiting
    std::atomic<bool> taken{false};
  };
  struct Taken {
    uint64_t turn;
    size_t index;
  };
  std::unique_ptr<Slot[]> slots_;
  size_t count_ = 0;
  std::vector<Taken> taken_;
  std::atomic<uint64_t> turns_{0};
  std::atomic<bool> any_{false};
};

// ── Dynamic libraries ────────────────────────────────────────────────────────

#if defined(_WIN32)
/** A loaded library: an HMODULE on Windows, a dlopen() handle elsewhere.
 *  Null is none. */
using LibHandle = HMODULE;
// By UTF-8 path, as every path here is: LoadLibraryA read it as ANSI, so a
// plugin in a folder named in another script did not load.
//
// A file that is not a loadable image -- a truncated download, a plugin built
// for another architecture, a dependency missing -- made Windows raise its
// "Bad Image" hard-error box from inside LoadLibrary: modal, waiting for a
// click, on a desktop a scanning process may not even show, and the scan
// waited with it. A test scanning a corrupt plugin stood still for 33 minutes
// under ctest. The failure is a null handle instead: hard errors are turned
// off for this thread, for this call only, and the host's own mode restored.
/** Open a library by its UTF-8 path, running its initialisers. Null when
 *  `path` is null or the file does not load; closeLib() undoes it. */
inline LibHandle openLib(const char* path) {
  if (!path) return nullptr;
  DWORD previous = 0;
  const BOOL changed = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previous);
  const std::wstring given = pathio::widen(path);
  // Whole, which is the only way the loader below takes one.
  std::wstring whole(GetFullPathNameW(given.c_str(), 0, nullptr, nullptr), L'\0');
  if (!whole.empty())
    whole.resize(GetFullPathNameW(given.c_str(), (DWORD) whole.size(), &whole[0], nullptr));
  // A library the plugin brought along is beside IT, where Windows does not look:
  // it looks beside this program. Then as usual, for what is in the PATH.
  LibHandle h = whole.empty() ? nullptr
                              : LoadLibraryExW(whole.c_str(), nullptr,
                                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                   LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (!h) {
    const DWORD why = whole.empty() ? (DWORD) ERROR_MOD_NOT_FOUND : GetLastError();
    if (why == ERROR_MOD_NOT_FOUND || why == ERROR_INVALID_PARAMETER) h = LoadLibraryW(given.c_str());
  }
  if (changed) SetThreadErrorMode(previous, nullptr);
  return h;
}
/** The address of an exported symbol; null when `h` is null or exports no
 *  such name. */
inline void* libSymbol(LibHandle h, const char* name) {
  return h ? (void*) GetProcAddress(h, name) : nullptr;
}
/** Close what openLib() opened; null is ignored. Every pointer into the
 *  library is dangling afterwards. */
inline void closeLib(LibHandle h) {
  if (h) FreeLibrary(h);
}
/** ".clap", a CLAP file's extension on every platform. */
inline const char* clapExtension() { return ".clap"; }
#else
using LibHandle = void*;
inline LibHandle openLib(const char* path) {
  if (!path) return nullptr;
  // A name with no folder in it is a system library's to dlopen(), which looks
  // for it everywhere but here. It is a file in the current folder.
  const std::string here = std::strchr(path, '/') ? std::string() : std::string("./") + path;
  return dlopen(here.empty() ? path : here.c_str(), RTLD_LOCAL | RTLD_NOW);
}
inline void* libSymbol(LibHandle h, const char* name) { return h ? dlsym(h, name) : nullptr; }
inline void closeLib(LibHandle h) {
  if (h) dlclose(h);
}
inline const char* clapExtension() { return ".clap"; }
#endif

/** Whether a file that openLib() could not load may load another day as it is:
 *  it is a library for a process like this one, and what it needs was missing
 *  or the system held it back; or it could not be read. Not one that is no
 *  library, or is of the other word size, or is not there. */
inline bool mayLoadLater(const char* path) {
  errno = 0;
  std::FILE* file = path ? ::sonore::pathio::open(path, "rb") : nullptr;
  if (!file) {
    if (!path || errno == ENOENT || errno == ENOTDIR) return false;
#if defined(_WIN32)
    // A folder does not open here, and that says the same as a file held back.
    const DWORD is = GetFileAttributesW(::sonore::pathio::widenPath(path).c_str());
    if (is != INVALID_FILE_ATTRIBUTES && (is & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
#endif
    return true;
  }
  const auto read = [file](long at, unsigned char* to, size_t size) {
    return std::fseek(file, at, SEEK_SET) == 0 && std::fread(to, 1, size, file) == size;
  };
  unsigned char head[5] = {};
  bool may = read(0, head, sizeof(head));
#if defined(_WIN32)
  // MZ, where the PE header is, and in that 0x20b for 64 bits or 0x10b.
  unsigned char at[4] = {}, pe[26] = {};
  may = may && std::memcmp(head, "MZ", 2) == 0 && read(0x3c, at, sizeof(at)) && at[3] == 0 &&
        read((long) (at[0] | at[1] << 8 | at[2] << 16), pe, sizeof(pe)) && std::memcmp(pe, "PE\0\0", 4) == 0 &&
        pe[24] == 0x0b && pe[25] == (sizeof(void*) == 8 ? 2 : 1);
#elif defined(__APPLE__)
  // Mach-O of 64 bits, or one of several processors.
  may = may && (std::memcmp(head, "\xcf\xfa\xed\xfe", 4) == 0 || std::memcmp(head, "\xca\xfe\xba", 3) == 0);
#else
  may = may && std::memcmp(head, "\x7f" "ELF", 4) == 0 && head[4] == (sizeof(void*) == 8 ? 2 : 1);
#endif
  std::fclose(file);
  return may;
}

// ── A CLAP module's entry, initialised once ──────────────────────────────────
//
// clap_entry.init() is called once per module before anything else and
// deinit() once after the last use. The OS shares one loaded module between
// every handle opened on it, so two instances of a plugin -- or an instance
// and a rescan -- share one entry. Each initialised it for itself and the
// first to finish deinitialised it: init while initialised, deinit while
// instances were alive, and a plugin that keeps module-wide state without a
// count of its own freed it under a live instance. Counted here instead, by
// the entry's address, which is the module's.

/**
 * Where each of a plugin's channels is among a caller's, which are in
 * rolesFromMask()'s order, from the loudspeakers (ChannelRole) it says they
 * are. False, and nothing to go by, unless it names a different one for each.
 *
 * The surrounds of a 5.1 are the sides to one plugin and the back to another,
 * and are the same two loudspeakers. A layout that is not the usual one of its
 * width goes by role, lowest first, which is the order a WAV has any in: with
 * left, right, centre and the subwoofer in their places whatever follows.
 */
inline bool speakerPlaces(const uint8_t* theirs, uint32_t width, uint32_t* at) {
  if (width == 0 || width > 8) return false;
  for (uint32_t c = 0; c < width; ++c) {
    if (theirs[c] > kChannelTSR) return false;
    for (uint32_t other = 0; other < c; ++other)
      if (theirs[other] == theirs[c]) return false;
  }
  uint8_t ours[8] = {};
  rolesFromMask(defaultChannelMask(width), ours, 8);
  const auto place = [&](uint8_t role) { return (uint32_t) (std::find(ours, ours + width, role) - ours); };
  uint32_t taken = 0;
  bool usual = true;
  for (uint32_t c = 0; usual && c < width; ++c) {
    const uint8_t r = theirs[c];
    at[c] = place(r);
    if (at[c] == width)
      at[c] = place(r == kChannelSL ? kChannelBL : r == kChannelSR ? kChannelBR
                    : r == kChannelBL ? kChannelSL : r == kChannelBR ? kChannelSR : kChannelUnknown);
    usual = at[c] < width && !(taken & (1u << at[c]));
    if (usual) taken |= 1u << at[c];
  }
  for (uint32_t c = 0; !usual && c < width; ++c)
    at[c] = (uint32_t) std::count_if(theirs, theirs + width, [&](uint8_t r) { return r < theirs[c]; });
  return true;
}
struct ClapEntryCount {
  const clap_plugin_entry_t* entry;
  int users;
};
// Made once and never destroyed. A ClapPlugin can itself be a static -- or
// live in one -- and be destroyed during static destruction after these
// were: its release then locked a destroyed mutex and walked a destroyed
// vector, or skipped the deinit() it owed.
inline std::mutex& clapEntryLock() {
  static std::mutex* lock = new std::mutex;
  return *lock;
}
inline std::vector<ClapEntryCount>& clapEntryCounts() {
  static auto* counts = new std::vector<ClapEntryCount>;
  return *counts;
}
/** [main-thread] init() if this is the module's first user, else count one
 *  more. False if init() refused, and nothing is counted then. */
inline bool clapEntryAcquire(const clap_plugin_entry_t* entry, const char* path) {
  if (!entry) return false;
  std::lock_guard<std::mutex> guard(clapEntryLock());
  for (ClapEntryCount& c : clapEntryCounts())
    if (c.entry == entry) {
      ++c.users;
      return true;
    }
  if (!entry->init || !entry->init(path)) return false;
  clapEntryCounts().push_back({entry, 1});
  return true;
}
/** [main-thread] deinit() when the module's last user lets go. Before the
 *  library is closed, never after. */
inline void clapEntryRelease(const clap_plugin_entry_t* entry) {
  if (!entry) return;
  std::lock_guard<std::mutex> guard(clapEntryLock());
  auto& counts = clapEntryCounts();
  for (size_t i = 0; i < counts.size(); ++i)
    if (counts[i].entry == entry) {
      if (--counts[i].users == 0) {
        if (entry->deinit) entry->deinit();
        counts.erase(counts.begin() + (long) i);
      }
      return;
    }
}

/** The same for a VST3 module, whose entry and exit come in pairs: how many use
 *  each open library. A second instance used to start a module that was running,
 *  and closing either stopped it for the other. Steinberg's own entry code
 *  counts for itself; a module that does not use it need not. */
struct ModuleCount {
  LibHandle lib;
  int users;
};
inline std::vector<ModuleCount>& moduleCounts() {
  static auto* counts = new std::vector<ModuleCount>;
  return *counts;
}

/** Whether `path` ends in `extension`, given in lower case, however the file
 *  itself spells it. */
inline bool hasExtension(const std::string& path, const char* extension) {
  const size_t n = std::strlen(extension);
  if (path.size() <= n) return false;
  for (size_t i = 0; i < n; ++i) {
    char c = path[path.size() - n + i];
    if (c >= 'A' && c <= 'Z') c = (char) (c - 'A' + 'a');
    if (c != extension[i]) return false;
  }
  return true;
}

/** A bundle is a folder, and a shell that completes the name of one puts a
 *  slash after it. */
inline std::string withoutTrailingSlash(std::string path) {
  while (path.size() > 1 && (path.back() == '/'
#if defined(_WIN32)
                             || path.back() == '\\'
#endif
                             ))
    path.pop_back();
  return path;
}

#if defined(__APPLE__)
/** A plugin on a Mac is a folder, and what is in it is for the folder to say.
 *
 *  CoreFoundation is looked up rather than included: its headers bring in names
 *  of Apple's from 1984, Point and Rect among them, and a program that only
 *  wanted to load a plugin would find it could not say either. */
class MacBundle {
public:
  /** Not there for a plain file, or a folder that is not a bundle. */
  explicit MacBundle(const std::string& path) {
    const Calls& cf = calls();
    if (!cf.all) return;
    void* const url = cf.urlFromPath(nullptr, (const unsigned char*) path.c_str(),
                                     (long) path.size(), 1);
    if (!url) return;
    bundle_ = cf.create(nullptr, url);
    cf.release(url);
  }
  ~MacBundle() {
    if (bundle_) calls().release(bundle_);
  }
  MacBundle(const MacBundle&) = delete;
  MacBundle& operator=(const MacBundle&) = delete;

  /** A CFBundleRef. */
  void* ref() const { return bundle_; }

  /** The file to load, which Info.plist names: it is seldom called anything but
   *  what the folder is, until somebody renames the folder. Empty if there is
   *  none. */
  std::string binary() const {
    const Calls& cf = calls();
    void* const url = bundle_ ? cf.executable(bundle_) : nullptr;
    if (!url) return {};
    std::vector<unsigned char> path(4096, 0);
    const bool ok = cf.pathFromUrl(url, 1, path.data(), (long) path.size()) != 0;
    cf.release(url);
    return ok ? std::string((const char*) path.data()) : std::string();
  }

private:
  struct Calls {
    void* (*urlFromPath)(const void*, const unsigned char*, long, unsigned char) = nullptr;
    unsigned char (*pathFromUrl)(void*, unsigned char, unsigned char*, long) = nullptr;
    void* (*create)(const void*, void*) = nullptr;
    void* (*executable)(void*) = nullptr;
    void (*release)(const void*) = nullptr;
    bool all = false;
  };
  static const Calls& calls() {
    static const Calls found = [] {
      Calls cf;
      // Never given back: everything on a Mac has it open already.
      void* const lib = dlopen(
          "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
      if (!lib) return cf;
      const auto find = [&](auto& call, const char* name) {
        call = (std::remove_reference_t<decltype(call)>) libSymbol(lib, name);
        return call != nullptr;
      };
      cf.all = find(cf.urlFromPath, "CFURLCreateFromFileSystemRepresentation") &&
               find(cf.pathFromUrl, "CFURLGetFileSystemRepresentation") &&
               find(cf.create, "CFBundleCreate") &&
               find(cf.executable, "CFBundleCopyExecutableURL") && find(cf.release, "CFRelease");
      return cf;
    }();
    return found;
  }
  void* bundle_ = nullptr;
};
#endif

/** A string a plugin wrote into a fixed-size array of its own: up to its
 *  terminator, or the array's end if it has none. A plugin that copies a
 *  string as long as the array -- strncpy does -- leaves no terminator, and
 *  read to the first zero byte a CLAP parameter's name ran on into its
 *  module, and a VST3 class's name, PClassInfo's last field, off the end of
 *  the struct into the host's stack. */
template <size_t N>
inline std::string fixedString(const char (&field)[N]) {
  return std::string(field, (size_t) (std::find(field, field + N, '\0') - field));
}

/** The most of each thing a plugin may say it has. A count is the plugin's
 *  word as much as a string is: one read from a field it never set says
 *  four billion, and the host reserved a HostedParam for each -- loadPlugin()
 *  threw std::bad_alloc -- or called a plugin's getClassInfo two billion
 *  times in a scan. Past these, a plugin is taken to have this many and is
 *  asked about no more: four thousand plugins in one file (LADSPA's bound
 *  already), a million parameters, sixty-five thousand presets. */
constexpr uint32_t kMaxPluginsPerFile = 4096;
constexpr uint32_t kMaxParameters = 1u << 20;
constexpr uint32_t kMaxPresets = 1u << 16;
/** A plugin's count, held to `limit`, and never below zero. */
template <typename Count>
inline uint32_t heldCount(Count reported, uint32_t limit) {
  if (!(reported > 0)) return 0;
  return (uint64_t) reported < limit ? (uint32_t) reported : limit;
}

/** The name this host gives plugins, and the lock it is read under. Made
 *  once and never destroyed, for the reason clapEntryLock() is. */
inline std::mutex& hostNameLock() {
  static std::mutex* lock = new std::mutex;
  return *lock;
}
inline std::string& hostNameStorage() {
  static auto* name = new std::string("Sonore Host");
  return *name;
}
} // namespace detail

/** [main-thread] The name a hosted plugin is told this host goes by: what a
 *  CLAP plugin reads in clap_host.name and a VST3 plugin asks its
 *  IHostApplication for. "Sonore Host" until an application says otherwise
 *  -- its own name is the useful answer, since plugins keep workarounds per
 *  host and show the name in their about boxes. A plugin loaded afterwards
 *  hears the new one; one already loaded keeps the name it was given. */
inline void setHostName(const std::string& utf8Name) {
  std::lock_guard<std::mutex> guard(detail::hostNameLock());
  detail::hostNameStorage() = utf8Name.empty() ? std::string("Sonore Host") : utf8Name;
}
/** [any thread] The name setHostName() last gave, or "Sonore Host". A copy,
 *  read under the lock. */
inline std::string hostName() {
  std::lock_guard<std::mutex> guard(detail::hostNameLock());
  return detail::hostNameStorage();
}

/** How serious a hosted plugin says its message is. */
enum class PluginLogLevel {
  kDebug,
  kInfo,
  kWarning,
  kError,
  kFatal,
  kHostMisbehaving,  ///< The plugin says THIS side broke the format's rules.
  kPluginMisbehaving ///< Something between the two says the plugin did.
};
/** What setPluginLog() is given: the plugin's id (PluginDescription::id), and
 *  its text, UTF-8, which lasts as long as the call. Any thread, the audio
 *  thread included: do no more there than the plugin's author would have. */
using PluginLogHandler = void (*)(void* context, const char* pluginId, PluginLogLevel level,
                                  const char* message);

namespace detail {
struct PluginLogTarget {
  PluginLogHandler handler;
  void* context;
};
/** The one in use, or null. What it points at is never freed: a plugin on
 *  another thread may be in the middle of a message. */
inline std::atomic<const PluginLogTarget*>& pluginLogTarget() {
  static std::atomic<const PluginLogTarget*> target{nullptr};
  return target;
}
} // namespace detail

/** [main-thread] Where hosted plugins' log messages go. Until an application
 *  says so a plugin is not offered a log, and does what it does without one,
 *  usually stderr; one asks as it loads, so say it first. Null takes it back.
 *  CLAP's log extension, and LV2's, which is always offered (a plugin may
 *  require it) and goes to stderr until then. The other formats have none. */
inline void setPluginLog(PluginLogHandler handler, void* context = nullptr) {
  static auto* kept = new std::vector<std::unique_ptr<detail::PluginLogTarget>>;
  const detail::PluginLogTarget* use = nullptr;
  if (handler) {
    for (const auto& t : *kept)
      if (t->handler == handler && t->context == context) use = t.get();
    if (!use) {
      kept->push_back(std::unique_ptr<detail::PluginLogTarget>(new detail::PluginLogTarget{handler, context}));
      use = kept->back().get();
    }
  }
  detail::pluginLogTarget().store(use, std::memory_order_release);
}

// ── What a scan finds ────────────────────────────────────────────────────────

/** One plugin, described without loading it.
 *
 *  A scan may find several plugins inside one file (CLAP's factory returns a
 *  list), so `path` alone does not identify anything. The pair (path, id) does,
 *  and that pair is what a host should store in its own session. */
struct PluginDescription {
  std::string path;   ///< The file or bundle on disk, UTF-8, as the scan found it.
  std::string format; ///< "CLAP", "VST3", "LV2", "LADSPA" or "AU": what loadPlugin() dispatches on.
  /** The plugin's own id within that file: CLAP's descriptor id, a VST3
   *  class id as text, an LV2 plugin URI, a LADSPA unique id in decimal, or
   *  an AU's "type:subtype:manufacturer". */
  std::string id;
  std::string name;    ///< The name to show a user, UTF-8.
  std::string vendor;  ///< Who made it; empty when the format or the plugin does not say.
  std::string version; ///< The plugin's version as text; empty when not given.
  std::string features; ///< The format's own category words, semicolon separated.
  bool isInstrument = false; ///< True when its categories say it is an instrument.
};

/** The plugin of `among` -- a scan's, or PluginCache::plugins() -- that is the
 *  one `wanted` describes: the same id in the same format, and the same file if
 *  several have it. Null when it is not there.
 *
 *  For a session, which may be from another machine. What it says of a plugin
 *  names a file, and that file is not to be loaded for being named: this one is
 *  one the scan found. */
inline const PluginDescription* findPlugin(const std::vector<PluginDescription>& among,
                                           const PluginDescription& wanted) {
  const PluginDescription* best = nullptr;
  for (const PluginDescription& d : among) {
    if (d.format != wanted.format || d.id != wanted.id) continue;
    if (d.path == wanted.path) return &d;
    if (!best) best = &d;
  }
  return best;
}

/** One parameter of a loaded plugin. */
struct HostedParam {
  /** The plugin's own handle for this parameter -- CLAP's clap_id, VST3's
   *  ParamID. Both are a 32-bit value the plugin chose; a host stores it and
   *  hands it back. Kept as a plain integer so talking about a VST3 parameter
   *  does not require CLAP's headers, or the other way round.
   *
   *  LV2's is the port's index, which the next version of the plugin may
   *  change: what is stored for one, an automation lane say, is `symbol`. */
  uint32_t id = 0;
  std::string name;   ///< The name the plugin gives it, UTF-8.
  /** The group the plugin has it in, "Filter" or "Part 1/Filter"; empty for
   *  none. CLAP's module, VST3's units, an AU's clump. */
  std::string module;
  double minValue = 0.0;     ///< The lowest PLAIN value, in the parameter's own units.
  double maxValue = 1.0;     ///< The highest PLAIN value.
  double defaultValue = 0.0; ///< The PLAIN value the plugin starts at.
  bool stepped = false; ///< True for a parameter that takes whole steps only: a switch, a choice.
  /** A meter: the plugin moves it and nobody else can. Read it with
   *  parameterValue(). It is never reported by drainParameterEdits(), which
   *  would have it recorded as if somebody had turned it -- but that call is
   *  where a VST3's own controller is handed the newest reading, so a host
   *  that draws meters drains first, as it does on every tick anyway. */
  bool readOnly = false;
  /** Whether the plugin lets a host automate it: false for what is not to be
   *  offered as an automation lane, and for every meter. The user may still
   *  turn it, and setParameterValue() sets it as any other. CLAP and VST3 say
   *  so outright; an AU says that changing it while it plays glitches, an LV2
   *  port that it is not for modulation (pprops:notAutomatic). */
  bool automatable = true;
  /** One the plugin asks a host not to show: a CLAP or LV2 one, kept in the
   *  list because it is still there to be set. A VST3's are not listed. */
  bool hidden = false;
  /** LV2: the port's lv2:symbol, which stays the control's in every version of
   *  the plugin. Empty for the other formats, whose `id` does. */
  std::string symbol;
};

namespace detail {

/** A parameter's position, given the plugin's id for it.
 *
 *  Ids need not be 0..n-1, nor in declaration order, and the lookup runs once
 *  per event a plugin reports -- on the audio thread, for CLAP. Scanning the
 *  list made one event cost the parameter count, so a preset load reporting
 *  every one of 4000 parameters was millions of comparisons in one block.
 *  Hashed once when the list is read, at most half full so every probe run is
 *  short and ends; a lookup after that costs the same at any size. */
class ParamIdIndex {
public:
  /** Index `params` by id, replacing whatever was indexed before. Allocates:
   *  call it where the list is read, not on the audio thread. */
  void build(const std::vector<HostedParam>& params) {
    size_t size = 16;
    while (size < params.size() * 2) size <<= 1;
    slots_.assign(size, Slot{0, -1});
    mask_ = (uint32_t) (size - 1);
    for (size_t i = 0; i < params.size(); ++i) {
      const uint32_t id = params[i].id;
      uint32_t s = mix(id) & mask_;
      while (slots_[s].index >= 0 && slots_[s].id != id) s = (s + 1) & mask_;
      // An id declared twice keeps its first parameter, as scanning found.
      if (slots_[s].index < 0) slots_[s] = Slot{id, (int) i};
    }
  }

  /** -1 for an id the list does not hold, or before build(). */
  int find(uint32_t id) const {
    if (slots_.empty()) return -1;
    for (uint32_t s = mix(id) & mask_;; s = (s + 1) & mask_) {
      const Slot& slot = slots_[s];
      if (slot.index < 0) return -1;
      if (slot.id == id) return slot.index;
    }
  }

private:
  /** Murmur3's finaliser: ids a plugin numbered in steps, or by some hash of
   *  its own, still spread over the table. */
  static uint32_t mix(uint32_t h) {
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;
    return h;
  }

  /** The plugin's id and its position in the list; an index below zero is an
   *  empty slot, where a probe for an id that is not there stops. */
  struct Slot {
    uint32_t id;
    int index;
  };
  std::vector<Slot> slots_;
  uint32_t mask_ = 0;
};

} // namespace detail

// ── The loop an editor lives on, on Linux ────────────────────────────────────

#if defined(__linux__)
/**
 * What a plugin's editor asked to be called about: sockets, and the time.
 *
 * X11 delivers nothing by itself. An editor has a socket the server writes to
 * and needs somebody to notice, and needs the time told to it to move at all
 * while the mouse is still. CLAP asks for the two as extensions and VST3 as one
 * interface; what they mean is the same, so it is here once. A plugin offered
 * neither says it has no editor, and is right to.
 *
 * Driven from idleEditor(), which the caller runs from its own loop anyway.
 *
 * [main-thread], all of it.
 */
class EditorLoop {
public:
  /** `events` is poll()'s, both ways. */
  void watch(const void* owner, int fd, short events, std::function<void(short)> call) {
    entries_.push_back({nextId_++, owner, fd, events, std::move(call), 0.0, 0.0});
  }
  /** Returns the id to give it back by. */
  uint32_t every(const void* owner, double milliseconds, std::function<void()> call) {
    // A plugin may ask for 0. Often is what it means, and not a busy loop.
    if (!(milliseconds >= 1.0)) milliseconds = 1.0;
    entries_.push_back({nextId_, owner, -1, 0, [call = std::move(call)](short) { call(); },
                        milliseconds, now() + milliseconds});
    return nextId_++;
  }
  bool setEvents(int fd, short events) {
    for (Entry& e : entries_)
      if (e.fd == fd) return e.events = events, true;
    return false;
  }
  bool unwatchSocket(int fd) {
    return drop([&](const Entry& e) { return e.fd >= 0 && e.fd == fd; });
  }
  bool unwatchSocket(const void* owner) {
    return drop([&](const Entry& e) { return e.fd >= 0 && e.owner == owner; });
  }
  bool stopTimer(uint32_t id) {
    return drop([&](const Entry& e) { return e.fd < 0 && e.id == id; });
  }
  bool stopTimer(const void* owner) {
    return drop([&](const Entry& e) { return e.fd < 0 && e.owner == owner; });
  }
  void clear() {
    std::vector<Entry> going;
    going.swap(entries_);
  }

  /** Calls whoever is due. Never waits. */
  void run() {
    // By id, and looked up again each time: a callback may well give something
    // back, its own entry included, and add another.
    std::vector<uint32_t> ids;
    for (const Entry& e : entries_) ids.push_back(e.id);
    for (const uint32_t id : ids) {
      Entry* e = find(id);
      if (!e) continue;
      short what = 0;
      if (e->fd >= 0) {
        pollfd p{e->fd, e->events, 0};
        if (::poll(&p, 1, 0) <= 0 || (p.revents & POLLNVAL) != 0) continue;
        what = p.revents;
      } else {
        const double t = now();
        if (t < e->due) continue;
        // From now rather than from when it was due: a caller that was away for
        // a second owes the plugin one call, not thirty.
        e->due = t + e->period;
      }
      const auto call = e->call; // a copy, since the entry may go while it runs
      call(what);
    }
  }

private:
  struct Entry {
    uint32_t id;
    const void* owner;
    int fd; // -1 for a timer
    short events;
    std::function<void(short)> call;
    double period, due;
  };
  static double now() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
  }
  Entry* find(uint32_t id) {
    for (Entry& e : entries_)
      if (e.id == id) return &e;
    return nullptr;
  }
  template <typename Which>
  bool drop(Which which) {
    // Out of the list before any of them is let go of. What is called may be all
    // that keeps the plugin's object there, and one that goes gives back what
    // else it asked for: in here again, in a list that was half way through.
    std::vector<Entry> going;
    for (size_t i = 0; i < entries_.size();) {
      if (which(entries_[i])) {
        going.push_back(std::move(entries_[i]));
        entries_.erase(entries_.begin() + (std::ptrdiff_t) i);
      } else {
        ++i;
      }
    }
    return !going.empty();
  }
  std::vector<Entry> entries_;
  uint32_t nextId_ = 1;
};
#endif

// ── A loaded plugin ──────────────────────────────────────────────────────────

/** Something the plugin did to one of its own parameters, on its way to the
 *  host.
 *
 *  Automation is not a one-way street. A host that only ever WRITES parameters
 *  records nothing when the user turns a knob on the plugin's own face, and
 *  shows stale values in its generic editor after a preset loads. The gesture
 *  marks matter as much as the values: they are what lets a host fold a whole
 *  mouse drag into one undo step, and what tells it to stop playing automation
 *  back over a knob the user is currently holding. */
struct ParamEdit {
  /** What happened. */
  enum class Kind {
    kValue,        ///< The parameter moved to `value`.
    kGestureBegin, ///< The user took hold of it: what follows is one gesture.
    kGestureEnd    ///< The user let go.
  };
  Kind kind = Kind::kValue; ///< Which of the three this is.
  /** Index into the plugin's parameter list, not the format's own id. */
  int index = -1;
  /** Plain value, in the parameter's own units. Unset for gesture marks. */
  double value = 0.0;
};

namespace detail {
/** The values of parameter `index`, or of all: older than what it was set to. */
inline void dropValues(std::vector<ParamEdit>& edits, int index = -1) {
  edits.erase(std::remove_if(edits.begin(), edits.end(),
                             [index](const ParamEdit& e) {
                               return e.kind == ParamEdit::Kind::kValue && (index < 0 || e.index == index);
                             }),
              edits.end());
}
} // namespace detail

/** A setting of a plugin's that is not a parameter: the file a sampler plays,
 *  a line of text, a number no automation lane is meant for. LV2's
 *  patch:writable and patch:readable, which travel as messages and not
 *  through a control port; the other formats have no such thing. */
struct HostedProperty {
  /** What its value is. The last three are HostedPropertyValue::text. */
  enum class Type {
    kBool,   ///< Off or on: 0 or 1.
    kInt,    ///< A 32-bit whole number.
    kLong,   ///< A 64-bit one; past 2^53 a double rounds it.
    kFloat,  ///< A float.
    kDouble, ///< A double.
    kText,   ///< Text, in UTF-8.
    kPath,   ///< The full path of a file, in UTF-8.
    kUri     ///< A URI.
  };
  std::string uri;         ///< What the plugin knows it by, the same in every session.
  std::string name;        ///< What to call it in front of a user.
  std::string description; ///< What it does, where the plugin says.
  Type type = Type::kFloat; ///< Which of the above.
  bool readOnly = false;   ///< The plugin changes it, and nobody else.
  bool hasMin = false;     ///< Is there a `minValue`?
  bool hasMax = false;     ///< Is there a `maxValue`?
  double minValue = 0.0;   ///< The lowest value of a number, if hasMin.
  double maxValue = 0.0;   ///< The highest, if hasMax.
};

/** The value of a HostedProperty: `number` or `text`, by its type. */
struct HostedPropertyValue {
  double number = 0.0; ///< The value of a number, or 0 and 1 of a switch.
  std::string text;    ///< The value of a text, a path or a URI.
};

/** One of a plugin's audio connections: its main input, a sidechain, a drum on
 *  an output of its own. See HostedPlugin::buses(). */
struct HostedBus {
  std::string name;      ///< What the plugin calls it, in UTF-8; may be empty.
  uint32_t channels = 0; ///< How wide it is.
};

/**
 * One instantiated plugin, driven the way a host drives one.
 *
 * The object owns the module it came from, so it stays valid for as long as it
 * is held and unloads cleanly when it is not. Copying is disabled for the same
 * reason: two owners of one plugin instance is a double destroy.
 *
 * The interface is what the two formats have in COMMON, which is nearly
 * everything a host actually does: prepare, process, read and write
 * parameters, save and restore state, ask how late the output is. Where they
 * genuinely differ -- CLAP delivers MIDI as events, VST3 splits it between
 * typed events and hidden parameters -- the difference is absorbed by the
 * implementation rather than pushed onto the caller.
 */
class HostedPlugin {
public:
  /** For a format's own class. A host gets its plugins from loadPlugin(),
   *  as a std::unique_ptr that owns them. */
  HostedPlugin() = default;
  HostedPlugin(const HostedPlugin&) = delete;            ///< Not copyable: one instance, one owner.
  HostedPlugin& operator=(const HostedPlugin&) = delete; ///< Not copyable: one instance, one owner.
  /** [main-thread, audio stopped] Releases the plugin, closes its editor,
   *  destroys the instance and closes its library, in that order. */
  virtual ~HostedPlugin() = default;

  /** The description it was loaded from, as the caller passed it to
   *  loadPlugin(). Lives as long as the plugin. */
  virtual const PluginDescription& description() const = 0;
  /** True while an instance exists. loadPlugin() returns null rather than an
   *  invalid plugin, so anything it handed back answers true. */
  virtual bool isValid() const = 0;

  /** [main-thread, audio stopped] Allocate for this rate, the LARGEST block
   *  process() will be given, and this many channels. A CLAP or VST3 plugin
   *  is asked for a layout that wide on its main buses, in the channel order
   *  of rolesFromMask(); one that has none keeps its own, and process() fits
   *  the caller's channels to it. buses() says which it is. */
  virtual bool prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels = 2) = 0;
  /** [main-thread, audio stopped] The reverse of prepare(); harmless twice. */
  virtual void release() = 0;
  /** Clear tails, voices and filter state. With audio stopped, or from the
   *  thread that calls process() -- never beside a process() call. A format
   *  whose reset belongs to the audio thread (CLAP) applies it at the start
   *  of the next process() call.
   *
   *  LV2 and LADSPA have none. There it is the plugin's own deactivate() and
   *  activate(): inside the next process() call that finds no saveState(),
   *  loadState() or work of the plugin's worker under way (LV2), or here
   *  (LADSPA). Neither format says that activate() is fit for the audio
   *  thread, and some plugins allocate in it: a host that must not risk
   *  that resets these with audio stopped. */
  virtual void reset() = 0;
  /** [audio-thread] One block of at most the maxBlockSize given to prepare().
   *  A longer block, or one before prepare(), is not processed: `io` is left
   *  as it came in and `midi` is not delivered, note-offs included. Split it
   *  instead -- PluginGraph does, in slices with their events -- because
   *  growing a buffer here would be an allocation on the audio thread. A
   *  CLAP plugin is started here, on the first block, and one that refuses
   *  to start is not processed either, and is asked again next block. Nor
   *  is an LV2 plugin during a loadState() on another thread: its format
   *  gives a state restore the instance to itself.
   *
   *  `midi`'s SysEx goes with its short messages, except to a CLAP plugin
   *  whose notes are CLAP's own events, which has no place for either a
   *  controller or a dump. */
  virtual void process(AudioBlock<float>& io, const MidiBuffer* midi = nullptr) = 0;

  // ── Buses besides the main one ────────────────────────────────────────────
  //
  // A compressor's sidechain, a drum machine's outputs. process() carries the
  // main bus each way; these carry the others.

  /** [main-thread] The plugin's audio buses in one direction, the main one
   *  first: what feedBus() and busOutput() number. prepare() may change how
   *  wide they are, and which there are, for a plugin that asked for a
   *  restart: release(), look at them again, setBusActive(), and prepare(). */
  virtual std::vector<HostedBus> buses(bool input) const {
    (void) input;
    return {};
  }
  /** [main-thread] Say that a bus other than the main one is going to be used,
   *  or no longer is. It holds from the next prepare() on.
   *
   *  None is used to begin with, and a plugin is told so where its format has
   *  a way. That matters: a compressor that hears its sidechain is connected
   *  listens to it, and with nothing there it does not compress.
   *
   *  False when there is no such bus. */
  bool setBusActive(bool input, uint32_t bus, bool active) {
    if (bus == 0 || bus >= buses(input).size()) return false;
    std::vector<char>& wanted = wantedBuses_[input ? 0 : 1];
    if (wanted.size() <= bus) wanted.resize((size_t) bus + 1, 0);
    if ((wanted[bus] != 0) != active) readyFor_ = 0;
    wanted[bus] = active ? 1 : 0;
    return true;
  }
  /** [audio-thread] Audio for one of the other inputs, for the NEXT process()
   *  call and that one only: a bus not fed again is silent again. It is
   *  copied. One channel is heard on every channel of the bus, two are
   *  averaged into a mono one, and where `audio` is shorter than the block the
   *  rest is silence.
   *
   *  False, and nothing kept, unless setBusActive() came before prepare(). */
  bool feedBus(uint32_t bus, const AudioBlock<float>& audio);
  /** [audio-thread] What the last process() put out on one of the other
   *  outputs, as wide as the plugin has it; good until the next process().
   *  Empty when that block was not processed, and unless setBusActive() came
   *  before prepare(). */
  AudioBlock<float> busOutput(uint32_t bus) const;

  /** [audio-thread, or with audio stopped] Where the song is at the start of
   *  the NEXT process() call: tempo, position, signature, loop. Each format is
   *  told in its own way, and only of what the flags say is known. An Audio
   *  Unit cannot be told a tempo without a beat: with no `hasBeats` it hears
   *  the beats counted on while it plays. LADSPA has no way to be told.
   *
   *  Call it before every block. A block with no call of its own carries on
   *  from the last one at that tempo, so a song that neither jumps nor changes
   *  can be given once; the end of a loop is a jump, and yours to give. Never
   *  called, a plugin is told nothing -- except a VST3 one, which hears that
   *  it is playing at 120 in 4/4, as it always did here. */
  void setTransport(const TransportInfo& transport) {
    transport_ = transport;
    transportdetail::complete(transport_);
    hasTransport_ = true;
  }

  // ── Automation ────────────────────────────────────────────────────────────

  /** [main-thread] Room for this many calls of automate() before each block:
   *  none to begin with, 65,536 at the most. It holds from the next prepare()
   *  on, which is where the memory is taken. */
  void setAutomationRoom(uint32_t points) {
    points = points < 65536u ? points : 65536u;
    if (points != movesWanted_) readyFor_ = 0;
    movesWanted_ = points;
  }
  /** [any thread, once prepared] Will automate() take this parameter? Not one
   *  out of range, nor a meter, and none without setAutomationRoom(). */
  bool acceptsAutomation(int index) const {
    return movesRoom_ > 0 && index >= 0 && (size_t) index < spans_.size() && spans_[(size_t) index].open;
  }
  /** [audio-thread] Move a parameter within the NEXT process() call: to
   *  `normalised`, 0 to 1 of its range (see toNormalised()), from sample
   *  `frame` of that block on. A step and not a ramp: a curve is as many
   *  points as it takes. In any order; the later of two for one sample
   *  counts, and one past the block's end is on its last sample.
   *
   *  CLAP and VST3 plugins are told the sample, and it is theirs to go by it
   *  or not. The other formats have no such thing, or, as Audio Units do, one
   *  that few plugins heed: there the block is run in parts, each from one
   *  move to the next, and all of them are on their sample. It is a run more
   *  for each sample something moves on, so a curve of a point per sample
   *  costs a run per sample.
   *
   *  It is not heard back from drainParameterEdits(). A VST3 plugin's window
   *  and parameterValue() follow at the next call of that.
   *
   *  False, and nothing kept, unless acceptsAutomation(), for a number that is
   *  none, and with the room used up. */
  bool automate(int index, double normalised, uint32_t frame) {
    if (!acceptsAutomation(index) || !(normalised == normalised)) return false;
    Move move;
    move.frame = frame;
    move.index = index;
    move.value = normalised < 0.0 ? 0.0 : (normalised > 1.0 ? 1.0 : normalised);
    size_t at = moves_.size();
    while (at > 0 && moves_[at - 1].frame > frame) --at;
    for (size_t same = at; same > 0 && moves_[same - 1].frame == frame; --same)
      if (moves_[same - 1].index == index) {
        moves_[same - 1].value = move.value;
        return true;
      }
    if (moves_.size() >= movesRoom_) return false;
    moves_.insert(moves_.begin() + (ptrdiff_t) at, move);
    return true;
  }
  /** [main-thread] A plain value, in the parameter's own units, as automate()
   *  takes it: 0 to 1. A VST3 plugin is asked, as it may have a curve of its
   *  own; for the rest it is where the value lies between minValue and
   *  maxValue. */
  virtual double toNormalised(int index, double plain) const {
    if (index < 0 || index >= numParameters()) return 0.0;
    const HostedParam& p = parameter(index);
    if (!(p.maxValue > p.minValue)) return 0.0;
    const double n = (plain - p.minValue) / (p.maxValue - p.minValue);
    return n >= 0.0 ? (n > 1.0 ? 1.0 : n) : 0.0; // and 0 for one that is no number
  }
  /** [main-thread] The other way about: what parameterValue() would say. */
  virtual double fromNormalised(int index, double normalised) const {
    if (index < 0 || index >= numParameters()) return 0.0;
    const HostedParam& p = parameter(index);
    return Span{p.id, p.minValue, p.maxValue, p.stepped, true}.plain(normalised);
  }

  /** [main-thread] Say that what follows is rendered faster than it plays --
   *  an export, a bounce -- or that it plays again. It holds from the next
   *  prepare() on.
   *
   *  Told, a plugin may take the time for its best quality, and one that reads
   *  from disk waits for the disk instead of leaving a hole. Each format has a
   *  way to say it but LADSPA. A CLAP plugin that can only run in real time, one
   *  in front of a piece of hardware, is not told. */
  void setOffline(bool offline) {
    if (offline != offline_) readyFor_ = 0;
    offline_ = offline;
  }
  /** What setOffline() was last given; false to begin with. */
  bool isOffline() const { return offline_; }

  /** [main-thread] The track the plugin is on: its name and colour, and for
   *  CLAP its channels and whether it is a return, a bus or the master. Call
   *  it once the plugin is loaded, and again when any of it changes, with all
   *  of it: a colour left out is one the track has no more.
   *
   *  A plugin shows it in its own window, or starts out as a return track
   *  wants it. False when it has no way to be told: CLAP, VST3 and Audio Units
   *  have one, for the plugins that ask, and LV2 and LADSPA have none. An
   *  Audio Unit is told the name alone. */
  virtual bool setTrackInfo(const TrackInfo& track) {
    (void) track;
    return false;
  }

  /** [main-thread] How late the output is, in samples at the prepared rate:
   *  what a host delays its other paths by. 0 when the plugin reports none.
   *  It can change after a restart request; see takeRestartRequest(). */
  virtual uint32_t latencySamples() const = 0;
  /** [main-thread] True once since the plugin asked to be restarted -- CLAP's
   *  request_restart or latency.changed, VST3's restartComponent with
   *  kLatencyChanged -- which is how a plugin whose latency moved gets it
   *  applied: the host prepares it again. What it says of its latency from
   *  inside prepare() or release() is no request: latencySamples() has it
   *  after prepare(). A format with no such request answers false, and a
   *  graph still notices the latency itself moving. */
  virtual bool takeRestartRequest() { return false; }
  /** [main-thread] True once since the plugin said its state changed in a way
   *  no parameter shows -- a sampler loaded a file through its own browser --
   *  which is the host's cue to mark the session unsaved. CLAP's
   *  state.mark_dirty, VST3's IComponentHandler2::setDirty, LV2's
   *  state:StateChanged; a format that cannot say so answers false. */
  virtual bool takeStateDirty() { return false; }
  /** [main-thread] True once since the plugin said its parameters read
   *  differently: a macro knob renamed for what it now drives, a value shown
   *  in other units, or a VST3 plugin's presets under other names. parameter()
   *  answers with the new names from this call on, at the same indices, and
   *  parameterText() is worth asking again. True too after the list itself
   *  was read again, by prepare() or a state: then
   *  start over from numParameters(). A list that changed while the plugin
   *  runs asks for a restart instead, through takeRestartRequest(), and is
   *  read by the prepare() that follows. CLAP's rescan, VST3's
   *  kParamTitlesChanged and an AU's ParameterInfo; LV2 and LADSPA describe
   *  their ports once, but a range that is a fraction of the sample rate is
   *  another one after prepare() at another rate. */
  virtual bool takeParameterInfoChanged() { return false; }
  /** [main-thread] How long the plugin keeps sounding after its input stops,
   *  in samples: CLAP's tail extension, VST3's getTailSamples(). 0 when the
   *  format has no way to say (LV2, LADSPA) or the plugin reports none. From
   *  0x7FFFFFFF up it never stops: a frozen reverb, an oscillator. Asked each
   *  time, so it is the tail as it is now. */
  virtual uint32_t tailSamples() const = 0;
  /** True when the plugin takes the notes of `midi`: a CLAP note port (one
   *  that speaks only CLAP's own note events is handed the note-ons and
   *  note-offs, and nothing else), a VST3 event input, an LV2 atom input.
   *  False is not the whole story: a VST3 plugin's MIDI-mapped controllers
   *  reach its parameters either way, with or without an event input. */
  virtual bool acceptsMidi() const = 0;
  /** False for a plugin with no audio input, an instrument or a generator:
   *  what comes in through `io` is not heard. */
  virtual bool hasAudioInput() const = 0;

  /** How many parameters the host lists; an index runs 0 to this minus one.
   *  Not listed: VST3's hidden parameters, and an LV2 plugin's enabled and
   *  freewheel ports, which are the host's machinery. */
  virtual int numParameters() const = 0;
  /** The parameter at `index`, which must be in range: it is not checked.
   *  The reference lasts until the list is rebuilt: by a CLAP plugin that
   *  rescans all of its parameters while released, or by a LADSPA one
   *  prepared at a new rate. */
  virtual const HostedParam& parameter(int index) const = 0;
  /** [main-thread] The current value, PLAIN, in the parameter's own units
   *  between its minValue and maxValue: what it was last set to, from that
   *  moment on, whether or not the plugin has run since. 0 for an index out of
   *  range. */
  virtual double parameterValue(int index) const = 0;
  /** [main-thread] Set a parameter to a PLAIN value, in its own units. CLAP
   *  and VST3 keep it for the next process() call, the newest value of each
   *  parameter (for CLAP it may also be called from the audio thread); LV2
   *  and LADSPA plugins read it at their next block. One outside the range is
   *  held to it. False for a NaN, a meter and an index out of range. */
  virtual bool setParameterValue(int index, double value) = 0;
  /** [main-thread] How the plugin would print `value`, a plain value of this
   *  parameter: "-6.0 dB", "2.30 kHz", "On". CLAP and VST3 ask the plugin;
   *  LV2 and LADSPA build it from what the port declares. Empty when the
   *  plugin has no text for it or the index is out of range. */
  virtual std::string parameterText(int index, double value) const = 0;

  /** [main-thread] Write everything the plugin needs to come back as it is
   *  into `out`, which is cleared first. Give the bytes back to loadState()
   *  of the same plugin: for VST3 (with a controller state), LV2 and LADSPA
   *  they are framed in this host's own layout. A parameter set before this
   *  is in it, heard by the plugin or not yet: for CLAP and VST3 the call
   *  waits for the next block to take it, or, when none comes for a tenth of
   *  a second, gives it to the plugin itself. A VST3 plugin that is not
   *  prepared is, for as long as that takes. With nothing waiting it does not
   *  wait. False when the plugin keeps no state or refused to save it. */
  virtual bool saveState(std::vector<uint8_t>& out) const = 0;
  /** [main-thread] Restore what saveState() wrote, `size` bytes at `data`;
   *  nothing is kept once this returns. False for a blob the plugin or this
   *  host rejects; LV2 and LADSPA then apply none of it. A parameter set
   *  before this is replaced with the rest, or kept if the state is refused:
   *  for CLAP and VST3 the plugin is given it first, which waits as
   *  saveState() does. */
  virtual bool loadState(const uint8_t* data, size_t size) = 0;
  /** [main-thread] loadState() of what was read from the preset file `path`,
   *  a full UTF-8 path. A VST3 plugin that asks is told which file it is, and
   *  can find the samples that were sent with it; elsewhere it is loadState().
   *  loadPresetFile() (plugin_cache.h) calls this. */
  virtual bool loadPresetState(const uint8_t* data, size_t size, const std::string& path) {
    (void) path;
    return loadState(data, size);
  }

  /** What the plugin EMITTED during the last process() call.
   *
   *  An arpeggiator's product is not audio, it is notes, and a host that drops
   *  them has hosted the plugin without using it. Cleared and refilled every
   *  block, so a caller reads it straight after process() or not at all. */
  virtual const MidiBuffer& producedMidi() const = 0;

  /** Bypass the plugin, using whatever the format calls it.
   *
   *  Every format has one and no two spell it alike: CLAP flags a parameter
   *  CLAP_PARAM_IS_BYPASS, VST3 flags one kIsBypass, and LV2 designates a
   *  control port lv2:enabled whose sense is INVERTED -- enabled 0 is
   *  bypassed. An application hosting a rack needs to switch one off without
   *  knowing which of those it has.
   *
   *  Returns false when the plugin exposes none, which is legal: an
   *  instrument has no dry signal to pass through, so bypassing it means
   *  nothing. A caller that gets false should route around the plugin itself,
   *  which PluginGraph::setBypassed() does for any plugin, rather than assume
   *  it worked. */
  virtual bool setBypassed(bool bypassed) = 0;
  /** [main-thread] True when the plugin's own bypass is on. False when it is
   *  off or the plugin has none (see hasBypass()). */
  virtual bool isBypassed() const = 0;
  /** Does this plugin have a bypass of its own at all? */
  virtual bool hasBypass() const = 0;

  /** The plugin's own factory presets.
   *
   *  Three formats, three completely different mechanisms. CLAP publishes them
   *  through a preset-discovery FACTORY at the entry level, which a host has
   *  to crawl before it knows one exists. VST3 hangs a program list off a unit
   *  and selects with a parameter flagged kIsProgramChange. LV2 writes
   *  pset:Preset into the bundle's Turtle, so finding out what a plugin ships
   *  with means reading RDF.
   *
   *  A caller wanting to show a preset menu should not have to know which of
   *  those it is holding. Zero is a normal answer, not a failure. */
  virtual int numPresets() const = 0;
  /** The name of preset `index`, 0 to numPresets() minus one; empty out of
   *  range. */
  virtual std::string presetName(int index) const = 0;
  /** [main-thread] Recall preset `index`. False out of range, or when the
   *  plugin refuses or has no way to load one. What was set before it is
   *  under it, and what the preset says nothing of, as a bypass, stays: for
   *  that a change still waiting is waited for as in saveState(). Not every format reports the
   *  values that moved, so a caller showing them reads them again with
   *  parameterValue(). */
  virtual bool loadPreset(int index) = 0;
  /** [main-thread] The preset the plugin is on, 0 to numPresets() minus one:
   *  the one chosen last, here or in its own window, whatever has been turned
   *  since. -1 when it is on none of these or has not said. A menu asks as it
   *  is drawn; there is no call for a change.
   *
   *  VST3 and Audio Units are asked. A CLAP plugin says so itself, and an LV2
   *  one never does: it is on the one loadPreset() gave it, until a state is
   *  loaded. */
  virtual int currentPreset() const { return -1; }
  /** [main-thread] What that preset is called, and what one of the user's own
   *  is, which has no index here: a CLAP plugin's goes by its file's name, an
   *  Audio Unit's by the name it gives. Empty when there is nothing to say. */
  virtual std::string currentPresetName() const { return presetName(currentPreset()); }

  /** Take everything the plugin has said about its own parameters since the
   *  last call, and forget it.
   *
   *  Pull rather than callback, like producedMidi(): a host that is mid-block
   *  has nowhere safe to run someone else's code, and every other
   *  plugin-to-host channel here already works this way.
   *
   *  Appends; it does not clear the vector it is given. Returns how many it
   *  added, so a caller that only wants to know WHETHER anything moved does
   *  not have to diff a parameter list to find out. */
  virtual size_t drainParameterEdits(std::vector<ParamEdit>& out) = 0;

  /** How many settings the plugin has that are not parameters: LV2's
   *  patch:writable and patch:readable. 0 in the other formats, whose plugins
   *  ask for a file in their own window or not at all. */
  virtual int numProperties() const { return 0; }
  /** The setting at `index`, which must be in range: it is not checked. The
   *  list is the same for as long as the plugin is loaded. */
  virtual const HostedProperty& property(int index) const {
    static const HostedProperty none;
    (void) index;
    return none;
  }
  /** [main-thread] The value of setting `index`: what it was last set to here,
   *  or what the plugin has said since, as of the last drainPropertyChanges().
   *  0 and empty until either; a plugin is asked for them all by prepare(),
   *  and answers from its first block. */
  virtual HostedPropertyValue propertyValue(int index) const {
    (void) index;
    return HostedPropertyValue();
  }
  /** [main-thread] Set setting `index`. A number is held to its range. The
   *  plugin has it at its next block, after any set before it, and
   *  saveState() has it at once where the plugin keeps it under the same
   *  name. False out of range, for a read-only one, a number that is not one,
   *  text past 4000 bytes, or with more waiting than fits: then run a block. */
  virtual bool setPropertyValue(int index, const HostedPropertyValue& value) {
    (void) index;
    (void) value;
    return false;
  }
  /** [main-thread] The settings that changed other than by setPropertyValue()
   *  -- by the plugin itself, in its window, by loadState() -- since the last
   *  call: each index once, appended to `out`. Returns how many. Poll it
   *  beside drainParameterEdits(). */
  virtual size_t drainPropertyChanges(std::vector<int>& out) {
    (void) out;
    return 0;
  }

  /** The plugin's own face, embedded in a window the CALLER owns.
   *
   *  Embedded only, deliberately. A floating window would mean this host owns
   *  a second lifetime -- created where, closed by whom, destroyed in what
   *  order relative to the plugin -- for no gain a caller cannot get by
   *  making a window and passing it in. Every host worth naming embeds.
   *
   *  `parent` is the native handle for the platform: an HWND on Windows, an
   *  NSView* on macOS, an X11 Window on Linux. The caller keeps owning it and
   *  must not destroy it before closeEditor().
   *
   *  Zero-sized or absent is a normal answer: a plugin is allowed to have no
   *  editor, and a host that assumed otherwise would be a host that cannot
   *  load half of what exists. */
  virtual bool hasEditor() const = 0;
  /** [main-thread] Create the editor inside `parent` and show it. False when
   *  one is already open, `parent` is null, or the plugin has no editor for
   *  this platform's windows or refused to make one; nothing is left open
   *  then. */
  virtual bool openEditor(void* parent) = 0;
  /** [main-thread] Take the editor out of `parent` and destroy it. Harmless
   *  when none is open; the plugin's destructor calls it too. */
  virtual void closeEditor() = 0;
  /** Call regularly on the main thread while an editor is open.
   *
   *  LV2 needs it, and needs it badly: the format has no message loop of its
   *  own, so the bundle asks for ui:idleInterface and the host is what drives
   *  it. So does every editor on Linux, where X11 calls nobody: input and
   *  redrawing come from here, so call it 30 times a second or more. The rest
   *  run on the platform's own loop and this costs them nothing, which is why it is one call a caller can make blindly
   *  rather than a question it has to ask first.
   *
   *  It is also where an editor that went away by itself is found out -- a
   *  CLAP one that reported itself destroyed, an LV2 one whose idle() said
   *  it closed: it is cleaned up here, editorSize() answers false from then
   *  on, and openEditor() makes a new one. */
  virtual void idleEditor() = 0;
  /** The size the plugin wants, in pixels, only meaningful while open. An
   *  editor that resizes itself -- its corner dragged, its zoom changed -- is
   *  let (CLAP's request_resize, VST3's resizeView), and this is where the
   *  caller hears of it: it sizes its own window to follow. */
  virtual bool editorSize(uint32_t& width, uint32_t& height) const = 0;

  /** [main-thread] The caller's window was resized -- its corner dragged,
   *  the user's choice of size: ask the open editor to be `width` x `height`
   *  pixels. The plugin may refuse, or take the nearest size it can: true
   *  when it took a size, and editorSize() then answers which. An editor
   *  that cannot be resized answers false, and the caller keeps its window
   *  at editorSize(). Before this a host could only follow an editor's own
   *  resizing, never ask for one. */
  virtual bool setEditorSize(uint32_t width, uint32_t height) {
    (void) width;
    (void) height;
    return false;
  }

  /** Tell the plugin how many device pixels a logical one is worth here.
   *
   *  On a 150% display a plugin that is never told draws at the size it
   *  thinks it needs and gets a window a third too small, or the host scales
   *  the result and hands back something soft. Both formats have a way to say
   *  it and they disagree about who wins: CLAP lets a plugin REFUSE, meaning
   *  it handles DPI itself, and VST3 makes it a separate interface a view may
   *  simply not implement.
   *
   *  False means the plugin declined or has no way to be told, which is a
   *  normal answer and not a failure -- the caller then sizes its window from
   *  editorSize() as before. With no editor open the scale is kept, and the
   *  next one is told it as it opens. A CLAP editor on a Mac never is: its
   *  sizes are in points there, and CLAP says not to. */
  virtual bool setEditorScale(double scale) = 0;

protected:
  bool offline_ = false;
  /** A bus besides the main one, as process() sees it: where its channels are
   *  and, for an input, how much of the next block it has been given. */
  struct SideBus {
    std::vector<float*> channels;
    bool active = false, connected = false;
    uint32_t fed = 0;
  };
  bool busWanted(bool input, size_t bus) const {
    const std::vector<char>& wanted = wantedBuses_[input ? 0 : 1];
    return bus < wanted.size() && wanted[bus] != 0;
  }
  /** [main-thread, audio stopped] `count` buses, the main one included, whose
   *  channels the format then fills in. */
  void laySideBuses(bool input, size_t count, uint32_t maxBlock) {
    std::vector<SideBus>& side = side_[input ? 0 : 1];
    side.assign(count, SideBus());
    for (size_t b = 1; b < count; ++b) side[b].active = busWanted(input, b);
    sideMax_ = maxBlock;
    sideFrames_ = 0;
  }
  /** [audio-thread] At the start of process(), whether or not the block goes
   *  ahead: what was fed is this block's, and silence follows it. */
  void beginSideBuses(uint32_t frames) {
    sideFrames_ = 0;
    for (size_t b = 1; b < side_[0].size(); ++b) {
      SideBus& bus = side_[0][b];
      bus.connected = bus.fed > 0;
      if (frames <= sideMax_ && bus.fed < frames)
        for (float* channel : bus.channels)
          std::memset(channel + bus.fed, 0, (frames - bus.fed) * sizeof(float));
      bus.fed = 0;
    }
  }
  /** [audio-thread] The plugin has run: its other outputs can be read. */
  void endSideBuses(uint32_t frames) { sideFrames_ = frames; }

  /** One automate(), and what it takes to turn it into the plugin's units
   *  without a look at the parameter list, which the main thread may be
   *  reading again. */
  struct Move {
    uint32_t frame = 0;
    int index = 0;
    double value = 0.0;
  };
  struct Span {
    uint32_t id = 0;
    double min = 0.0, max = 1.0;
    bool stepped = false, open = false;
    double plain(double normalised) const {
      const double v = min + (normalised >= 0.0 ? (normalised > 1.0 ? 1.0 : normalised) : 0.0) * (max - min);
      return stepped ? std::floor(v + 0.5) : v;
    }
  };
  std::vector<Move> moves_; ///< This block's, by sample.
  std::vector<Span> spans_; ///< One for each parameter; none without room.
  uint32_t movesRoom_ = 0;
  /** [main-thread, audio stopped] At the end of prepare(), with the parameter
   *  list as it will be. */
  void layAutomation() {
    movesRoom_ = (std::max)(movesWanted_, graphRoom_);
    std::vector<Move>().swap(moves_);
    std::vector<Span>().swap(spans_);
    if (movesRoom_ == 0) return;
    moves_.reserve(movesRoom_);
    for (int i = 0; i < numParameters(); ++i) {
      const HostedParam& p = parameter(i);
      spans_.push_back({p.id, p.minValue, p.maxValue, p.stepped, !p.readOnly});
    }
  }
  /** [audio-thread] For a format that has one value for a run: set the moves
   *  that are due by sample `from`, with `set(const Move&)`, and return where
   *  the next is, which is how far the run goes; `frames` when none is left.
   *  `at` counts them, from 0 at the start of the block. */
  template <typename Set>
  uint32_t partFrom(uint32_t from, uint32_t frames, size_t& at, Set&& set) const {
    const auto due = [&] { return moves_[at].frame < frames ? moves_[at].frame : frames - 1; };
    for (; at < moves_.size() && due() <= from; ++at) set(moves_[at]);
    return at < moves_.size() ? due() : frames;
  }
  /** At the start of process(): the moves were for this block, whether or not
   *  it goes ahead. */
  struct MovesOver {
    std::vector<Move>& moves;
    ~MovesOver() { moves.clear(); }
  };
  std::vector<SideBus> side_[2]; // inputs, outputs; the main ones empty

  /** [audio-thread] The transport of a block of `frames`, null when none was
   *  ever given; the next block's is `frames` further on. */
  const TransportInfo* takeTransport(uint32_t frames, double sampleRate) {
    if (!hasTransport_) return nullptr;
    blockTransport_ = transport_;
    if (sampleRate > 0.0) transportdetail::advance(transport_, (double) frames / sampleRate);
    return &blockTransport_;
  }

private:
  TransportInfo transport_, blockTransport_;
  bool hasTransport_ = false;
  std::vector<char> wantedBuses_[2]; // inputs, outputs

  friend class PluginGraph;
  /** Which prepare() of which graph this is prepared as, and nothing has
   *  changed since that needs another: 0 for none. */
  uint64_t readyFor_ = 0;
  uint32_t movesWanted_ = 0;
  uint32_t graphRoom_ = 0; ///< What a graph needs of it, more than was asked for: see PluginGraph::prepareOne().
  uint32_t sideMax_ = 0, sideFrames_ = 0;
};

inline bool HostedPlugin::feedBus(uint32_t bus, const AudioBlock<float>& audio) {
  if (bus == 0 || bus >= side_[0].size() || !side_[0][bus].active) return false;
  SideBus& side = side_[0][bus];
  const size_t have = audio.getNumChannels(), want = side.channels.size();
  const uint32_t frames = (uint32_t) (std::min)(audio.getNumSamples(), (size_t) sideMax_);
  side.fed = have > 0 ? frames : 0;
  if (side.fed == 0) return true;
  for (size_t c = 0; c < want; ++c) {
    float* to = side.channels[c];
    if (have == 1 || c < have)
      std::memcpy(to, audio.getChannelPointer(have == 1 ? 0 : c), frames * sizeof(float));
    else
      std::memset(to, 0, frames * sizeof(float));
  }
  if (want == 1 && have == 2) {
    const float* right = audio.getChannelPointer(1);
    float* to = side.channels[0];
    for (uint32_t i = 0; i < frames; ++i) to[i] = 0.5f * (to[i] + right[i]);
  }
  return true;
}

inline AudioBlock<float> HostedPlugin::busOutput(uint32_t bus) const {
  if (bus == 0 || bus >= side_[1].size() || !side_[1][bus].active || sideFrames_ == 0)
    return AudioBlock<float>();
  const SideBus& side = side_[1][bus];
  return AudioBlock<float>(side.channels.data(), side.channels.size(), sideFrames_);
}

/** The CLAP side of it. */
class ClapPlugin final : public HostedPlugin {
public:
  /** [main-thread, audio stopped] Release, close the editor, destroy the
   *  instance, give up the module's entry and close the library. */
  ~ClapPlugin() override { unload(); }

  const PluginDescription& description() const override { return desc_; }
  bool isValid() const override { return plugin_ != nullptr; }

  // ── Lifecycle ─────────────────────────────────────────────────────────────

  /** Allocate for this rate and block size. Allocation happens HERE, which is
   *  the whole reason process() can promise not to. */
  bool prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels = 2) override {
    if (!plugin_) return false;
    if (active_) release();
    applyRescan();

    sampleRate_ = sampleRate;
    maxBlock_ = maxBlockSize > 0 ? maxBlockSize : 1;
    channels_ = numChannels > 0 ? (numChannels > 8 ? 8 : numChannels) : 1;

    // Whoever prepares it is on the main thread, by definition: an application
    // may have loaded it from another.
    mainThread_.store(std::this_thread::get_id(), std::memory_order_release);
    sayHowItRuns();
    askForWidth();
    sayWhichPorts();
    activating_ = true;
    const bool activated = plugin_->activate(plugin_, sampleRate_, 1, maxBlock_);
    activating_ = false;
    if (!activated) return false;
    active_ = true;
    std::fill(sounding_.begin(), sounding_.end(), kSilent);

    // A buffer for every port the plugin declared, as wide as that port --
    // not one each way as wide as the caller: CLAP requires the count and the
    // widths to match, and a plugin reading its sidechain or its second
    // channel without checking is within its rights. A plugin with no
    // audio-ports extension has declared nothing, and gets what it always got
    // here: one port each way, the caller's width.
    if (portsDeclared_) {
      layoutPorts(inPortWidth_, inStorage_, inPtrs_, inBuses_);
      layoutPorts(outPortWidth_, outStorage_, outPtrs_, outBuses_);
    } else {
      const std::vector<uint32_t> one(1, channels_);
      layoutPorts(one, inStorage_, inPtrs_, inBuses_);
      layoutPorts(one, outStorage_, outPtrs_, outBuses_);
    }
    readOrder(true, callerChannel_);
    readOrder(false, pluginChannel_);
    for (const bool input : {true, false}) {
      std::vector<clap_audio_buffer_t>& ports = input ? inBuses_ : outBuses_;
      laySideBuses(input, ports.size(), maxBlock_);
      for (size_t b = 1; b < ports.size(); ++b) {
        const clap_audio_buffer_t& port = ports[portOf(input, b)];
        side_[input ? 0 : 1][b].channels.assign(port.data32, port.data32 + port.channel_count);
      }
    }
    // The event buffers were sized at load, for every flush and block alike:
    // see reserveEvents(). Again here only for automation.
    const uint32_t had = movesRoom_;
    layAutomation();
    if (movesRoom_ != had) reserveEvents();

    // Not started here: start_processing() is the audio thread's, and the
    // first process() makes the call. A plugin may set that thread up in it
    // -- its denormal mode, its priority, the id its own checks compare
    // against -- and from prepare() all of that went to the main thread.
    resetPending_.store(false, std::memory_order_relaxed);
    return true;
  }

  /** Stop and free. Called by prepare() before re-preparing and by the
   *  destructor; calling it twice is harmless. */
  void release() override {
    if (!plugin_) return;
    if (processing_) {
      // CLAP asks for this on the audio thread too, but audio has stopped
      // by now and there is no audio thread left to ask: it is called here,
      // after the last block has returned, and before deactivate() as CLAP
      // requires. This thread is the audio one for as long as it takes.
      const OnAudioThread here(*this);
      plugin_->stop_processing(plugin_);
      processing_ = false;
    }
    lastProcessNs_.store(0, std::memory_order_relaxed); // no block to wait for
    if (active_) {
      // CLAP's moment for a plugin to change its ports and its parameters,
      // and to say so: "call rescan() when the host calls deactivate()". It
      // was still counted as active in there, and what it said was dropped.
      deactivating_ = true;
      plugin_->deactivate(plugin_);
      deactivating_ = false;
      active_ = false;
      applyRescan();
    }
  }

  /** Clear whatever the plugin is holding: tails, voices, filter state.
   *  CLAP's reset() is the audio thread's, so it is made at the start of the
   *  next block, before the plugin processes it. */
  void reset() override {
    if (plugin_ && active_) resetPending_.store(true, std::memory_order_release);
  }

  // ── Audio ─────────────────────────────────────────────────────────────────

  /**
   * Run one block. `io` is read AND written: the input is copied in, the
   * output copied back, so a caller can chain plugins over one buffer.
   *
   * Allocates nothing. Every vector this touches was sized in prepare(), and
   * the queued parameter changes go into a buffer reserved there, which is
   * what makes it legal to call from an audio callback.
   */
  void process(AudioBlock<float>& io, const MidiBuffer* midi = nullptr) override {
    const MovesOver over{moves_};
    if (!plugin_) return;
    const TransportInfo* song = takeTransport((uint32_t) io.getNumSamples(), sampleRate_);
    beginSideBuses((uint32_t) io.getNumSamples());

    // The plugin is never in process() and flush() at once. Only a
    // main-thread flush holds this against us, and drainParameterEdits()
    // takes it only once audio has been idle for a tenth of a second -- so
    // the most this ever waits is the first block after a stop, for the
    // microseconds a flush takes.
    int expected = kGateFree;
    while (!gate_.compare_exchange_weak(expected, kGateProcessing, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
      expected = kGateFree;
      std::this_thread::yield();
    }
    // This block's emissions only -- cleared before anything can return, so a
    // block that is not processed hands on nothing, not the MIDI of the last
    // one that was: an arpeggio's last notes, replayed downstream on every
    // block the plugin refused to start for, or that was too long or empty.
    // Under the gate, because a main-thread flush writes here too.
    produced_.clear();
    const uint32_t frames = (uint32_t) io.getNumSamples();
    if (!active_ || frames == 0 || frames > maxBlock_) {
      gate_.store(kGateFree, std::memory_order_release);
      return;
    }

    // Started on this thread, which is the one CLAP gives it to. A plugin
    // may refuse, and then it is not processed: the block is left as it came
    // in, and it is asked again on the next one.
    const OnAudioThread here(*this);
    if (!processing_) {
      if (!plugin_->start_processing(plugin_)) {
        gate_.store(kGateFree, std::memory_order_release);
        return;
      }
      processing_ = true;
    }
    if (resetPending_.exchange(false, std::memory_order_acquire)) plugin_->reset(plugin_);

    // The caller's channels meet the MAIN input; every other input has what
    // feedBus() gave it, or silence, and says which. A mono caller is heard on every channel of a wider port, and a
    // narrower port takes the caller's first channels.
    const uint32_t chans = (uint32_t) io.getNumChannels();
    for (size_t b = 1; b < side_[0].size(); ++b)
      inBuses_[portOf(true, b)].constant_mask = side_[0][b].connected ? 0 : ~(uint64_t) 0;
    for (size_t port = 0; port < inBuses_.size(); ++port) {
      if ((int) port != mainIn_) continue;
      const clap_audio_buffer_t& bus = inBuses_[port];
      for (uint32_t c = 0; c < bus.channel_count; ++c) {
        const uint32_t from = chans == 1 ? 0 : callerChannel_[c];
        const float* src = from < chans ? io.getChannelPointer(from) : nullptr;
        if (src) std::memcpy(bus.data32[c], src, frames * sizeof(float));
        else std::memset(bus.data32[c], 0, frames * sizeof(float));
      }
    }
    for (float* out : outPtrs_) std::memset(out, 0, frames * sizeof(float));

    buildEvents(midi, frames);

    clap_process_t p{};
    p.steady_time = steadyTime_;
    p.frames_count = frames;
    clap_event_transport_t transport;
    p.transport = nullptr;
    if (song) {
      transport = clapTransport(*song);
      p.transport = &transport;
    }
    p.audio_inputs = inBuses_.data();
    p.audio_outputs = outBuses_.data();
    p.audio_inputs_count = (uint32_t) inBuses_.size();
    p.audio_outputs_count = (uint32_t) outBuses_.size();
    p.in_events = &inEvents_;
    p.out_events = &outEvents_;
    // Failed: CLAP has what is in the output "discarded", and it may be
    // anything. It was played.
    if (plugin_->process(plugin_, &p) == CLAP_PROCESS_ERROR)
      for (float* out : outPtrs_) std::memset(out, 0, frames * sizeof(float));
    pending_.heard();
    steadyTime_ += frames;
    endSideBuses(frames);

    // Back from the MAIN output only; busOutput() has the others. A
    // caller wider than the port gets its last channel repeated -- so a mono
    // output fills every channel -- and a plugin with no output port at all
    // leaves silence.
    const clap_audio_buffer_t* mainOut =
        mainOut_ >= 0 && outBuses_[(size_t) mainOut_].channel_count > 0
            ? &outBuses_[(size_t) mainOut_]
            : nullptr;
    for (uint32_t c = 0; c < chans; ++c) {
      float* dst = io.getChannelPointer(c);
      if (mainOut) {
        const uint32_t from = pluginChannel_[c < mainOut->channel_count ? c : mainOut->channel_count - 1];
        std::memcpy(dst, mainOut->data32[from], frames * sizeof(float));
      } else {
        std::memset(dst, 0, frames * sizeof(float));
      }
    }
    lastProcessNs_.store(steadyNs(), std::memory_order_relaxed);
    gate_.store(kGateFree, std::memory_order_release);
  }

  std::vector<HostedBus> buses(bool input) const override {
    std::vector<HostedBus> all;
    const auto* ports = plugin_ && portsDeclared_
                            ? static_cast<const clap_plugin_audio_ports_t*>(
                                  plugin_->get_extension(plugin_, CLAP_EXT_AUDIO_PORTS))
                            : nullptr;
    if (!ports) {
      all.resize(plugin_ ? 1 : 0);
      if (plugin_) all[0].channels = channels_;
      return all;
    }
    const std::vector<uint32_t>& widths = input ? inPortWidth_ : outPortWidth_;
    for (size_t b = 0; b < widths.size(); ++b) {
      clap_audio_port_info_t info{};
      HostedBus bus;
      bus.channels = widths[portOf(input, b)];
      if (ports->get(plugin_, (uint32_t) portOf(input, b), input, &info))
        bus.name = detail::fixedString(info.name);
      all.push_back(bus);
    }
    return all;
  }

  /** The port a bus is: the main one first, wherever the plugin has it, and
   *  the others in their order. */
  size_t portOf(bool input, size_t bus) const {
    const size_t main = (size_t) (std::max)(input ? mainIn_ : mainOut_, 0);
    return bus == 0 ? main : (bus <= main ? bus - 1 : bus);
  }

  /**
   * [main-thread, not active] Ask for the caller's width on the main ports,
   * as setBusArrangements() does of a VST3 plugin. CLAP has two ways: a
   * request the plugin takes or refuses, and a menu of layouts to pick from.
   * Nothing was asked, so a plugin that does 5.1 ran in stereo for a 5.1
   * caller, the other four channels a copy of its last one, and a mono track
   * paid for two channels.
   */
  void askForWidth() {
    if (!portsDeclared_) return; // one port each way, as wide as the caller
    const bool in = mainIn_ >= 0, out = mainOut_ >= 0;
    if ((!in || inPortWidth_[(size_t) mainIn_] == channels_) &&
        (!out || outPortWidth_[(size_t) mainOut_] == channels_))
      return;

    uint8_t map[8] = {};
    const uint32_t mapped = rolesFromMask(defaultChannelMask(channels_), map, 8);
    clap_audio_port_configuration_request_t wanted[2]{};
    uint32_t n = 0;
    for (const bool input : {true, false}) {
      if (!(input ? in : out)) continue;
      clap_audio_port_configuration_request_t& r = wanted[n++];
      r.is_input = input;
      r.port_index = (uint32_t) (input ? mainIn_ : mainOut_);
      r.channel_count = channels_;
      r.port_type = channels_ == 1 ? CLAP_PORT_MONO : channels_ == 2 ? CLAP_PORT_STEREO : CLAP_PORT_SURROUND;
      r.port_details = channels_ > 2 && mapped == channels_ ? map : nullptr;
    }
    const auto* ask = static_cast<const clap_plugin_configurable_audio_ports_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS));
    if (!ask)
      ask = static_cast<const clap_plugin_configurable_audio_ports_t*>(
          plugin_->get_extension(plugin_, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS_COMPAT));
    bool changed = ask && ask->apply_configuration && ask->apply_configuration(plugin_, wanted, n);
    if (!changed) changed = pickFromMenu();
    if (!changed) return;
    // The plugin need not say that its ports changed: it was us who asked.
    portsStale_ = true;
    applyRescan();
  }

  /**
   * [main-thread, not active] The order the plugin has the main port's
   * loudspeakers in, against the one callers have (rolesFromMask()): for each
   * of the input's channels the caller's that goes there, for each of the
   * caller's the output's that comes back. A 5.1 plugin may well have the
   * film's order, left, centre, right, and heard the right for the centre.
   *
   * See speakerPlaces() for which is which. A plugin that does not say goes
   * channel by channel.
   */
  void readOrder(bool input, std::vector<uint32_t>& order) const {
    const std::vector<clap_audio_buffer_t>& ports = input ? inBuses_ : outBuses_;
    const int main = portsDeclared_ ? (input ? mainIn_ : mainOut_) : 0;
    const uint32_t width = main >= 0 && (size_t) main < ports.size() ? ports[(size_t) main].channel_count : 0;
    order.resize(width);
    for (uint32_t c = 0; c < width; ++c) order[c] = c;
    if (width < 3 || width > 8) return;
    const auto* surround = static_cast<const clap_plugin_surround_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_SURROUND));
    if (!surround)
      surround = static_cast<const clap_plugin_surround_t*>(
          plugin_->get_extension(plugin_, CLAP_EXT_SURROUND_COMPAT));
    if (!surround || !surround->get_channel_map) return;
    uint8_t theirs[kMaxPortChannels] = {};
    uint32_t at[8] = {};
    if (surround->get_channel_map(plugin_, input, (uint32_t) main, theirs, kMaxPortChannels) != width ||
        !detail::speakerPlaces(theirs, width, at))
      return;
    for (uint32_t c = 0; c < width; ++c) {
      if (input) order[c] = at[c];
      else order[at[c]] = c;
    }
  }

  /** A layout of the caller's width among those the plugin lists, with as many
   *  ports as it has now: which bus is which is what the caller went by when
   *  it chose the ones it wants. Not an ambisonic one, whose channels are not
   *  loudspeakers. */
  bool pickFromMenu() {
    const auto* menu = static_cast<const clap_plugin_audio_ports_config_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_AUDIO_PORTS_CONFIG));
    if (!menu || !menu->count || !menu->get || !menu->select) return false;
    const auto fits = [this](bool has, uint32_t width, const char* type, bool wanted) {
      return has == wanted && (!wanted || (width == channels_ && !(type && std::strcmp(type, CLAP_PORT_AMBISONIC) == 0)));
    };
    const uint32_t n = detail::heldCount(menu->count(plugin_), 1024);
    for (uint32_t i = 0; i < n; ++i) {
      clap_audio_ports_config_t c{};
      if (!menu->get(plugin_, i, &c)) continue;
      if (c.input_port_count == inPortWidth_.size() && c.output_port_count == outPortWidth_.size() &&
          fits(c.has_main_input, c.main_input_channel_count, c.main_input_port_type, mainIn_ >= 0) &&
          fits(c.has_main_output, c.main_output_channel_count, c.main_output_port_type, mainOut_ >= 0))
        return menu->select(plugin_, c.id);
    }
    return false;
  }

  /** [main-thread, not active] Which ports are in use, to a plugin that wants
   *  to know: without this it has to take it that all of them are. */
  void sayWhichPorts() {
    const auto* ext = static_cast<const clap_plugin_audio_ports_activation_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_AUDIO_PORTS_ACTIVATION));
    if (!ext)
      ext = static_cast<const clap_plugin_audio_ports_activation_t*>(
          plugin_->get_extension(plugin_, CLAP_EXT_AUDIO_PORTS_ACTIVATION_COMPAT));
    if (!ext || !ext->set_active || !portsDeclared_) return;
    for (const bool input : {true, false})
      for (size_t b = 1; b < (input ? inPortWidth_ : outPortWidth_).size(); ++b)
        ext->set_active(plugin_, input, (uint32_t) portOf(input, b), busWanted(input, b), 32);
  }

  /** The song's position as CLAP's transport event. */
  static clap_event_transport_t clapTransport(const TransportInfo& t) {
    // Fixed point. No song is a billion beats long, and past four times that
    // the number no longer fits.
    const auto fixed = [](double v, int64_t factor) {
      v = v > 1.0e9 ? 1.0e9 : (v < -1.0e9 ? -1.0e9 : v);
      return (int64_t) std::floor(v * (double) factor + 0.5);
    };
    clap_event_transport_t e{};
    e.header.size = sizeof(e);
    e.header.type = CLAP_EVENT_TRANSPORT;
    e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    e.flags = CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
    if (t.isPlaying) e.flags |= CLAP_TRANSPORT_IS_PLAYING;
    if (t.isRecording) e.flags |= CLAP_TRANSPORT_IS_RECORDING;
    if (t.isLooping) e.flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
    e.tempo = t.tempo;
    if (t.hasTempo) e.flags |= CLAP_TRANSPORT_HAS_TEMPO;
    if (t.hasBeats) {
      e.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
      e.bar_number = t.barNumber;
      e.bar_start = fixed(t.barStartBeats, CLAP_BEATTIME_FACTOR);
      e.song_pos_beats = fixed(t.positionBeats, CLAP_BEATTIME_FACTOR);
    }
    if (t.hasSeconds) {
      e.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
      e.song_pos_seconds = fixed(t.positionSeconds, CLAP_SECTIME_FACTOR);
    }
    if (t.hasLoop) {
      e.loop_start_beats = fixed(t.loopStartBeats, CLAP_BEATTIME_FACTOR);
      e.loop_end_beats = fixed(t.loopEndBeats, CLAP_BEATTIME_FACTOR);
    }
    e.tsig_num = (uint16_t) t.timeSigNumerator;
    e.tsig_denom = (uint16_t) t.timeSigDenominator;
    return e;
  }

  /** What the host must compensate for, in samples. */
  uint32_t latencySamples() const override {
    if (!plugin_) return 0;
    const auto* ext = static_cast<const clap_plugin_latency_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_LATENCY));
    return ext ? ext->get(plugin_) : 0;
  }

  bool takeRestartRequest() override {
    return restartRequested_.exchange(false, std::memory_order_acq_rel);
  }

  bool takeParameterInfoChanged() override {
    serviceMainThreadCallback();
    if (infoStale_ && paramsExt_) {
      // The names, and whether it is shown: CLAP keeps everything else -- the
      // ids, the ranges, what the audio thread reads -- for a rescan of ALL,
      // inactive.
      const uint32_t n = detail::heldCount(paramsExt_->count(plugin_), detail::kMaxParameters);
      for (uint32_t i = 0; i < n; ++i) {
        clap_param_info_t info{};
        if (!paramsExt_->get_info(plugin_, i, &info)) continue;
        const int at = paramIndex_.find((uint32_t) info.id);
        if (at < 0) continue;
        params_[(size_t) at].name = detail::fixedString(info.name);
        params_[(size_t) at].module = detail::fixedString(info.module);
        params_[(size_t) at].hidden = (info.flags & CLAP_PARAM_IS_HIDDEN) != 0;
      }
    }
    infoStale_ = false;
    const bool changed = infoChanged_;
    infoChanged_ = false;
    return changed;
  }

  bool takeStateDirty() override {
    serviceMainThreadCallback();
    return stateDirty_.exchange(false, std::memory_order_acq_rel);
  }

  /** How long it keeps sounding after its input stops. */
  uint32_t tailSamples() const override {
    if (!plugin_) return 0;
    const auto* ext =
        static_cast<const clap_plugin_tail_t*>(plugin_->get_extension(plugin_, CLAP_EXT_TAIL));
    return ext ? ext->get(plugin_) : 0;
  }

  // A port that speaks only CLAP's note dialect is handed the notes of
  // `midi` too, as CLAP note events, so it takes MIDI as a VST3 event input
  // does (notes, and nothing else as events). It answered false, and a caller
  // that asks first -- what this is for -- sent such an instrument no notes.
  bool acceptsMidi() const override { return acceptsMidi_ || notesAsClap_; }
  bool hasAudioInput() const override { return hasAudioInput_; }

  // ── Parameters ────────────────────────────────────────────────────────────

  int numParameters() const override { return (int) params_.size(); }
  const HostedParam& parameter(int index) const override { return params_[(size_t) index]; }

  double parameterValue(int index) const override {
    if (!paramsExt_ || index < 0 || index >= numParameters()) return 0.0;
    // Set, and the plugin has not heard: it still says the one before, and a
    // knob drawn from that jumped back for a block.
    double v = 0.0;
    if (pending_.peek((size_t) index, v)) return v;
    paramsExt_->get_value(plugin_, (clap_id) params_[(size_t) index].id, &v);
    return v;
  }

  /** Queue a change for the NEXT process() call.
   *
   *  Deliberately queued rather than applied: a parameter written straight
   *  into a plugin while it is processing is a race, and the whole reason
   *  CLAP delivers parameters as events is to avoid one. Nothing here
   *  allocates, so this is safe to call from the audio thread too. */
  bool setParameterValue(int index, double value) override {
    if (index < 0 || index >= numParameters() || params_[(size_t) index].readOnly) return false;
    // From ANY thread, while the plugin processes: process() takes what is
    // waiting at the start of the block. It was a vector, cleared at the END of
    // the block, so a change pushed from the UI while the plugin was inside
    // process() -- most of the time, on a busy audio thread -- was thrown away:
    // 98 of 100 in the test.
    if (!(value == value)) return false; // a NaN is no value
    const HostedParam& p = params_[(size_t) index];
    value = value < p.minValue ? p.minValue : (value > p.maxValue ? p.maxValue : value);
    pending_.post((size_t) index, p.stepped ? std::floor(value + 0.5) : value);
    return true;
  }

  /** How the plugin itself would print a value ("-6.0 dB", "2.30 kHz"). */
  std::string parameterText(int index, double value) const override {
    if (!paramsExt_ || index < 0 || index >= numParameters()) return std::string();
    char buffer[128] = {};
    if (!paramsExt_->value_to_text(plugin_, (clap_id) params_[(size_t) index].id, value, buffer,
                                   sizeof(buffer)))
      return std::string();
    return detail::fixedString(buffer); // the plugin may fill all of it
  }

  // ── State ─────────────────────────────────────────────────────────────────

  bool saveState(std::vector<uint8_t>& out) const override {
    const auto* ext =
        static_cast<const clap_plugin_state_t*>(plugin_->get_extension(plugin_, CLAP_EXT_STATE));
    if (!ext) return false;
    // What was set since the last block belongs in it. The plugin's state is
    // what moves here, not anything a caller of this object can see.
    const_cast<ClapPlugin*>(this)->settle();
    out.clear();
    clap_ostream_t stream{};
    stream.ctx = &out;
    stream.write = [](const clap_ostream_t* s, const void* buffer, uint64_t size) -> int64_t {
      auto* dest = static_cast<std::vector<uint8_t>*>(s->ctx);
      const auto* bytes = static_cast<const uint8_t*>(buffer);
      dest->insert(dest->end(), bytes, bytes + size);
      return (int64_t) size;
    };
    return ext->save(plugin_, &stream);
  }

  const MidiBuffer& producedMidi() const override { return produced_; }

  /** Which windowing API this platform speaks. Keyed on the PLATFORM rather
   *  than on what happens to be compiled in, because the question is what
   *  kind of window the caller would be handing over. */
  static const char* nativeWindowApi() {
#if defined(_WIN32)
    return CLAP_WINDOW_API_WIN32;
#elif defined(__APPLE__)
    return CLAP_WINDOW_API_COCOA;
#else
    return CLAP_WINDOW_API_X11;
#endif
  }

  bool hasEditor() const override {
    const auto* gui =
        static_cast<const clap_plugin_gui_t*>(plugin_->get_extension(plugin_, CLAP_EXT_GUI));
    // Having the extension is not the same as being able to embed HERE: a
    // plugin that only does Cocoa is faceless on Windows, and saying it has
    // an editor would put an empty window in front of a user.
    return gui && gui->is_api_supported(plugin_, nativeWindowApi(), false);
  }

  bool openEditor(void* parent) override {
    acknowledgeLostEditor();
    if (editorOpen_ || !parent) return false;
    guiExt_ = static_cast<const clap_plugin_gui_t*>(plugin_->get_extension(plugin_, CLAP_EXT_GUI));
    if (!guiExt_ || !guiExt_->is_api_supported(plugin_, nativeWindowApi(), false)) return false;
    if (!guiExt_->create(plugin_, nativeWindowApi(), false)) return false;
    // Before set_parent, because the scale decides how big the window the
    // plugin makes is, and correcting it afterwards is a visible jump.
    // One that was told 200% and is back at 100% has to hear that too.
    if (editorScale_ > 0.0 && takesScale(guiExt_)) guiExt_->set_scale(plugin_, editorScale_);

    clap_window_t window{};
    window.api = nativeWindowApi();
#if defined(_WIN32)
    window.win32 = parent;
#elif defined(__APPLE__)
    window.cocoa = parent;
#else
    window.x11 = (unsigned long) (uintptr_t) parent;
#endif
    // set_parent then show, in that order. Showing an unparented editor is a
    // stray top-level window on the user's desktop, which is the failure that
    // looks like the plugin "opened somewhere else".
    if (!guiExt_->set_parent(plugin_, &window)) {
      guiExt_->destroy(plugin_);
      guiExt_ = nullptr;
      return false;
    }
    // Before show(), which is where many an editor first asks for its size.
    resizeWanted_.store(false, std::memory_order_relaxed);
    editorShown_.store(true, std::memory_order_release);
    guiExt_->show(plugin_);
    editorOpen_ = true;
    applyResizeRequest();
    return true;
  }

  void closeEditor() override {
    acknowledgeLostEditor();
    if (!editorOpen_ || !guiExt_) return;
    editorShown_.store(false, std::memory_order_release);
    guiExt_->hide(plugin_);
    guiExt_->destroy(plugin_);
    guiExt_ = nullptr;
    editorOpen_ = false;
  }

  /** A CLAP editor lives on the platform's own message loop, which the caller
   *  is already pumping to have a window at all. What is owed here is
   *  answering an editor that destroyed itself, and one that asked to be
   *  another size (hostGuiRequestResize) -- and on Linux, where X11 has no
   *  loop of its own, calling the editor about its input and the time. */
  void idleEditor() override {
#if defined(__linux__)
    loop_.run();
#endif
    acknowledgeLostEditor();
    applyResizeRequest();
    serviceMainThreadCallback();
  }

  /** [main-thread] Answer a request_callback: call the plugin's
   *  on_main_thread(). Nothing did, so a plugin that asked -- the SDK's own,
   *  to tell the host its state changed -- was never called back, and the
   *  news it was holding never arrived. Done here, from idleEditor() and
   *  drainParameterEdits(), the two calls a host makes on its main thread
   *  regularly, and from takeStateDirty(). */
  void serviceMainThreadCallback() {
    if (!plugin_ || !callbackRequested_.exchange(false, std::memory_order_acq_rel)) return;
    if (plugin_->on_main_thread) plugin_->on_main_thread(plugin_);
  }

  bool setEditorScale(double scale) override {
    if (!(scale > 0.0)) return false;
    editorScale_ = scale;
    // Fetched on demand, not taken from the member: a host knows the scale
    // before it opens an editor, and guiExt_ is only filled in by
    // openEditor(). Requiring an open editor first made this return false for
    // exactly the case it exists to serve.
    const auto* gui = guiExt_ ? guiExt_
                              : static_cast<const clap_plugin_gui_t*>(
                                    plugin_->get_extension(plugin_, CLAP_EXT_GUI));
    if (!takesScale(gui)) return false;
    // Kept for openEditor(): CLAP has set_scale() after create(), and a plugin
    // told before it was asked about an editor it had not made.
    if (!editorOpen_ || editorLost_.load(std::memory_order_acquire)) return true;
    // CLAP treats false here as "I deal with DPI myself", which is a real
    // answer and not an error -- passed straight through rather than
    // flattened into a success.
    return gui->set_scale(plugin_, scale);
  }

  /** On a Mac the sizes are logical, and "don't call set_scale()". */
  static bool takesScale(const clap_plugin_gui_t* gui) {
#if defined(__APPLE__)
    (void) gui;
    return false;
#else
    return gui && gui->set_scale;
#endif
  }

  bool editorSize(uint32_t& width, uint32_t& height) const override {
    if (!editorOpen_ || !guiExt_ || editorLost_.load(std::memory_order_acquire)) return false;
    return guiExt_->get_size(plugin_, &width, &height);
  }

  /** CLAP's way: an editor that can_resize() is asked to adjust the size to
   *  one it can take, then given it with set_size(). */
  bool setEditorSize(uint32_t width, uint32_t height) override {
    if (!editorOpen_ || !guiExt_ || editorLost_.load(std::memory_order_acquire)) return false;
    if (width == 0 || height == 0 || !guiExt_->can_resize || !guiExt_->set_size) return false;
    if (!guiExt_->can_resize(plugin_)) return false;
    if (guiExt_->adjust_size) guiExt_->adjust_size(plugin_, &width, &height);
    return guiExt_->set_size(plugin_, width, height);
  }

  bool setTrackInfo(const TrackInfo& track) override {
    if (!plugin_) return false;
    track_ = track;
    hasTrack_ = true;
    const auto* ext =
        static_cast<const clap_plugin_track_info_t*>(plugin_->get_extension(plugin_, CLAP_EXT_TRACK_INFO));
    if (!ext)
      ext = static_cast<const clap_plugin_track_info_t*>(
          plugin_->get_extension(plugin_, CLAP_EXT_TRACK_INFO_COMPAT));
    if (!ext || !ext->changed) return false;
    ext->changed(plugin_);
    return true;
  }

  /** [main-thread] The changes no block has come to take, given to the plugin
   *  with none. By drainParameterEdits(), and by saveState(). */
  void flushWhileIdle() {
    // It runs HERE only while audio is idle. An active plugin's flush
    // belongs to the audio thread and must never overlap process(): while
    // blocks are flowing, the next process() delivers and collects exactly
    // what a flush would, and the request stays up until audio stops. When
    // it has stopped -- the transport-stopped preset load -- the gate keeps
    // a process() that starts meanwhile from running beside it.
    //
    // The host's own moves count as something owed: with no block to hear
    // them, a project saved while stopped had the values from before them.
    if (paramsExt_ && paramsExt_->flush &&
        (flushRequested_.load(std::memory_order_acquire) || pending_.any())) {
      const int64_t idleFor = steadyNs() - lastProcessNs_.load(std::memory_order_relaxed);
      int expected = kGateFree;
      if (idleFor > kIdleNs &&
          gate_.compare_exchange_strong(expected, kGateFlushing, std::memory_order_acquire)) {
        flushRequested_.store(false, std::memory_order_relaxed);
        buildEvents(nullptr, 0); // the host's own pending writes ride the same flush
        if (active_) { // then it is the audio thread's call
          const OnAudioThread here(*this);
          paramsExt_->flush(plugin_, &inEvents_, &outEvents_);
        } else {
          flushing_ = true;
          paramsExt_->flush(plugin_, &inEvents_, &outEvents_);
          flushing_ = false;
        }
        pending_.heard();
        gate_.store(kGateFree, std::memory_order_release);
        applyRescan(); // asked for from inside, with our events still in its hands
      }
    }
  }

  /** [main-thread] Return once the plugin has all that was set before this:
   *  from the next block, or from a flush here when there is none. It is
   *  given up after three tenths of a second, for a caller that never stops
   *  setting things or has its blocks refused. */
  void settle() {
    const int64_t until = steadyNs() + 3 * kIdleNs;
    flushWhileIdle();
    while (pending_.any() && steadyNs() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      flushWhileIdle();
    }
    // Taken at the start of a block, and known to the plugin by its end.
    while (gate_.load(std::memory_order_acquire) != kGateFree && steadyNs() < until)
      std::this_thread::yield();
  }

  size_t drainParameterEdits(std::vector<ParamEdit>& out) override {
    serviceMainThreadCallback();
    // Before the vector is handed over, or a caller that loads a preset and
    // drains immediately, without processing a block first, learns nothing.
    flushWhileIdle();
    // What the plugin said, in order, collected by whichever thread ran it.
    size_t added = early_.size();
    out.insert(out.end(), early_.begin(), early_.end());
    early_.clear();
    ParamEdit edit;
    while (edits_.pop(edit)) {
      out.push_back(edit);
      ++added;
    }
    if (valuesStale_ && paramsExt_) {
      valuesStale_ = false;
      // A rescan says WHICH values are stale only in the coarsest sense, so
      // every one is re-read. Reporting a value that did not move is harmless;
      // missing one that did is a lane of automation that never gets written.
      for (size_t i = 0; i < params_.size(); ++i) {
        double value = 0.0;
        if (params_[i].readOnly) continue; // a meter is nobody's edit
        // Set by the caller, and the plugin has not heard: it still says the
        // one before, which put the caller's knob back for good.
        if (pending_.peek(i, value)) continue;
        if (!paramsExt_->get_value(plugin_, (clap_id) params_[i].id, &value)) continue;
        edit.kind = ParamEdit::Kind::kValue;
        edit.index = (int) i;
        edit.value = value;
        out.push_back(edit);
        ++added;
      }
    }
    return added;
  }

  int numPresets() const override { return (int) presets_.size(); }
  std::string presetName(int index) const override {
    if (index < 0 || index >= numPresets()) return std::string();
    return presets_[(size_t) index].name;
  }
  bool loadPreset(int index) override {
    if (index < 0 || index >= numPresets()) return false;
    const auto* ext = static_cast<const clap_plugin_preset_load_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_PRESET_LOAD));
    // What it was called before CLAP 1.2, by a plugin nobody has rebuilt since.
    if (!ext)
      ext = static_cast<const clap_plugin_preset_load_t*>(
          plugin_->get_extension(plugin_, CLAP_EXT_PRESET_LOAD_COMPAT));
    if (!ext) return false;
    settle(); // what was set before it: a preset leaves the bypass, say, as it was
    const Preset& p = presets_[(size_t) index];
    // The load key is opaque: it means something to the plugin and nothing to
    // a host, which is exactly why it goes back untouched -- and a preset
    // that is a file of its own has none, which the extension spells null.
    if (!ext->from_location(plugin_, p.locationKind,
                            p.location.empty() ? nullptr : p.location.c_str(),
                            p.loadKey.empty() ? nullptr : p.loadKey.c_str()))
      return false;
    pending_.clear(); // as with a state, for what no block or flush would take
    presetAt_ = index; // said here for a plugin that does not say so
    return true;
  }
  int currentPreset() const override { return presetAt_; }
  std::string currentPresetName() const override {
    return presetAt_ >= 0 ? presetName(presetAt_) : userPreset_;
  }

  bool hasBypass() const override { return bypassParam_ >= 0; }
  bool isBypassed() const override {
    return bypassParam_ >= 0 && parameterValue(bypassParam_) >= 0.5;
  }
  bool setBypassed(bool bypassed) override {
    if (bypassParam_ < 0) return false;
    // Queued like any other parameter: writing into a plugin while it is
    // processing is the race the event list exists to avoid, and a bypass
    // pressed mid-block is no different from a knob turned mid-block.
    return setParameterValue(bypassParam_, bypassed ? 1.0 : 0.0);
  }

  bool loadState(const uint8_t* data, size_t size) override {
    const auto* ext =
        static_cast<const clap_plugin_state_t*>(plugin_->get_extension(plugin_, CLAP_EXT_STATE));
    if (!ext || (!data && size > 0)) return false;
    // What was set before it, first. A load takes as long as the plugin likes,
    // and a block that ran beside it handed over what was still waiting here:
    // the old value, on top of the state.
    settle();
    const int presetWas = std::exchange(presetAt_, -1); // unless it says as it loads
    const std::string userPresetWas = std::exchange(userPreset_, std::string());
    struct Reader {
      const uint8_t* data;
      size_t size, pos;
    } reader{data, size, 0};
    clap_istream_t stream{};
    stream.ctx = &reader;
    stream.read = [](const clap_istream_t* s, void* buffer, uint64_t size) -> int64_t {
      auto* r = static_cast<Reader*>(s->ctx);
      const size_t left = r->size - r->pos;
      const size_t take = (size_t) size < left ? (size_t) size : left;
      if (take > 0) std::memcpy(buffer, r->data + r->pos, take);
      r->pos += take;
      return (int64_t) take;
    };
    // What the plugin said of its values until now is not news after it.
    ParamEdit said;
    while (edits_.pop(said)) early_.push_back(said);
    if (!ext->load(plugin_, &stream)) {
      presetAt_ = presetWas;
      userPreset_ = userPresetWas;
      return false;
    }
    pending_.clear(); // as with a preset, for what no block or flush would take
    detail::dropValues(early_);
    return true;
  }

private:
  friend std::unique_ptr<HostedPlugin> loadPlugin(const PluginDescription&);

  ClapPlugin() = default;

  /** Room for a full MidiBuffer of notes; reserveEvents() adds an event for
   *  every parameter. It was 8 KB, which holds 341 MIDI events, and what did
   *  not fit was dropped without a word -- the block's last note-offs first,
   *  so a dense block left notes hanging. */
  static constexpr size_t kMaxNoteBytes =
      (size_t) MidiBuffer::kMaxEvents *
          (sizeof(clap_event_note_t) > sizeof(clap_event_midi_t) ? sizeof(clap_event_note_t)
                                                                  : sizeof(clap_event_midi_t)) +
      (size_t) MidiBuffer::kMaxSysex * sizeof(clap_event_midi_sysex_t);
  static constexpr int kGateFree = 0, kGateProcessing = 1, kGateFlushing = 2;

  /** This thread is the plugin's audio thread while one of these lives: what
   *  CLAP's thread-check answers from. */
  struct OnAudioThread {
    explicit OnAudioThread(ClapPlugin& owner) : plugin(owner) {
      plugin.audioThread_.store(std::this_thread::get_id(), std::memory_order_release);
    }
    ~OnAudioThread() { plugin.audioThread_.store(std::thread::id(), std::memory_order_release); }
    OnAudioThread(const OnAudioThread&) = delete;
    OnAudioThread& operator=(const OnAudioThread&) = delete;
    ClapPlugin& plugin;
  };

  /** clap.render, and only when it changes: a plugin is in real time until it
   *  is told otherwise. */
  void sayHowItRuns() {
    if (offline_ == saidOffline_) return;
    const auto* render =
        static_cast<const clap_plugin_render_t*>(plugin_->get_extension(plugin_, CLAP_EXT_RENDER));
    if (!render || !render->set) return;
    if (offline_ && render->has_hard_realtime_requirement &&
        render->has_hard_realtime_requirement(plugin_))
      return;
    if (render->set(plugin_, offline_ ? CLAP_RENDER_OFFLINE : CLAP_RENDER_REALTIME))
      saidOffline_ = offline_;
  }
  static constexpr int64_t kIdleNs = 100000000; // audio idle this long: flush here

  static int64_t steadyNs() {
    return (int64_t) std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  /** [main-thread] The plugin said its editor was destroyed -- a crashed
   *  renderer, a lost display connection -- and "the host must call
   *  clap_plugin_gui->destroy() to acknowledge the gui destruction". Not
   *  hide(): there is nothing left to hide. closed() is [thread-safe], so it
   *  only raises the flag and the acknowledgement waits for this thread. */
  void acknowledgeLostEditor() {
    if (!editorLost_.exchange(false, std::memory_order_acq_rel)) return;
    editorShown_.store(false, std::memory_order_release);
    if (editorOpen_ && guiExt_) guiExt_->destroy(plugin_);
    guiExt_ = nullptr;
    editorOpen_ = false;
  }

  void unload() {
    release();
    // Before destroy(), not after: a GUI outliving the plugin that owns it is
    // a window drawing from freed memory.
    closeEditor();
    if (plugin_) {
      plugin_->destroy(plugin_);
      plugin_ = nullptr;
    }
    if (entry_) {
      detail::clapEntryRelease(entry_);
      entry_ = nullptr;
    }
    detail::closeLib(lib_);
    lib_ = nullptr;
  }

  /** [main-thread] The event list's storage, sized once, at load.
   *
   *  Reserved for MIDI events AND queued parameter changes, because
   *  buildEvents() packs both into the same list. Sizing this for notes alone
   *  would have it grow the first time a block carried a full set of both --
   *  an allocation on the audio thread, in the one function that promises not
   *  to make any.
   *
   *  At load and not in prepare(), where it was: a flush the plugin asked
   *  for before its first prepare() -- from init(), or its editor -- packed
   *  the caller's queued changes into a buffer of no size. Nothing fitted,
   *  every change was popped off the queue anyway, and the plugin heard none
   *  of them, then or in the first block.
   *
   *  Once the note ports are read: the notes' share is for a plugin with one,
   *  because buildEvents() packs MIDI for no other, and the 57 KB of it was
   *  held by every effect for nothing. */
  void reserveEvents() {
    const bool notes = acceptsMidi_ || notesAsClap_;
    const size_t changes = params_.size() + movesRoom_;
    eventStorage_.assign((notes ? kMaxNoteBytes : 0) + changes * sizeof(clap_event_param_value_t), 0);
    const size_t maxEvents = (notes ? (size_t) MidiBuffer::kMaxEvents + MidiBuffer::kMaxSysex : 0) + changes;
    eventOffsets_.reserve(maxEvents);
    eventPtrs_.reserve(maxEvents);
  }

  /** Pack this block's MIDI and queued parameter changes into one CLAP event
   *  list. Writes into buffers reserved by reserveEvents(); nothing here grows. */
  void buildEvents(const MidiBuffer* midi, uint32_t frames) {
    eventOffsets_.clear();
    eventPtrs_.clear();
    size_t used = 0;

    auto append = [&](const void* data, size_t bytes) {
      if (used + bytes > eventStorage_.size()) return;
      std::memcpy(eventStorage_.data() + used, data, bytes);
      eventOffsets_.push_back(used);
      used += bytes;
    };

    const auto change = [&](uint32_t id, double value, uint32_t at) {
      clap_event_param_value_t e{};
      e.header.size = sizeof(e);
      e.header.type = CLAP_EVENT_PARAM_VALUE;
      e.header.time = at;
      e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
      e.param_id = (clap_id) id;
      e.port_index = -1;
      e.key = -1;
      e.channel = -1;
      e.note_id = -1;
      e.value = value;
      append(&e, sizeof(e));
    };
    pending_.take([&](size_t index, double value) { change(params_[index].id, value, 0); });
    // Automation in among the notes, by time as CLAP has the list, and ahead
    // of a note on the same sample, which is to sound as it says. A flush has
    // no block for it to be in.
    size_t moved = 0;
    const auto movesUntil = [&](uint32_t end) {
      for (; frames > 0 && moved < moves_.size(); ++moved) {
        const Move& m = moves_[moved];
        const uint32_t at = m.frame < frames ? m.frame : frames - 1;
        if (at > end) return;
        const Span& span = spans_[(size_t) m.index];
        change(span.id, span.plain(m.value), at);
      }
    };

    if (midi && (acceptsMidi_ || notesAsClap_)) {
      const int last = frames > 0 ? (int) frames - 1 : 0;
      int at = 0; // and never back: a list of events is in time order
      const auto shortMessage = [&](const MidiBuffer::Entry& entry) {
        const MidiMessage& m = entry.getMessage();
        at = (std::max)(at, (std::min)(entry.samplePosition, last));
        movesUntil((uint32_t) at);
        // A note port that speaks only CLAP's own dialect is given its notes
        // as CLAP note events; whatever has no CLAP spelling (a controller, a
        // bend) has nowhere to go on such a port and is left out.
        if (notesAsClap_) {
          if (!m.isNoteOn() && !m.isNoteOff()) return;
          clap_event_note_t n{};
          n.header.size = sizeof(n);
          n.header.type = (uint16_t) (m.isNoteOn() ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF);
          n.header.time = (uint32_t) at;
          n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          n.note_id = -1;
          n.port_index = 0;
          n.channel = (int16_t) (m.getChannel() - 1);
          n.key = (int16_t) m.getNoteNumber();
          n.velocity = m.getVelocity() / 127.0;
          append(&n, sizeof(n));
          return;
        }
        clap_event_midi_t e{};
        e.header.size = sizeof(e);
        e.header.type = CLAP_EVENT_MIDI;
        // Inside the block, which CLAP requires of every event: a MidiBuffer
        // filled by a caller can hold a position at or past the end, and the
        // plugin was handed it as it was.
        e.header.time = (uint32_t) at;
        e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.port_index = 0;
        e.data[0] = (uint8_t) m.getRawStatus();
        e.data[1] = (uint8_t) m.getRawData1();
        e.data[2] = (uint8_t) m.getRawData2();
        append(&e, sizeof(e));
      };
      // Its bytes stay where they are, in the caller's buffer, which outlives
      // the call as CLAP asks. None of it was sent: a patch dump or a tuning
      // reached a hosted Audio Unit and no other format.
      const auto sysex = [&](const MidiBuffer::SysexEntry& entry) {
        if (notesAsClap_) return;
        at = (std::max)(at, (std::min)(entry.samplePosition, last));
        movesUntil((uint32_t) at);
        clap_event_midi_sysex_t e{};
        e.header.size = sizeof(e);
        e.header.type = CLAP_EVENT_MIDI_SYSEX;
        e.header.time = (uint32_t) at;
        e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.port_index = 0;
        e.buffer = midi->sysexData(entry);
        e.size = entry.length;
        append(&e, sizeof(e));
      };
      forEachInOrder(*midi, shortMessage, sysex);
    }
    movesUntil(frames);

    for (size_t off : eventOffsets_)
      eventPtrs_.push_back(reinterpret_cast<const clap_event_header_t*>(eventStorage_.data() + off));
  }

  /** A parameter's id is the PLUGIN's numbering and need not be its position.
   *  Everything a caller sees here is indexed by position, so the two have to
   *  be kept apart -- reporting an id as an index would name the wrong knob on
   *  any plugin whose ids are not 0..n-1. */
  int indexOfParamId(clap_id id) const { return paramIndex_.find((uint32_t) id); }

  /** Bounded because it is filled from the audio thread by a plugin that can
   *  emit as many events as it likes. A host that grew this without limit
   *  would allocate in the middle of a block on the plugin's say-so. */
  static constexpr size_t kMaxEdits = 4096;

  /** Filled by whichever thread runs the plugin -- the audio thread in
   *  process(), the main thread in an idle flush -- and emptied on the main
   *  thread by drainParameterEdits(). A vector shared that way was a race. */
  detail::MpscQueue<ParamEdit, kMaxEdits> edits_;
  std::vector<ParamEdit> early_; ///< Out of edits_ before their time: see loadState().
  bool valuesStale_ = false;
  /** [main-thread] The track it is on, once the caller has said. */
  TrackInfo track_;
  bool hasTrack_ = false;
  /** [main-thread] The names are to be read again; and the caller is owed the
   *  news that something about the list reads differently. */
  bool infoStale_ = false, infoChanged_ = false;
  /** Atomic because request_flush is [thread-safe]: a plugin may ask from its
   *  own GUI or worker thread while the caller's main thread reads it. */
  std::atomic<bool> flushRequested_{false};
  /** request_restart is [thread-safe] too, and latency.changed sets it. */
  std::atomic<bool> restartRequested_{false};
  /** request_callback is [thread-safe]: a plugin asks from its audio thread
   *  to be called on the main one. Answered by serviceMainThreadCallback(). */
  std::atomic<bool> callbackRequested_{false};
  /** state.mark_dirty, [main-thread]; read by takeStateDirty(). */
  std::atomic<bool> stateDirty_{false};
  /** Inside activate(), where latency.changed() is how a plugin says what
   *  its latency now is -- not a request to be activated again. */
  bool activating_ = false;
  /** Inside deactivate(), and inside a flush() of a plugin that is not
   *  active; the parameters, and the ports, are to be read again.
   *  [main-thread], all of them. */
  bool deactivating_ = false, flushing_ = false;
  bool listStale_ = false, portsStale_ = false;
  bool saidOffline_ = false;
  std::atomic<std::thread::id> mainThread_{std::this_thread::get_id()};
  std::atomic<std::thread::id> audioThread_{std::thread::id()};
  const clap_plugin_gui_t* guiExt_ = nullptr;
  double editorScale_ = 0.0; ///< What setEditorScale() was given, 0 for nothing.
  bool editorOpen_ = false;
#if defined(__linux__)
  EditorLoop loop_;
#endif
  /** An editor is parented and shown: request_resize is answered. */
  std::atomic<bool> editorShown_{false};
  /** The size request_resize last accepted, for set_size() on the main
   *  thread; past 32768 pixels a side is no size a screen has. */
  static constexpr uint32_t kMaxEditorSide = 32768;
  std::atomic<bool> resizeWanted_{false};
  std::atomic<uint32_t> wantedWidth_{0}, wantedHeight_{0};
  /** [main-thread] What request_resize accepted, confirmed to the plugin. */
  void applyResizeRequest() {
    if (!resizeWanted_.exchange(false, std::memory_order_acq_rel)) return;
    if (!editorOpen_ || !guiExt_ || !guiExt_->set_size) return;
    guiExt_->set_size(plugin_, wantedWidth_.load(std::memory_order_relaxed),
                      wantedHeight_.load(std::memory_order_relaxed));
  }
  /** Raised by gui.closed(was_destroyed), from any thread; answered by
   *  acknowledgeLostEditor() on the main one. */
  std::atomic<bool> editorLost_{false};

  detail::LibHandle lib_ = nullptr;
  const clap_plugin_entry_t* entry_ = nullptr;
  const clap_plugin_t* plugin_ = nullptr;
  const clap_plugin_params_t* paramsExt_ = nullptr;
  clap_host_t hostFacade_{};
  std::string hostName_;
  PluginDescription desc_;
  std::vector<HostedParam> params_;
  detail::ParamIdIndex paramIndex_;

  double sampleRate_ = 48000.0;
  uint32_t maxBlock_ = 0;
  uint32_t channels_ = 2;
  bool active_ = false, processing_ = false;
  /** A reset() asked for, made by the next process(). */
  std::atomic<bool> resetPending_{false};
  bool acceptsMidi_ = false, hasAudioInput_ = true;
  /** The note port takes only CLAP's own note events, not MIDI. */
  bool notesAsClap_ = false;
  int bypassParam_ = -1;
  int64_t steadyTime_ = 0;

  std::vector<float> inStorage_, outStorage_;
  /** Every port's channel pointers, port after port; the buses index in. */
  std::vector<float*> inPtrs_, outPtrs_;
  std::vector<clap_audio_buffer_t> inBuses_, outBuses_;
  /** The audio ports as the plugin declared them: each one's width, in its
   *  own order, and which is main (-1 for none). Bounded, so a plugin that
   *  declares absurd numbers gets a host that runs out of ports, not memory. */
  static constexpr uint32_t kMaxPorts = 32, kMaxPortChannels = 64;
  bool portsDeclared_ = false;
  std::vector<uint32_t> inPortWidth_, outPortWidth_;
  int mainIn_ = 0, mainOut_ = 0;
  /** See readOrder(): for each channel of the main input the caller's, and
   *  for each of the caller's the main output's. */
  std::vector<uint32_t> callerChannel_, pluginChannel_;

  /** Storage, pointers and bus descriptions for ports of these widths. */
  void layoutPorts(const std::vector<uint32_t>& widths, std::vector<float>& storage,
                   std::vector<float*>& ptrs, std::vector<clap_audio_buffer_t>& buses) {
    size_t total = 0;
    for (uint32_t w : widths) total += w;
    storage.assign(total * maxBlock_, 0.0f);
    ptrs.assign(total, nullptr);
    for (size_t c = 0; c < total; ++c) ptrs[c] = storage.data() + c * maxBlock_;
    buses.assign(widths.size(), clap_audio_buffer_t{});
    size_t at = 0;
    for (size_t port = 0; port < widths.size(); ++port) {
      buses[port].data32 = ptrs.data() + at;
      buses[port].channel_count = widths[port];
      at += widths[port];
    }
  }

  std::vector<uint8_t> eventStorage_;
  std::vector<size_t> eventOffsets_;
  std::vector<const clap_event_header_t*> eventPtrs_;
  /** One preset, as the discovery crawl reported it. */
  struct Preset {
    std::string name;
    std::string location;
    std::string loadKey;
    uint32_t locationKind = 0;
  };
  std::vector<Preset> presets_;
  /** [main-thread] Which of them it is on, or -1; and then what the one of the
   *  user's is called that it said it was on. */
  int presetAt_ = -1;
  std::string userPreset_;

  detail::PendingParams pending_;
  /** Who is running the plugin: nobody, process() or a main-thread flush. */
  std::atomic<int> gate_{kGateFree};
  /** When the last block finished; zero until the first. */
  std::atomic<int64_t> lastProcessNs_{0};
  MidiBuffer produced_;

  /** The id of every note the plugin has begun and not ended, by channel and
   *  key. */
  static constexpr int32_t kNoId = -1, kSilent = -2;
  std::vector<int32_t> sounding_ = std::vector<int32_t>(16 * 128, kSilent);
  clap_input_events_t inEvents_{};
  clap_output_events_t outEvents_{};

  // ── The callbacks CLAP reaches back through ───────────────────────────────
  static uint32_t eventsSize(const clap_input_events_t* list) {
    return (uint32_t) static_cast<const ClapPlugin*>(list->ctx)->eventPtrs_.size();
  }
  static const clap_event_header_t* eventsGet(const clap_input_events_t* list, uint32_t index) {
    const auto* self = static_cast<const ClapPlugin*>(list->ctx);
    return index < self->eventPtrs_.size() ? self->eventPtrs_[index] : nullptr;
  }
  /** What the plugin emits, kept.
   *
   *  This used to return false and drop everything, which was the honest
   *  answer while there was nowhere to put it -- telling an arpeggiator its
   *  notes were taken when they were thrown away would have been worse. Now
   *  there is somewhere: PluginGraph routes them to another node.
   *
   *  Only 3-byte channel messages. Anything else is a dialect this host has no
   *  MidiBuffer shape for, and refusing it is still better than truncating it
   *  into something that means a different thing. */
  static bool eventsPush(const clap_output_events_t* list, const clap_event_header_t* header) {
    if (!header || header->space_id != CLAP_CORE_EVENT_SPACE_ID) return false;
    auto* self = static_cast<ClapPlugin*>(list->ctx);

    // What the plugin did to its OWN parameters -- a knob turned on its face,
    // or every knob moved at once by a preset. A host that ignores these
    // records no automation from the plugin's editor and shows stale numbers
    // afterwards, which is the failure a user reads as "the preset did not
    // load" when it loaded perfectly well.
    if (header->type == CLAP_EVENT_PARAM_VALUE) {
      const auto* e = reinterpret_cast<const clap_event_param_value_t*>(header);
      ParamEdit edit;
      edit.kind = ParamEdit::Kind::kValue;
      edit.index = self->indexOfParamId(e->param_id);
      edit.value = e->value;
      if (edit.index < 0) return false; // a parameter this host never saw
      // A meter moves in every block. Nobody turned it, and it would crowd the
      // edits somebody did make out of the queue.
      if (self->params_[(size_t) edit.index].readOnly) return true;
      return self->edits_.push(edit);   // false when full: bounded, never grown
    }
    if (header->type == CLAP_EVENT_PARAM_GESTURE_BEGIN ||
        header->type == CLAP_EVENT_PARAM_GESTURE_END) {
      const auto* e = reinterpret_cast<const clap_event_param_gesture_t*>(header);
      ParamEdit edit;
      edit.kind = header->type == CLAP_EVENT_PARAM_GESTURE_BEGIN ? ParamEdit::Kind::kGestureBegin
                                                                 : ParamEdit::Kind::kGestureEnd;
      edit.index = self->indexOfParamId(e->param_id);
      if (edit.index < 0) return false;
      if (self->params_[(size_t) edit.index].readOnly) return true; // as above
      return self->edits_.push(edit);
    }

    if (header->type == CLAP_EVENT_MIDI) {
      const auto* e = reinterpret_cast<const clap_event_midi_t*>(header);
      const int status = e->data[0];
      if (status < 0x80 || status >= 0xf0) return false;
      const MidiMessage m(status, e->data[1], e->data[2]);
      self->produced_.addEvent(m, (int) header->time);
      if (m.isNoteOn() || m.isNoteOff())
        self->sounding_[(size_t) ((m.getChannel() - 1) * 128 + m.getNoteNumber())] =
            m.isNoteOn() ? kNoId : kSilent;
      return true;
    }
    if (header->type == CLAP_EVENT_MIDI_SYSEX) {
      const auto* e = reinterpret_cast<const clap_event_midi_sysex_t*>(header);
      return e->buffer && self->produced_.addSysex(e->buffer, e->size, (int) header->time);
    }
    // CLAP hosts may also receive typed notes. Translated rather than dropped,
    // because which spelling a plugin chooses is its business and a graph
    // downstream should see the same notes either way.
    if (header->type == CLAP_EVENT_NOTE_ON || header->type == CLAP_EVENT_NOTE_OFF ||
        header->type == CLAP_EVENT_NOTE_CHOKE) {
      self->takeNote(*reinterpret_cast<const clap_event_note_t*>(header));
      return true;
    }
    return false;
  }

  /** [audio-thread] A note as CLAP says it. Which one to let go of may be said by
   *  its id alone, and -1 is whichever: every key, any channel. MIDI has only keys,
   *  so what is sounding is kept, and each of those that is meant is named. Taken
   *  for a key, -1 was the highest there is, and what was meant went on. */
  void takeNote(const clap_event_note_t& e) {
    if (e.key > 127 || e.channel > 15) return;
    const int channel = e.channel < 0 ? 0 : e.channel;
    if (e.header.type == CLAP_EVENT_NOTE_ON) {
      if (e.key < 0) return;
      const int velocity = MidiMessage::velocityFrom(e.velocity, 1);
      sounding_[(size_t) (channel * 128 + e.key)] = e.note_id < 0 ? kNoId : e.note_id;
      produced_.addEvent(MidiMessage::noteOn(channel, e.key, velocity), (int) e.header.time);
      return;
    }
    const int velocity =
        e.header.type == CLAP_EVENT_NOTE_CHOKE ? 0 : MidiMessage::velocityFrom(e.velocity);
    const auto lift = [&](int c, int k) {
      sounding_[(size_t) (c * 128 + k)] = kSilent;
      produced_.addEvent(MidiMessage::noteOff(c, k, velocity), (int) e.header.time);
    };
    bool any = false;
    for (int i = 0; i < 16 * 128; ++i) {
      const int32_t id = sounding_[(size_t) i];
      if (id == kSilent || (e.channel >= 0 && e.channel != i / 128) ||
          (e.key >= 0 && e.key != i % 128) || (e.note_id >= 0 && id >= 0 && id != e.note_id))
        continue;
      lift(i / 128, i % 128);
      any = true;
    }
    if (!any && e.key >= 0) lift(channel, e.key); // begun some other way
  }

  /** [main-thread] The plugin says its values are stale.
   *
   *  Recorded rather than acted on. Answering here would mean calling back
   *  into a plugin that is still inside its own state.load() or preset load,
   *  and re-entering a plugin during its own callback is a good way to find
   *  out which plugins never expected it. The re-read happens on the next
   *  drain, which is a plain main-thread call with nothing on the stack. */
  static void hostParamsRescan(const clap_host_t* host, clap_param_rescan_flags flags) {
    auto* self = static_cast<ClapPlugin*>(host->host_data);
    if (!self) return;
    if (flags & (CLAP_PARAM_RESCAN_VALUES | CLAP_PARAM_RESCAN_ALL)) self->valuesStale_ = true;
    // ALL says the parameters themselves changed -- their number, ids,
    // ranges -- and CLAP allows it only while the plugin is deactivated, so
    // nothing on the audio thread is reading the list. It was taken for a
    // values rescan only, and the host went on with the old list.
    if (flags & CLAP_PARAM_RESCAN_ALL) self->rescan(self->listStale_);
    // INFO is a new name or group, at once and while it plays; it was ignored,
    // and a macro renamed for what it drives kept its first name for good.
    if (flags & (CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_ALL)) self->infoStale_ = true;
    if (flags & (CLAP_PARAM_RESCAN_INFO | CLAP_PARAM_RESCAN_TEXT | CLAP_PARAM_RESCAN_ALL))
      self->infoChanged_ = true;
  }
  /** [main-thread] A list is to be read again: at once when nothing is going
   *  by it, else as soon as that is so. A plugin that says so while it runs --
   *  CLAP has it ask for a restart first -- is given the restart. */
  void rescan(bool& stale) {
    stale = true;
    if (active_ && !deactivating_) restartRequested_.store(true, std::memory_order_release);
    applyRescan();
  }
  void applyRescan() {
    if (active_ || flushing_ || !plugin_ || !(listStale_ || portsStale_)) return;
    if (listStale_) readParams();
    if (portsStale_) readPorts();
    listStale_ = portsStale_ = false;
    // Room for the events was made for the old lists: a plugin that gained
    // parameters had what was set of them dropped, the call answering true.
    reserveEvents();
  }

  static bool hostPortsRescanSupported(const clap_host_t*, uint32_t flag) {
    return (flag & ~(uint32_t) (CLAP_AUDIO_PORTS_RESCAN_NAMES | CLAP_AUDIO_PORTS_RESCAN_FLAGS |
                                CLAP_AUDIO_PORTS_RESCAN_CHANNEL_COUNT | CLAP_AUDIO_PORTS_RESCAN_PORT_TYPE |
                                CLAP_AUDIO_PORTS_RESCAN_IN_PLACE_PAIR | CLAP_AUDIO_PORTS_RESCAN_LIST)) == 0;
  }
  /** The ports were read once, at load, and a plugin that then had one more,
   *  or a wider one, was handed the buffers of the old: it read and wrote past
   *  their end. buses() asks for the names every time. */
  static void hostPortsRescan(const clap_host_t* host, uint32_t flags) {
    auto* self = host ? static_cast<ClapPlugin*>(host->host_data) : nullptr;
    if (self && (flags & ~(uint32_t) CLAP_AUDIO_PORTS_RESCAN_NAMES)) self->rescan(self->portsStale_);
  }
  static uint32_t hostNoteDialects(const clap_host_t*) {
    return CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE;
  }
  static void hostNotePortsRescan(const clap_host_t* host, uint32_t flags) {
    auto* self = host ? static_cast<ClapPlugin*>(host->host_data) : nullptr;
    if (self && (flags & CLAP_NOTE_PORTS_RESCAN_ALL)) self->rescan(self->portsStale_);
  }
  /** [thread-safe] */
  static void hostLog(const clap_host_t* host, clap_log_severity severity, const char* message) {
    const detail::PluginLogTarget* to = detail::pluginLogTarget().load(std::memory_order_acquire);
    if (!to || !message || !host || !host->host_data) return;
    // One this does not know the name of is shown rather than guessed at.
    const auto level = severity >= CLAP_LOG_DEBUG && severity <= CLAP_LOG_PLUGIN_MISBEHAVING
                           ? (PluginLogLevel) severity
                           : PluginLogLevel::kInfo;
    to->handler(to->context, static_cast<ClapPlugin*>(host->host_data)->desc_.id.c_str(), level, message);
  }

  /** [main-thread] A preset chosen in the plugin's own window, or by
   *  loadPreset(). One of the user's is a file that is in no list here. */
  static void hostPresetLoaded(const clap_host_t* host, uint32_t kind, const char* location, const char* key) {
    auto* self = static_cast<ClapPlugin*>(host->host_data);
    if (self->mainThread_.load(std::memory_order_acquire) != std::this_thread::get_id()) return;
    const std::string where = location ? location : "", which = key ? key : "";
    const auto same = [](const std::string& a, const std::string& b) {
      return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
#if defined(_WIN32)
        if ((x == '/' || x == '\\') && (y == '/' || y == '\\')) return true;
#endif
        return x == y;
      });
    };
    self->presetAt_ = -1;
    self->userPreset_.clear();
    for (size_t i = 0; i < self->presets_.size(); ++i) {
      const Preset& p = self->presets_[i];
      if (p.locationKind == kind && p.loadKey == which && same(p.location, where)) {
        self->presetAt_ = (int) i;
        return;
      }
    }
    if (kind != CLAP_PRESET_DISCOVERY_LOCATION_FILE) return;
    const size_t slash = where.find_last_of("/\\");
    std::string name = slash == std::string::npos ? where : where.substr(slash + 1);
    const size_t dot = name.rfind('.');
    self->userPreset_ = dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
  }
  /** [main-thread] Why one did not load, which goes with what else it logs. */
  static void hostPresetError(const clap_host_t* host, uint32_t, const char* location, const char*, int32_t,
                              const char* message) {
    std::string text = message && *message ? message : "a preset did not load";
    if (location && *location) text += std::string(" (") + location + ")";
    hostLog(host, CLAP_LOG_ERROR, text.c_str());
  }

  static void hostParamsClear(const clap_host_t*, clap_id, clap_param_clear_flags) {}
  /** [thread-safe] The plugin has parameter events waiting and is not being
   *  processed. Honoured on the next drain by calling params.flush(), which is
   *  the only way an edit made while the transport is stopped ever arrives. */
  static void hostParamsRequestFlush(const clap_host_t* host) {
    auto* self = static_cast<ClapPlugin*>(host->host_data);
    if (self) self->flushRequested_ = true;
  }

  /** [thread-safe] The plugin wants its editor a different size: its corner
   *  dragged, its zoom changed, a new scale.
   *
   *  The caller's window is still the caller's -- it follows the plugin
   *  through editorSize(), and resizes itself -- but the EDITOR is the
   *  plugin's, and is let change. This declined every request, so a plugin
   *  refused kept its old size, editorSize() never moved, and the caller had
   *  nothing to follow: no editor in this host could change size at all.
   *  Accepted while an editor is shown, and confirmed with set_size() on the
   *  main thread (applyResizeRequest), for a plugin that waits to be told
   *  rather than taking the size an accepted request gives it. */
  static bool hostGuiRequestResize(const clap_host_t* host, uint32_t width, uint32_t height) {
    auto* self = host ? static_cast<ClapPlugin*>(host->host_data) : nullptr;
    if (!self || !self->editorShown_.load(std::memory_order_acquire)) return false;
    if (width == 0 || height == 0 || width > kMaxEditorSide || height > kMaxEditorSide) return false;
    self->wantedWidth_.store(width, std::memory_order_relaxed);
    self->wantedHeight_.store(height, std::memory_order_relaxed);
    self->resizeWanted_.store(true, std::memory_order_release);
    return true;
  }
  static bool hostGuiRequestShow(const clap_host_t*) { return false; }
  static bool hostGuiRequestHide(const clap_host_t*) { return false; }
  static void hostGuiResizeHintsChanged(const clap_host_t*) {}
  static void hostGuiClosed(const clap_host_t* host, bool wasDestroyed) {
    // [thread-safe], so nothing here touches the editor: the main thread
    // answers on its next call. The first version cleared editorOpen_ for
    // both cases, from whatever thread this came on -- so a destroyed GUI was
    // never destroyed, the next openEditor() called create() on top of it,
    // and a merely CLOSED one (floating windows, which this host never asks
    // for) was never destroyed at all. Closed without being destroyed, the
    // GUI still exists, and closeEditor() still owes it hide and destroy.
    auto* self = static_cast<ClapPlugin*>(host->host_data);
    if (self && wasDestroyed) self->editorLost_.store(true, std::memory_order_release);
  }

#if defined(__linux__)
  // What an editor needs called, in CLAP's two halves. See EditorLoop.
  static ClapPlugin* selfOf(const clap_host_t* host) {
    return static_cast<ClapPlugin*>(host->host_data);
  }
  static short toPoll(clap_posix_fd_flags_t flags) {
    return (short) (((flags & CLAP_POSIX_FD_READ) ? POLLIN : 0) |
                    ((flags & CLAP_POSIX_FD_WRITE) ? POLLOUT : 0));
  }
  // The plugin's half is looked up when it is called: it may ask from inside
  // its own init(), before this host has been given a plugin to ask back.
  static bool hostRegisterFd(const clap_host_t* host, int fd, clap_posix_fd_flags_t flags) {
    ClapPlugin* self = selfOf(host);
    if (fd < 0) return false;
    self->loop_.watch(self, fd, toPoll(flags), [self, fd](short what) {
      const auto* ext = self->plugin_
                            ? static_cast<const clap_plugin_posix_fd_support_t*>(
                                  self->plugin_->get_extension(self->plugin_,
                                                               CLAP_EXT_POSIX_FD_SUPPORT))
                            : nullptr;
      if (!ext || !ext->on_fd) return;
      clap_posix_fd_flags_t said = 0;
      if (what & POLLIN) said |= CLAP_POSIX_FD_READ;
      if (what & POLLOUT) said |= CLAP_POSIX_FD_WRITE;
      if (what & (POLLERR | POLLHUP)) said |= CLAP_POSIX_FD_ERROR;
      ext->on_fd(self->plugin_, fd, said);
    });
    return true;
  }
  static bool hostModifyFd(const clap_host_t* host, int fd, clap_posix_fd_flags_t flags) {
    return selfOf(host)->loop_.setEvents(fd, toPoll(flags));
  }
  static bool hostUnregisterFd(const clap_host_t* host, int fd) {
    return selfOf(host)->loop_.unwatchSocket(fd);
  }
  static bool hostRegisterTimer(const clap_host_t* host, uint32_t milliseconds, clap_id* id) {
    ClapPlugin* self = selfOf(host);
    if (!id) return false;
    // Its id is not known until it is made, and it is what the call has to say.
    const auto name = std::make_shared<clap_id>(CLAP_INVALID_ID);
    *id = *name = self->loop_.every(self, (double) milliseconds, [self, name] {
      const auto* ext = self->plugin_
                            ? static_cast<const clap_plugin_timer_support_t*>(
                                  self->plugin_->get_extension(self->plugin_,
                                                               CLAP_EXT_TIMER_SUPPORT))
                            : nullptr;
      if (ext && ext->on_timer) ext->on_timer(self->plugin_, *name);
    });
    return true;
  }
  static bool hostUnregisterTimer(const clap_host_t* host, clap_id id) {
    return selfOf(host)->loop_.stopTimer((uint32_t) id);
  }
#endif

  /** [main-thread] What setTrackInfo() was last given; false before it was,
   *  which is when a plugin asks first, as it is loaded. */
  static bool hostGetTrackInfo(const clap_host_t* host, clap_track_info_t* info) {
    const auto* self = static_cast<const ClapPlugin*>(host->host_data);
    if (!info || !self->hasTrack_) return false;
    const TrackInfo& track = self->track_;
    *info = clap_track_info_t{};
    if (track.hasName) {
      info->flags |= CLAP_TRACK_INFO_HAS_TRACK_NAME;
      // Cut to the room there is, between two characters and not inside one.
      size_t n = (std::min)(track.name.size(), (size_t) CLAP_NAME_SIZE - 1);
      if (n < track.name.size())
        while (n > 0 && ((unsigned char) track.name[n] & 0xC0u) == 0x80u) --n;
      std::memcpy(info->name, track.name.data(), n);
    }
    if (track.hasColour) {
      info->flags |= CLAP_TRACK_INFO_HAS_TRACK_COLOR;
      info->color.alpha = track.alpha;
      info->color.red = track.red;
      info->color.green = track.green;
      info->color.blue = track.blue;
    }
    if (track.audioChannelCount >= 0) {
      info->flags |= CLAP_TRACK_INFO_HAS_AUDIO_CHANNEL;
      info->audio_channel_count = track.audioChannelCount;
      info->audio_port_type = track.audioChannelCount == 1   ? CLAP_PORT_MONO
                              : track.audioChannelCount == 2 ? CLAP_PORT_STEREO
                                                             : nullptr;
    }
    if (track.isReturnTrack) info->flags |= CLAP_TRACK_INFO_IS_FOR_RETURN_TRACK;
    if (track.isBus) info->flags |= CLAP_TRACK_INFO_IS_FOR_BUS;
    if (track.isMaster) info->flags |= CLAP_TRACK_INFO_IS_FOR_MASTER;
    return true;
  }

  static const void* hostGetExtension(const clap_host_t*, const char* id) {
    if (id && (std::strcmp(id, CLAP_EXT_TRACK_INFO) == 0 || std::strcmp(id, CLAP_EXT_TRACK_INFO_COMPAT) == 0)) {
      static const clap_host_track_info_t ext = {hostGetTrackInfo};
      return &ext;
    }
#if defined(__linux__)
    if (id && std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT) == 0) {
      static const clap_host_posix_fd_support_t ext = {hostRegisterFd, hostModifyFd,
                                                       hostUnregisterFd};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_TIMER_SUPPORT) == 0) {
      static const clap_host_timer_support_t ext = {hostRegisterTimer, hostUnregisterTimer};
      return &ext;
    }
#endif
    if (id && std::strcmp(id, CLAP_EXT_GUI) == 0) {
      static const clap_host_gui_t ext = {hostGuiResizeHintsChanged, hostGuiRequestResize,
                                          hostGuiRequestShow, hostGuiRequestHide, hostGuiClosed};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_PARAMS) == 0) {
      static const clap_host_params_t ext = {hostParamsRescan, hostParamsClear,
                                             hostParamsRequestFlush};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) {
      static const clap_host_audio_ports_t ext = {hostPortsRescanSupported, hostPortsRescan};
      return &ext;
    }
    if (id && (std::strcmp(id, CLAP_EXT_SURROUND) == 0 || std::strcmp(id, CLAP_EXT_SURROUND_COMPAT) == 0)) {
      // Nothing to do when it changes: it does so inactive, and prepare()
      // asks each time.
      static const clap_host_surround_t ext = {[](const clap_host_t*) {}};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) {
      static const clap_host_note_ports_t ext = {hostNoteDialects, hostNotePortsRescan};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_LOG) == 0) {
      static const clap_host_log_t ext = {hostLog};
      return detail::pluginLogTarget().load(std::memory_order_acquire) ? &ext : nullptr;
    }
    if (id && (std::strcmp(id, CLAP_EXT_PRESET_LOAD) == 0 || std::strcmp(id, CLAP_EXT_PRESET_LOAD_COMPAT) == 0)) {
      static const clap_host_preset_load_t ext = {hostPresetError, hostPresetLoaded};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_THREAD_CHECK) == 0) {
      static const clap_host_thread_check_t ext = {hostIsMainThread, hostIsAudioThread};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_LATENCY) == 0) {
      static const clap_host_latency_t ext = {hostLatencyChanged};
      return &ext;
    }
    if (id && std::strcmp(id, CLAP_EXT_STATE) == 0) {
      static const clap_host_state_t ext = {hostMarkDirty};
      return &ext;
    }
    return nullptr;
  }
  /** [thread-safe] The plugin needs deactivating and activating again --
   *  above all because its latency moved, which CLAP only lets it change
   *  while inactive. This did nothing, so a plugin with an oversampling
   *  switch kept the latency it was activated with for good. Recorded, for
   *  whoever owns the plugin to act on from the main thread. */
  static void hostRequestRestart(const clap_host_t* host) {
    if (host && host->host_data)
      static_cast<ClapPlugin*>(host->host_data)->restartRequested_.store(true, std::memory_order_release);
  }
  /** [main-thread & being-activated] The latency changed. CLAP allows that
   *  only inside activate(), and latencySamples() asks the plugin every time,
   *  so there it needs nothing. It was taken for a restart request: every
   *  plugin that announces its latency as it activates -- the SDK's own do --
   *  asked to be restarted by every prepare, the restart's own included.
   *  Said in deactivate() it is asked for after the activate() that follows.
   *  Anywhere else, where the format does not allow it, it still asks. */
  static void hostLatencyChanged(const clap_host_t* host) {
    auto* self = host ? static_cast<ClapPlugin*>(host->host_data) : nullptr;
    if (self && (self->activating_ || self->deactivating_)) return;
    hostRequestRestart(host);
  }
  /** [thread-safe] CLAP asks every host for these: a plugin that checks where
   *  it is called from has no other way to know. */
  static bool hostIsMainThread(const clap_host_t* host) {
    return host && host->host_data &&
           static_cast<ClapPlugin*>(host->host_data)->mainThread_.load(std::memory_order_acquire) ==
               std::this_thread::get_id();
  }
  static bool hostIsAudioThread(const clap_host_t* host) {
    return host && host->host_data &&
           static_cast<ClapPlugin*>(host->host_data)->audioThread_.load(std::memory_order_acquire) ==
               std::this_thread::get_id();
  }
  static void hostRequestProcess(const clap_host_t*) {}
  static void hostRequestCallback(const clap_host_t* host) {
    if (host && host->host_data)
      static_cast<ClapPlugin*>(host->host_data)->callbackRequested_.store(true, std::memory_order_release);
  }
  static void hostMarkDirty(const clap_host_t* host) {
    if (host && host->host_data)
      static_cast<ClapPlugin*>(host->host_data)->stateDirty_.store(true, std::memory_order_release);
  }

  void wireCallbacks() {
    inEvents_.ctx = this;
    inEvents_.size = eventsSize;
    inEvents_.get = eventsGet;
    outEvents_.ctx = this;
    outEvents_.try_push = eventsPush;

    hostFacade_.clap_version = CLAP_VERSION;
    hostFacade_.host_data = this;
    // A copy of its own: the plugin reads the pointer for as long as it
    // lives, and setHostName() may change the original meanwhile.
    hostName_ = hostName();
    hostFacade_.name = hostName_.c_str();
    hostFacade_.vendor = "Sonorie";
    hostFacade_.url = "";
    hostFacade_.version = "1.0";
    hostFacade_.get_extension = hostGetExtension;
    hostFacade_.request_restart = hostRequestRestart;
    hostFacade_.request_process = hostRequestProcess;
    hostFacade_.request_callback = hostRequestCallback;
  }

  /** Walk the preset-discovery factory and record what it declares.
   *
   *  This is the most indirect of the three formats by a distance. The factory
   *  lives at the ENTRY, not on the plugin, so a host asks the module what
   *  preset PROVIDERS it has, creates each one with an indexer of its own,
   *  lets the provider declare LOCATIONS through that indexer, and only then
   *  asks each location for its metadata -- which arrives through a third
   *  callback object. Four objects to learn a plugin ships three presets.
   *
   *  A location is either inside the plugin (a container: every preset has a
   *  load key) or on disk. A FILE location that is a folder is the HOST's to
   *  crawl -- every file in it of a type the provider declared, folders
   *  inside it too -- and each file is asked about on its own: one preset,
   *  no load key, named by the provider or else by the file. This read only
   *  containers, and passed a folder's path to get_metadata as if it were a
   *  preset, which is how a plugin whose presets are files (the SDK's own,
   *  user_presets.h) came to publish none.
   *
   *  Done once at load, on the main thread, because every step of it can
   *  allocate and read files. */
  void crawlPresets(const char* pluginId) {
    if (!entry_ || !pluginId) return;
    const auto* factory = static_cast<const clap_preset_discovery_factory_t*>(
        entry_->get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID));
    if (!factory)
      factory = static_cast<const clap_preset_discovery_factory_t*>(
          entry_->get_factory(CLAP_PRESET_DISCOVERY_FACTORY_ID_COMPAT));
    if (!factory) return;

    struct Crawl {
      std::vector<Preset>* into = nullptr;
      const char* wantPluginId = nullptr;
      std::vector<clap_preset_discovery_location_t> locations;
      std::vector<std::string> locationStrings;
      std::vector<std::string> locationNames;
      // The preset being described right now. begin_preset names it and the
      // calls that follow describe it, so this holds the one in progress.
      std::string pendingName, pendingKey;
      bool pendingWanted = false;
      /** Whether it named any plugin, and whether this was one of them. */
      bool saidWhose = false, ours = false;
      uint32_t currentKind = 0;
      std::string currentLocation;
      /** The file types the provider declared, with their dots. */
      std::vector<std::string> extensions;

      /** The preset being described is finished: keep it if it is ours. A
       *  container's needs its load key; a file's is the file. */
      void commit() {
        const bool file = currentKind == CLAP_PRESET_DISCOVERY_LOCATION_FILE;
        if (pendingWanted && (ours || !saidWhose) && (!pendingKey.empty() || file)) {
          std::string name = pendingName;
          if (name.empty() && file) {
            name = fileName(currentLocation);
            const std::string ext = fileExtension(name);
            if (!ext.empty()) name.resize(name.size() - ext.size());
          }
          into->push_back({name, currentLocation, pendingKey, currentKind});
        }
        pendingWanted = saidWhose = ours = false;
        pendingName.clear();
        pendingKey.clear();
      }
    } crawl;
    crawl.into = &presets_;
    crawl.wantPluginId = pluginId;

    clap_preset_discovery_indexer_t indexer{};
    indexer.clap_version = CLAP_VERSION;
    indexer.name = hostName_.c_str();
    indexer.vendor = "Sonorie";
    indexer.url = "";
    indexer.version = "1.0";
    indexer.indexer_data = &crawl;
    indexer.declare_filetype = [](const clap_preset_discovery_indexer_t* self,
                                  const clap_preset_discovery_filetype_t* type) {
      auto* c = static_cast<Crawl*>(self->indexer_data);
      if (c && type && type->file_extension && type->file_extension[0])
        c->extensions.push_back(std::string(".") + type->file_extension);
      return true;
    };
    indexer.declare_soundpack = [](const clap_preset_discovery_indexer_t*,
                                   const clap_preset_discovery_soundpack_t*) { return true; };
    indexer.get_extension = [](const clap_preset_discovery_indexer_t*, const char*) -> const void* {
      return nullptr;
    };
    indexer.declare_location = [](const clap_preset_discovery_indexer_t* self,
                                  const clap_preset_discovery_location_t* location) {
      auto* c = static_cast<Crawl*>(self->indexer_data);
      if (!c || !location) return false;
      // The strings are the PROVIDER's and are only guaranteed for the length
      // of this call, so they are copied before anything else happens.
      c->locationStrings.push_back(location->location ? location->location : "");
      c->locationNames.push_back(location->name ? location->name : "");
      clap_preset_discovery_location_t copy = *location;
      copy.location = nullptr; // resolved from the copies below, by index
      copy.name = nullptr;
      c->locations.push_back(copy);
      return true;
    };

    clap_preset_discovery_metadata_receiver_t receiver{};
    receiver.receiver_data = &crawl;
    receiver.on_error = [](const clap_preset_discovery_metadata_receiver_t*, int32_t,
                           const char*) {};
    receiver.begin_preset = [](const clap_preset_discovery_metadata_receiver_t* self,
                               const char* name, const char* loadKey) {
      auto* c = static_cast<Crawl*>(self->receiver_data);
      if (!c) return false;
      // Whatever the previous preset was, it is finished: commit it before
      // starting another, or the last one described is the only one kept.
      c->commit();
      c->pendingName = name ? name : "";
      c->pendingKey = loadKey ? loadKey : "";
      // A preset with no plugin id declared belongs to whatever is crawling
      // it; add_plugin_id narrows that if the provider bothers to say.
      c->pendingWanted = true;
      return true;
    };
    receiver.add_plugin_id = [](const clap_preset_discovery_metadata_receiver_t* self,
                                const clap_universal_plugin_id_t* id) {
      auto* c = static_cast<Crawl*>(self->receiver_data);
      if (!c || !id || !id->id) return;
      // A provider may list presets for several plugins in one location. Only
      // the ones naming THIS plugin are ours; taking the rest would put
      // another product's presets in this one's menu. One preset may be for
      // several, in any order: naming another used to lose it for this one.
      c->saidWhose = true;
      if (std::strcmp(id->id, c->wantPluginId) == 0 &&
          (!id->abi || std::strcmp(id->abi, "clap") == 0))
        c->ours = true;
    };
    receiver.set_soundpack_id = [](const clap_preset_discovery_metadata_receiver_t*,
                                   const char*) {};
    receiver.set_flags = [](const clap_preset_discovery_metadata_receiver_t*, uint32_t) {};
    receiver.add_creator = [](const clap_preset_discovery_metadata_receiver_t*, const char*) {};
    receiver.set_description = [](const clap_preset_discovery_metadata_receiver_t*,
                                  const char*) {};
    receiver.set_timestamps = [](const clap_preset_discovery_metadata_receiver_t*, clap_timestamp,
                                 clap_timestamp) {};
    receiver.add_feature = [](const clap_preset_discovery_metadata_receiver_t*, const char*) {};
    receiver.add_extra_info = [](const clap_preset_discovery_metadata_receiver_t*, const char*,
                                 const char*) {};

    const uint32_t providers =
        detail::heldCount(factory->count(factory), detail::kMaxPluginsPerFile);
    for (uint32_t i = 0; i < providers; ++i) {
      const clap_preset_discovery_provider_descriptor_t* pd =
          factory->get_descriptor(factory, i);
      if (!pd || !pd->id) continue;
      const clap_preset_discovery_provider_t* provider =
          factory->create(factory, &indexer, pd->id);
      if (!provider) continue;
      if (provider->init(provider)) {
        auto describe = [&](uint32_t kind, const std::string& location) {
          crawl.currentKind = kind;
          crawl.currentLocation = location;
          crawl.pendingWanted = false;
          crawl.pendingKey.clear();
          crawl.pendingName.clear();
          provider->get_metadata(provider, kind, location.empty() ? nullptr : location.c_str(),
                                 &receiver);
          // The last preset described has no begin_preset after it to commit
          // it, so it is committed here.
          crawl.commit();
        };
        // A folder's files, and its folders' -- sorted, so the order is the
        // same on every filesystem, and only so deep, so a link back up the
        // tree cannot keep this walking.
        std::function<void(const std::string&, int)> walk = [&](const std::string& folder, int depth) {
          for (const FileEntry& e : listDirectory(folder, crawl.extensions)) {
            if (e.isDirectory) {
              if (depth < 8) walk(e.path, depth + 1);
            } else {
              describe(CLAP_PRESET_DISCOVERY_LOCATION_FILE, e.path);
            }
          }
        };
        for (size_t k = 0; k < crawl.locations.size(); ++k) {
          const uint32_t kind = crawl.locations[k].kind;
          const std::string& where = crawl.locationStrings[k];
          if (kind == CLAP_PRESET_DISCOVERY_LOCATION_FILE && isDirectory(where)) walk(where, 0);
          else describe(kind, where);
        }
      }
      provider->destroy(provider);
      crawl.locations.clear();
      crawl.locationStrings.clear();
      crawl.locationNames.clear();
      crawl.extensions.clear();
    }
  }

  /** [main-thread] The parameter list, read again from scratch.
   *
   *  Edits still waiting for the caller's drain name places in the list
   *  being replaced, so they go with it. A plugin going from 250 parameters
   *  to 10 (CLAP_PARAM_RESCAN_ALL, after a state load) handed the caller
   *  edits for places 10 to 249 of a list now 10 long, and a caller looking
   *  each one up read past its end. The values worth knowing are reported
   *  again: ALL marks every value stale, and the next drain re-reads them.
   *  Popped here, on the main thread, which is the queue's one consumer --
   *  CLAP allows ALL only while the plugin is inactive, so nothing pushes. */
  void readParams() {
    ParamEdit stale;
    while (edits_.pop(stale)) {
    }
    // And what the caller set and no block has delivered yet, by place as
    // well: it goes to the same parameter wherever that is now.
    std::vector<std::pair<uint32_t, double>> waiting;
    pending_.take([&](size_t i, double value) { waiting.push_back({params_[i].id, value}); });
    params_.clear();
    bypassParam_ = -1;
    paramsExt_ = static_cast<const clap_plugin_params_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_PARAMS));
    if (paramsExt_) {
      const uint32_t n = detail::heldCount(paramsExt_->count(plugin_), detail::kMaxParameters);
      params_.reserve(n < 4096 ? n : 4096); // past that, grown as the plugin proves it
      for (uint32_t i = 0; i < n; ++i) {
        clap_param_info_t info{};
        if (!paramsExt_->get_info(plugin_, i, &info)) continue;
        HostedParam p;
        p.id = (uint32_t) info.id;
        p.name = detail::fixedString(info.name);
        p.module = detail::fixedString(info.module);
        p.minValue = info.min_value;
        p.maxValue = info.max_value;
        p.defaultValue = info.default_value;
        p.stepped = (info.flags & CLAP_PARAM_IS_STEPPED) != 0;
        p.readOnly = (info.flags & CLAP_PARAM_IS_READONLY) != 0;
        p.automatable = !p.readOnly && (info.flags & CLAP_PARAM_IS_AUTOMATABLE) != 0;
        p.hidden = (info.flags & CLAP_PARAM_IS_HIDDEN) != 0;
        // Found by its FLAG. Which index carries the bypass is the plugin's
        // business, and looking for a parameter NAMED "Bypass" would find a
        // knob that merely happens to be called that.
        if (info.flags & CLAP_PARAM_IS_BYPASS) bypassParam_ = (int) params_.size();
        params_.push_back(p);
      }
    }
    paramIndex_.build(params_); // even empty: an old index must not outlive its list
    pending_.reset(params_.size());
    for (const auto& w : waiting) {
      const int at = paramIndex_.find(w.first);
      if (at >= 0) pending_.post((size_t) at, w.second);
    }
  }

  void readCapabilities() {
    readParams();
    readPorts();
  }

  /** [main-thread, not active] The note port and the audio ports, as the
   *  plugin declares them now. */
  void readPorts() {
    const auto* notePorts = static_cast<const clap_plugin_note_ports_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_NOTE_PORTS));
    // The dialect the plugin's note port speaks. A host must send a port only
    // what it declares, and this one sent MIDI to every port -- a plugin
    // whose port speaks only CLAP's dialect heard no notes at all. MIDI where
    // the port takes it, as before; CLAP note events where it takes only
    // those; and a port that will not describe itself gets MIDI, as it did.
    acceptsMidi_ = notesAsClap_ = false;
    if (notePorts && notePorts->count(plugin_, true) > 0) {
      clap_note_port_info_t port{};
      if (notePorts->get(plugin_, 0, true, &port)) {
        const bool midi =
            (port.supported_dialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE)) != 0;
        acceptsMidi_ = midi;
        notesAsClap_ = !midi && (port.supported_dialects & CLAP_NOTE_DIALECT_CLAP) != 0;
      } else {
        acceptsMidi_ = true;
      }
    }
    const auto* audioPorts = static_cast<const clap_plugin_audio_ports_t*>(
        plugin_->get_extension(plugin_, CLAP_EXT_AUDIO_PORTS));
    portsDeclared_ = audioPorts != nullptr;
    inPortWidth_.clear();
    outPortWidth_.clear();
    mainIn_ = mainOut_ = 0;
    if (audioPorts) {
      for (int dir = 0; dir < 2; ++dir) {
        const bool isInput = dir == 0;
        std::vector<uint32_t>& widths = isInput ? inPortWidth_ : outPortWidth_;
        int& main = isInput ? mainIn_ : mainOut_;
        main = -1;
        const uint32_t n = (std::min)(audioPorts->count(plugin_, isInput), kMaxPorts);
        for (uint32_t i = 0; i < n; ++i) {
          clap_audio_port_info_t info{};
          // A port that will not describe itself is still a port: it keeps
          // its index, with no channels.
          const bool described = audioPorts->get(plugin_, i, isInput, &info);
          widths.push_back(described ? (std::min)(info.channel_count, kMaxPortChannels) : 0u);
          if (main < 0 && described && (info.flags & CLAP_AUDIO_PORT_IS_MAIN)) main = (int) i;
        }
        // The spec puts a main port first; one that flags none still has
        // the caller's audio routed to its first port rather than nowhere.
        if (main < 0 && !widths.empty()) main = 0;
      }
    }
    hasAudioInput_ = !audioPorts || !inPortWidth_.empty();
  }
};

namespace detail {

/** A VST3 session blob that carries the controller's own state as well as
 *  the component's: this, then the component's length and bytes, then the
 *  controller's, lengths as 64-bit little-endian. A blob without it is the
 *  component's state alone -- what a plugin with no controller state saves,
 *  and every session saved before the controller's was kept. */
constexpr uint8_t kVst3StateFrame[8] = {'S', 'o', 'n', 'V', 'S', 'T', '3', 1};

/** The two states as one blob, or the component's as it is when the
 *  controller has none: nothing to frame, and the blob every host reads. */
inline void joinVst3State(std::vector<uint8_t> component, const std::vector<uint8_t>& controller,
                          std::vector<uint8_t>& out) {
  if (controller.empty()) {
    out.swap(component);
    return;
  }
  out.clear();
  auto putLength = [&out](uint64_t n) {
    for (int i = 0; i < 8; ++i) out.push_back((uint8_t) (n >> (8 * i)));
  };
  out.insert(out.end(), kVst3StateFrame, kVst3StateFrame + sizeof(kVst3StateFrame));
  putLength(component.size());
  out.insert(out.end(), component.begin(), component.end());
  putLength(controller.size());
  out.insert(out.end(), controller.begin(), controller.end());
}

/** A blob taken apart again: framed, the two states; otherwise all of it is
 *  the component's, and the answer false. A frame whose lengths do not add up
 *  is read as a component's state that happens to start with the same bytes. */
inline bool splitVst3State(const uint8_t* data, size_t size, std::vector<uint8_t>& component,
                           std::vector<uint8_t>& controller) {
  component.clear();
  controller.clear();
  if (size >= sizeof(kVst3StateFrame) + 16 &&
      std::memcmp(data, kVst3StateFrame, sizeof(kVst3StateFrame)) == 0) {
    auto getLength = [data](size_t at) {
      uint64_t n = 0;
      for (int i = 0; i < 8; ++i) n |= (uint64_t) data[at + (size_t) i] << (8 * i);
      return n;
    };
    const size_t head = sizeof(kVst3StateFrame);
    const uint64_t componentSize = getLength(head);
    if (componentSize <= size - head - 16) {
      const size_t controllerAt = head + 8 + (size_t) componentSize;
      const uint64_t controllerSize = getLength(controllerAt);
      if (controllerSize == size - controllerAt - 8) {
        component.assign(data + head + 8, data + controllerAt);
        controller.assign(data + controllerAt + 8, data + size);
        return true;
      }
    }
  }
  component.assign(data, data + size);
  return false;
}

} // namespace detail

#if defined(SONORE_HOST_VST3)

// ── The VST3 side ────────────────────────────────────────────────────────────
//
// A different shape from CLAP in every respect that matters to a host.
//
//   * The module is usually a BUNDLE -- a directory whose real binary lives at
//     Contents/<arch>/<name> -- rather than the file the user points at. A
//     scanner that only opens files finds almost nothing in a real VST3 folder.
//   * Objects are COM-style: created through a factory by class id, reference
//     counted, and queried for interfaces rather than having extensions.
//   * The processor and the editor are two objects that may or may not be the
//     same one, and a host has to handle both cases.
//   * MIDI does not arrive as MIDI. Notes are typed events; control change and
//     pitch bend are parameter changes on ids published through IMidiMapping,
//     which this host looks up and uses -- the same route our own wrapper
//     publishes on the other side.

/** The folder inside a bundle's Contents that holds the binary THIS host can
 *  load: the VST3 module layout's name for the architecture the host was
 *  built for. It was x86_64 always, so a 32-bit host, or one built for ARM64
 *  -- Windows on Snapdragon, Linux on a Raspberry Pi -- looked in the x86_64
 *  folder and found nothing it could load. */
inline const char* vst3ArchFolder() {
#if defined(_WIN32)
#if defined(_M_ARM64EC)
  return "arm64ec-win";
#elif defined(_M_ARM64)
  return "arm64-win";
#elif defined(_M_IX86)
  return "x86-win";
#else
  return "x86_64-win";
#endif
#elif defined(__APPLE__)
  return "MacOS"; // one universal binary
#else
#if defined(__aarch64__)
  return "aarch64-linux";
#elif defined(__arm__)
  return "armv7l-linux";
#elif defined(__i386__)
  return "i386-linux";
#else
  return "x86_64-linux";
#endif
#endif
}

/** Where the real binary lives inside a .vst3, which may be a plain file. */
inline std::string vst3BinaryPath(const std::string& given) {
  const std::string path = detail::withoutTrailingSlash(given);
#if defined(_WIN32)
  const char* arch = vst3ArchFolder();
  const char* leafSuffix = ".vst3";
#elif defined(__APPLE__)
  const char* arch = vst3ArchFolder();
  const char* leafSuffix = "";
#else
  const char* arch = vst3ArchFolder();
  const char* leafSuffix = ".so";
#endif
  // A bare file is already the binary; this is what our own build produces and
  // what many Linux plugins ship.
  bool isDirectory = false;
#if defined(_WIN32)
  const DWORD attrs = GetFileAttributesW(pathio::widenPath(path.c_str()).c_str());
  isDirectory = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
  struct stat st {};
  isDirectory = stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
  if (!isDirectory) return path;

#if defined(__APPLE__)
  // Its Info.plist names the binary, which keeps its name when somebody renames
  // the folder.
  const std::string named = detail::MacBundle(path).binary();
  if (!named.empty()) return named;
#endif

  // Otherwise it is a bundle, and the leaf name is the folder's own name minus
  // the extension.
  size_t slash = path.find_last_of("/\\");
  std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
  if (detail::hasExtension(leaf, ".vst3"))
    leaf = leaf.substr(0, leaf.size() - 5);
#if defined(_WIN32)
  const std::string own = path + "\\Contents\\" + arch + "\\" + leaf + leafSuffix;
#if defined(_M_ARM64) || defined(_M_ARM64EC)
  // An ARM64 process also loads an ARM64X binary, which the layout keeps in
  // a folder of its own: the one there is, when there is no plain one.
  if (GetFileAttributesW(pathio::widenPath(own.c_str()).c_str()) == INVALID_FILE_ATTRIBUTES) {
    const std::string arm64x = path + "\\Contents\\arm64x-win\\" + leaf + leafSuffix;
    if (GetFileAttributesW(pathio::widenPath(arm64x.c_str()).c_str()) != INVALID_FILE_ATTRIBUTES) return arm64x;
  }
#endif
  return own;
#else
  return path + "/Contents/" + arch + "/" + leaf + leafSuffix;
#endif
}

namespace detail {

inline bool sameTuid(const Steinberg_TUID a, const Steinberg_TUID b) {
  return std::memcmp(a, b, sizeof(Steinberg_TUID)) == 0;
}

/** Call the module's init symbol, which is named differently on every
 *  platform and which a plugin is entitled to refuse. */
inline bool vst3ModuleInit(LibHandle lib, const std::string& path) {
  (void) path; // the Mac's wants it
#if defined(_WIN32)
  auto init = (bool (*)()) libSymbol(lib, "InitDll");
  return !init || init(); // absent is legal; failing is not
#elif defined(__APPLE__)
  auto init = (bool (*)(void*)) libSymbol(lib, "bundleEntry");
  // The bundle itself. Steinberg's entry code given null says yes and starts
  // nothing: InitModule() is never called. It retains what it is given.
  const detail::MacBundle bundle(detail::withoutTrailingSlash(path));
  return !init || init(bundle.ref());
#else
  // The library's own handle: the VST3 SDK keeps it to find the module's
  // path and resources. It was passed null.
  auto init = (bool (*)(void*)) libSymbol(lib, "ModuleEntry");
  return !init || init(lib);
#endif
}

/** ...and its exit, once for every init that SUCCEEDED and never otherwise.
 *  Only ExitDll was ever looked up, so on macOS and Linux a module was never
 *  told it was leaving; and it was called after an InitDll that had refused,
 *  telling a module that never started to shut down. */
inline void vst3ModuleExit(LibHandle lib) {
#if defined(_WIN32)
  if (auto exitFn = (bool (*)()) libSymbol(lib, "ExitDll")) exitFn();
#elif defined(__APPLE__)
  if (auto exitFn = (bool (*)()) libSymbol(lib, "bundleExit")) exitFn();
#else
  if (auto exitFn = (bool (*)()) libSymbol(lib, "ModuleExit")) exitFn();
#endif
}

/** [main-thread] The two above, once for each module however many use it. False
 *  if it refused to start, and then no exit is owed. */
inline bool vst3ModuleAcquire(LibHandle lib, const std::string& path) {
  std::lock_guard<std::mutex> guard(detail::clapEntryLock());
  for (detail::ModuleCount& c : detail::moduleCounts())
    if (c.lib == lib) {
      ++c.users;
      return true;
    }
  if (!vst3ModuleInit(lib, path)) return false;
  detail::moduleCounts().push_back({lib, 1});
  return true;
}
/** [main-thread] Before the library is closed. */
inline void vst3ModuleRelease(LibHandle lib) {
  std::lock_guard<std::mutex> guard(detail::clapEntryLock());
  auto& counts = detail::moduleCounts();
  for (size_t i = 0; i < counts.size(); ++i)
    if (counts[i].lib == lib) {
      if (--counts[i].users == 0) {
        vst3ModuleExit(lib);
        counts.erase(counts.begin() + (long) i);
      }
      return;
    }
}

/** Open a .vst3 and read its factory's class list without instantiating
 *  anything. Shared by the scanner and the loader so the two cannot drift.
 *  False when the module did not start and may another time. */
template <typename OnClass>
inline bool withVst3Factory(const std::string& path, OnClass&& onClass) {
  const std::string binary = vst3BinaryPath(path);
  LibHandle lib = openLib(binary.c_str());
  if (!lib) return !mayLoadLater(binary.c_str());
  const bool entered = vst3ModuleAcquire(lib, path);
  bool started = entered;
  if (entered) {
    auto getFactory = (Steinberg_IPluginFactory * (*) ()) libSymbol(lib, "GetPluginFactory");
    if (getFactory) {
      started = false;
      if (Steinberg_IPluginFactory* factory = getFactory()) {
        started = true;
        const Steinberg_int32 count = (Steinberg_int32) detail::heldCount(
            factory->lpVtbl->countClasses(factory), detail::kMaxPluginsPerFile);
        for (Steinberg_int32 i = 0; i < count; ++i) {
          Steinberg_PClassInfo info{};
          if (factory->lpVtbl->getClassInfo(factory, i, &info) != Steinberg_kResultOk) continue;
          // Only audio processors. A module also publishes its CONTROLLER as a
          // class, and a scanner that listed those would show every plugin
          // twice -- once as itself and once as its own user interface.
          if (std::strcmp(info.category, "Audio Module Class") != 0) continue;
          onClass(factory, info);
        }
        factory->lpVtbl->release(factory);
      }
    }
  }
  if (entered) vst3ModuleRelease(lib);
  closeLib(lib);
  return started;
}

// ── The COM objects a host has to provide ────────────────────────────────────
//
// VST3 does not take a callback; it takes objects. Parameter automation
// arrives as an IParameterChanges holding one IParamValueQueue per parameter,
// and events as an IEventList. These are the smallest honest implementations:
// stack-lifetime, no reference counting to speak of, and no allocation once
// the vectors behind them are reserved.

/** IParamValueQueue: one parameter's points for this block, at sample
 *  offsets inside it. Kept in a vector reserved before processing, so a
 *  block's automation allocates nothing. */
struct ParamQueue {
  struct Point {
    Steinberg_int32 offset = 0;
    double value = 0.0;
  };
  Steinberg_Vst_IParamValueQueueVtbl* lpVtbl = nullptr;
  Steinberg_Vst_ParamID id = 0;
  double value = 0.0;            // the one point, at the start of the block...
  const Point* points = nullptr; // ...or these, when there are any
  Steinberg_int32 count = 0;
};

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE hostQueryNoInterface(void*, const Steinberg_TUID,
                                                                     void** obj) {
  if (obj) *obj = nullptr;
  return Steinberg_kNoInterface;
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE hostAddRefStatic(void*) { return 1; }
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE hostReleaseStatic(void*) { return 1; }

inline Steinberg_Vst_ParamID SMTG_STDMETHODCALLTYPE pqGetId(void* self) {
  return static_cast<ParamQueue*>(self)->id;
}
inline Steinberg_int32 SMTG_STDMETHODCALLTYPE pqGetPointCount(void* self) {
  const auto* queue = static_cast<ParamQueue*>(self);
  return queue->points ? queue->count : 1;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE pqGetPoint(void* self, Steinberg_int32 index,
                                                           Steinberg_int32* offset,
                                                           Steinberg_Vst_ParamValue* value) {
  const auto* queue = static_cast<ParamQueue*>(self);
  if (index < 0 || index >= pqGetPointCount(self) || !offset || !value) return Steinberg_kResultFalse;
  // A parameter is block-granular, like every other automation path in this
  // SDK; a MIDI controller is a message, heard where it was played.
  *offset = queue->points ? queue->points[index].offset : 0;
  *value = queue->points ? queue->points[index].value : queue->value;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE pqAddPoint(void*, Steinberg_int32,
                                                           Steinberg_Vst_ParamValue,
                                                           Steinberg_int32*) {
  return Steinberg_kNotImplemented; // a plugin does not write into the host's queue
}

inline Steinberg_Vst_IParamValueQueueVtbl* paramQueueVtbl() {
  static Steinberg_Vst_IParamValueQueueVtbl v = {
      hostQueryNoInterface, hostAddRefStatic, hostReleaseStatic,
      pqGetId,              pqGetPointCount,  pqGetPoint,
      pqAddPoint,
  };
  return &v;
}

/** IParameterChanges, the host's side: every parameter queue this block
 *  carries into process() as ProcessData::inputParameterChanges. */
struct ParameterChanges {
  Steinberg_Vst_IParameterChangesVtbl* lpVtbl = nullptr;
  std::vector<ParamQueue>* queues = nullptr;
};

inline Steinberg_int32 SMTG_STDMETHODCALLTYPE pcCount(void* self) {
  auto* pc = static_cast<ParameterChanges*>(self);
  return pc->queues ? (Steinberg_int32) pc->queues->size() : 0;
}
inline Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE pcGetData(void* self,
                                                                        Steinberg_int32 index) {
  auto* pc = static_cast<ParameterChanges*>(self);
  if (!pc->queues || index < 0 || index >= (Steinberg_int32) pc->queues->size()) return nullptr;
  return (Steinberg_Vst_IParamValueQueue*) &(*pc->queues)[(size_t) index];
}
inline Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE
pcAddData(void*, const Steinberg_Vst_ParamID*, Steinberg_int32*) {
  return nullptr; // the plugin does not add to the host's own list
}

inline Steinberg_Vst_IParameterChangesVtbl* paramChangesVtbl() {
  static Steinberg_Vst_IParameterChangesVtbl v = {
      hostQueryNoInterface, hostAddRefStatic, hostReleaseStatic,
      pcCount,              pcGetData,        pcAddData,
  };
  return &v;
}

/** The other direction: what the PROCESSOR changed during a block -- a meter
 *  it publishes as a read-only parameter, a value its DSP moved. Only the
 *  last point of each is kept, because this host is block-granular and what
 *  the controller and the caller need is where the value ended. */
struct OutParamQueue {
  Steinberg_Vst_IParamValueQueueVtbl* lpVtbl = nullptr;
  Steinberg_Vst_ParamID id = 0;
  double value = 0.0;
  Steinberg_int32 offset = 0;
  Steinberg_int32 points = 0;
  /** Index into the host's parameter list, or -1 for one it does not list. */
  int listed = -1;
};

inline Steinberg_Vst_ParamID SMTG_STDMETHODCALLTYPE opqGetId(void* self) {
  return static_cast<OutParamQueue*>(self)->id;
}
inline Steinberg_int32 SMTG_STDMETHODCALLTYPE opqGetPointCount(void* self) {
  return static_cast<OutParamQueue*>(self)->points;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE opqGetPoint(void* self, Steinberg_int32 index,
                                                            Steinberg_int32* offset,
                                                            Steinberg_Vst_ParamValue* value) {
  auto* q = static_cast<OutParamQueue*>(self);
  if (index < 0 || index >= q->points || !offset || !value) return Steinberg_kResultFalse;
  *offset = q->offset; // every index reads the last point: the only one kept
  *value = q->value;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE opqAddPoint(void* self, Steinberg_int32 offset,
                                                            Steinberg_Vst_ParamValue value,
                                                            Steinberg_int32* index) {
  auto* q = static_cast<OutParamQueue*>(self);
  // The last in TIME: points may come in any order, and what counts is where it
  // ended up.
  if (q->points == 0 || offset >= q->offset) {
    q->offset = offset;
    q->value = value;
  }
  if (index) *index = q->points;
  ++q->points;
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_IParamValueQueueVtbl* outParamQueueVtbl() {
  static Steinberg_Vst_IParamValueQueueVtbl v = {
      hostQueryNoInterface, hostAddRefStatic, hostReleaseStatic,
      opqGetId,             opqGetPointCount, opqGetPoint,
      opqAddPoint,
  };
  return &v;
}

/** IParameterChanges, the plugin's side: ProcessData::outputParameterChanges,
 *  where the DSP reports the parameters it moved itself. Read after the block
 *  and sent on to the main thread, where the controller and drainParameterEdits()
 *  hear about them. */
struct OutParameterChanges {
  Steinberg_Vst_IParameterChangesVtbl* lpVtbl = nullptr;
  /** Reserved before the block and never grown in it: a plugin reporting
   *  more parameters than there is room for is refused the rest. */
  std::vector<OutParamQueue>* queues = nullptr;
  /** Finding the queue a parameter already has, in constant time: the id's
   *  place in the list, then that place's queue (-1 for none yet). It was a
   *  walk over every queue so far, and a plugin reporting 4,000 parameters in
   *  one block -- a preset recalled on the audio thread -- spent 2.6 ms of a
   *  2.7 ms block in it. */
  const ParamIdIndex* index = nullptr;
  int32_t* slotOf = nullptr;
  size_t listedCount = 0;
  /** The few a host does not list, walked: capped, so they stay few. */
  static constexpr int kMaxUnlisted = 64;
  int32_t unlisted[kMaxUnlisted] = {};
  int unlistedCount = 0;
};

inline Steinberg_int32 SMTG_STDMETHODCALLTYPE opcCount(void* self) {
  auto* pc = static_cast<OutParameterChanges*>(self);
  return pc->queues ? (Steinberg_int32) pc->queues->size() : 0;
}
inline Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE opcGetData(void* self,
                                                                         Steinberg_int32 index) {
  auto* pc = static_cast<OutParameterChanges*>(self);
  if (!pc->queues || index < 0 || index >= (Steinberg_int32) pc->queues->size()) return nullptr;
  return (Steinberg_Vst_IParamValueQueue*) &(*pc->queues)[(size_t) index];
}
inline Steinberg_Vst_IParamValueQueue* SMTG_STDMETHODCALLTYPE
opcAddData(void* self, const Steinberg_Vst_ParamID* id, Steinberg_int32* index) {
  auto* pc = static_cast<OutParameterChanges*>(self);
  if (!pc->queues || !id) return nullptr;
  std::vector<OutParamQueue>& queues = *pc->queues;
  // One queue per parameter per block, as the interface promises: asking
  // again for the same id is handed the queue it already has.
  const int listed = pc->index ? pc->index->find((uint32_t) *id) : -1;
  const bool known = listed >= 0 && (size_t) listed < pc->listedCount && pc->slotOf;
  if (known) {
    const int32_t at = pc->slotOf[listed];
    if (at >= 0) {
      if (index) *index = at;
      return (Steinberg_Vst_IParamValueQueue*) &queues[(size_t) at];
    }
  } else {
    for (int k = 0; k < pc->unlistedCount; ++k) {
      const int32_t at = pc->unlisted[k];
      if (queues[(size_t) at].id != *id) continue;
      if (index) *index = at;
      return (Steinberg_Vst_IParamValueQueue*) &queues[(size_t) at];
    }
    if (pc->unlistedCount >= OutParameterChanges::kMaxUnlisted) return nullptr;
  }
  if (queues.size() >= queues.capacity()) return nullptr;
  OutParamQueue q;
  q.lpVtbl = outParamQueueVtbl();
  q.id = *id;
  q.listed = known ? listed : -1;
  queues.push_back(q);
  const auto at = (int32_t) (queues.size() - 1);
  if (known) pc->slotOf[listed] = at;
  else pc->unlisted[pc->unlistedCount++] = at;
  if (index) *index = at;
  return (Steinberg_Vst_IParamValueQueue*) &queues.back();
}

inline Steinberg_Vst_IParameterChangesVtbl* outParamChangesVtbl() {
  static Steinberg_Vst_IParameterChangesVtbl v = {
      hostQueryNoInterface, hostAddRefStatic, hostReleaseStatic,
      opcCount,             opcGetData,       opcAddData,
  };
  return &v;
}

struct ComponentHandler;
/** IUnitHandler, the third: how a plugin says its presets go by other names. */
struct UnitHandlerFace {
  Steinberg_Vst_IUnitHandlerVtbl* lpVtbl = nullptr;
  ComponentHandler* self = nullptr;
};
/** IComponentHandler2, the same object's second face: setDirty is how a
 *  VST3 plugin says its state changed where no parameter shows it. */
struct ComponentHandler2Face {
  Steinberg_Vst_IComponentHandler2Vtbl* lpVtbl = nullptr;
  ComponentHandler* self = nullptr;
};


/** The object a VST3 plugin tells when its own editor moves something.
 *
 *  This is the direction the format makes a host implement rather than call.
 *  Without it a plugin has nowhere to report an edit, which is why some
 *  refuse to initialise their controller at all -- and why, for the ones that
 *  do not, every knob turned on the plugin's face is invisible to automation.
 *
 *  restartComponent is the other half and the less obvious one: it is how a
 *  plugin says "I changed values you did not write", which is exactly what
 *  happens when a program is selected. A host that ignores it keeps showing
 *  the numbers from before the preset. */
struct ComponentHandler {
  /** What a plugin reports through this object waits here for the owner's
   *  drainParameterEdits(). Bounded, and full refuses: see `edits`. */
  static constexpr size_t kMaxEdits = 4096;

  Steinberg_Vst_IComponentHandlerVtbl* lpVtbl = nullptr;
  ComponentHandler2Face second;
  UnitHandlerFace units;
  // The format calls every method here from the UI thread, and plugins call
  // them from process() too -- an edit made by MIDI learn, a restart when
  // the latency moves -- so everything they write is safe from any thread,
  // as the CLAP side's callbacks are.
  /** setDirty(true) since the owner last asked. */
  std::atomic<bool> stateDirty{false};
  /** Set when the plugin reports kParamValuesChanged; the owner re-reads. */
  std::atomic<bool> valuesStale{false};
  /** Set when it reports kParamTitlesChanged (or asks to be reloaded), or that
   *  its programs changed: what the parameters and the presets are called, and
   *  maybe which there are, is to be read. */
  std::atomic<bool> infoStale{false};
  /** Set when it reports kLatencyChanged, kIoChanged or kReloadComponent: it
   *  must be set up and activated again before the change applies. */
  std::atomic<bool> restartRequested{false};
  /** Set while the owner switches the plugin on or off: see chRestartComponent(). */
  std::atomic<bool> switching{false};
  /** Set when it reports kMidiCCAssignmentChanged: another knob was learned. */
  std::atomic<bool> midiMapStale{false};
  /** Gestures and values, for the owner's drain. A lock-free queue rather
   *  than the vector it was: an edit from the audio thread met the main
   *  thread copying and clearing that vector, and grew it, allocating, on
   *  the audio thread. */
  MpscQueue<ParamEdit, kMaxEdits>* edits = nullptr;
  /** id -> index, because the edits a caller sees are indexed by position. */
  const ParamIdIndex* params = nullptr;
  /** Where an edit goes on its way to the PROCESSOR: the owner's queue for
   *  the next process() call. Null until the plugin is fully loaded. */
  void (*forward)(void* owner, Steinberg_Vst_ParamID id, double normalized) = nullptr;
  void* owner = nullptr;
  /** Plain values, not normalised: the owner converts, since only it holds the
   *  controller needed to do it. Null until the plugin is fully loaded. */
  Steinberg_Vst_IEditController* controller = nullptr;
};

/** The owner is switching the plugin on or off, for as long as one lives. */
struct SwitchingPlugin {
  explicit SwitchingPlugin(ComponentHandler& h)
      : handler(h), was(h.switching.exchange(true, std::memory_order_acq_rel)) {}
  ~SwitchingPlugin() { handler.switching.store(was, std::memory_order_release); }
  SwitchingPlugin(const SwitchingPlugin&) = delete;
  SwitchingPlugin& operator=(const SwitchingPlugin&) = delete;
  ComponentHandler& handler;
  const bool was;
};

inline int chIndexOf(const ComponentHandler* h, Steinberg_Vst_ParamID id) {
  return h->params ? h->params->find((uint32_t) id) : -1;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE chQuery(void* self, const Steinberg_TUID iid,
                                                        void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  // FUnknown and IComponentHandler are the same object here. Handing back
  // nothing for FUnknown would be a host that cannot be asked what it is,
  // which some plugins treat as a reason to give up.
  if (std::memcmp(iid, Steinberg_FUnknown_iid, sizeof(Steinberg_TUID)) == 0 ||
      std::memcmp(iid, Steinberg_Vst_IComponentHandler_iid, sizeof(Steinberg_TUID)) == 0) {
    *obj = self;
    return Steinberg_kResultOk;
  }
  auto* h = static_cast<ComponentHandler*>(self);
  if (std::memcmp(iid, Steinberg_Vst_IComponentHandler2_iid, sizeof(Steinberg_TUID)) == 0 &&
      h->second.lpVtbl) {
    *obj = &h->second;
    return Steinberg_kResultOk;
  }
  if (std::memcmp(iid, Steinberg_Vst_IUnitHandler_iid, sizeof(Steinberg_TUID)) == 0 && h->units.lpVtbl) {
    *obj = &h->units;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ch2Query(void* self, const Steinberg_TUID iid,
                                                         void** obj) {
  return chQuery(static_cast<ComponentHandler2Face*>(self)->self, iid, obj);
}
/** The plugin's state moved where no parameter shows it -- a file loaded
 *  through its own editor. Without this face the SDK's own VST3 wrapper,
 *  which says so here, was heard by every DAW and not by this host: a
 *  session closed without asking, and the file was lost. */
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ch2SetDirty(void* self, Steinberg_TBool state) {
  if (state)
    static_cast<ComponentHandler2Face*>(self)->self->stateDirty.store(true, std::memory_order_release);
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ch2RequestOpenEditor(void*, Steinberg_FIDString) {
  return Steinberg_kResultFalse; // the caller opens editors, not the plugin
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ch2GroupEdit(void*) {
  return Steinberg_kResultOk; // every edit is already reported as it comes
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE uhQuery(void* self, const Steinberg_TUID iid, void** obj) {
  return chQuery(static_cast<UnitHandlerFace*>(self)->self, iid, obj);
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE uhSelected(void*, Steinberg_Vst_UnitID) {
  return Steinberg_kResultOk; // which part its editor shows is nothing a caller here has a view of
}
/** A preset saved or renamed in the plugin's own editor. There was nobody to
 *  tell, and the names read at load were the names for good. */
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE uhProgramsChanged(void* self, Steinberg_Vst_ProgramListID,
                                                                  Steinberg_int32) {
  static_cast<UnitHandlerFace*>(self)->self->infoStale.store(true, std::memory_order_release);
  return Steinberg_kResultOk;
}
inline Steinberg_Vst_IUnitHandlerVtbl* unitHandlerVtbl() {
  static Steinberg_Vst_IUnitHandlerVtbl v = {uhQuery, hostAddRefStatic, hostReleaseStatic, uhSelected,
                                             uhProgramsChanged};
  return &v;
}

inline Steinberg_Vst_IComponentHandler2Vtbl* componentHandler2Vtbl() {
  static Steinberg_Vst_IComponentHandler2Vtbl v = {
      ch2Query,     hostAddRefStatic, hostReleaseStatic, ch2SetDirty, ch2RequestOpenEditor,
      ch2GroupEdit, ch2GroupEdit,
  };
  return &v;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE chBeginEdit(void* self,
                                                            Steinberg_Vst_ParamID id) {
  auto* h = static_cast<ComponentHandler*>(self);
  if (!h->edits) return Steinberg_kResultFalse;
  const int index = chIndexOf(h, id);
  if (index < 0) return Steinberg_kResultFalse;
  // Refused when full, never grown: this may be the audio thread.
  return h->edits->push({ParamEdit::Kind::kGestureBegin, index, 0.0}) ? Steinberg_kResultOk
                                                                     : Steinberg_kResultFalse;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE chPerformEdit(void* self, Steinberg_Vst_ParamID id,
                                                              Steinberg_Vst_ParamValue value) {
  auto* h = static_cast<ComponentHandler*>(self);
  // To the PROCESSOR first, which is what performEdit is for: the controller
  // already has the value, and the DSP hears it only through the parameter
  // changes of a process() call the host makes. This recorded the edit for
  // automation and sent it nowhere, so a plugin whose controller is its own
  // object -- most of them -- never heard its own editor. Every parameter,
  // hidden ones included: those are the plugin's business, not the list's.
  if (h->forward) h->forward(h->owner, id, value);
  if (!h->edits) return h->forward ? Steinberg_kResultOk : Steinberg_kResultFalse;
  const int index = chIndexOf(h, id);
  if (index < 0) return h->forward ? Steinberg_kResultOk : Steinberg_kResultFalse;
  // VST3 reports normalised; everything a caller sees here is plain, so that
  // one hosting API means the same thing whichever format is underneath.
  double plain = value;
  if (h->controller)
    plain = h->controller->lpVtbl->normalizedParamToPlain(h->controller, id, value);
  h->edits->push({ParamEdit::Kind::kValue, index, plain});
  return Steinberg_kResultOk; // the processor has it, whether or not the caller's queue had room
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE chEndEdit(void* self, Steinberg_Vst_ParamID id) {
  auto* h = static_cast<ComponentHandler*>(self);
  if (!h->edits) return Steinberg_kResultFalse;
  const int index = chIndexOf(h, id);
  if (index < 0) return Steinberg_kResultFalse;
  return h->edits->push({ParamEdit::Kind::kGestureEnd, index, 0.0}) ? Steinberg_kResultOk
                                                                   : Steinberg_kResultFalse;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE chRestartComponent(void* self,
                                                                   Steinberg_int32 flags) {
  auto* h = static_cast<ComponentHandler*>(self);
  // Recorded, not answered on the spot: the plugin is inside its own call and
  // reading every parameter back out of it from here would re-enter it.
  if (flags & Steinberg_Vst_RestartFlags_kParamValuesChanged)
    h->valuesStale.store(true, std::memory_order_release);
  // The latency moving was ignored like everything else here, so a graph
  // went on compensating for the old one -- a comb filter on every parallel
  // branch -- until something re-prepared it for another reason.
  // A title, a default or a flag moved: a macro renamed for what it drives.
  // Ignored as well, so the first names were the only ones ever shown.
  if (flags & (Steinberg_Vst_RestartFlags_kParamTitlesChanged | Steinberg_Vst_RestartFlags_kReloadComponent))
    h->infoStale.store(true, std::memory_order_release);
  if (flags & (Steinberg_Vst_RestartFlags_kMidiCCAssignmentChanged | Steinberg_Vst_RestartFlags_kReloadComponent))
    h->midiMapStale.store(true, std::memory_order_release);
  // kReloadComponent asks for the plugin to be made again from nothing. Set
  // up and activated again is what hosts commonly do for it, and this one.
  //
  // A latency said from inside prepare() or release() needs nothing more: it
  // is asked for after them. Taken for a request, a plugin that says it every
  // time it is activated was restarted by every prepare, the restart's own
  // included, for as long as it was loaded.
  const bool latency = (flags & Steinberg_Vst_RestartFlags_kLatencyChanged) != 0 &&
                       !h->switching.load(std::memory_order_acquire);
  if (latency ||
      (flags & (Steinberg_Vst_RestartFlags_kIoChanged | Steinberg_Vst_RestartFlags_kReloadComponent)))
    h->restartRequested.store(true, std::memory_order_release);
  return Steinberg_kResultOk;
}

inline Steinberg_Vst_IComponentHandlerVtbl* componentHandlerVtbl() {
  static Steinberg_Vst_IComponentHandlerVtbl v = {
      chQuery,    hostAddRefStatic, hostReleaseStatic,
      chBeginEdit, chPerformEdit,  chEndEdit,
      chRestartComponent,
  };
  return &v;
}

/** The other object VST3 makes a host implement: what a view talks to.
 *
 *  A plugin is entitled to ask for a different size, and the way it asks is
 *  through the frame. Attaching a view WITHOUT one is legal and common, and
 *  it is also how a plugin ends up permanently stuck at its initial size --
 *  including plugins whose editor computes its own size on the first frame.
 *
 *  This one declined every request, "for the same reason the CLAP side does:
 *  the window belongs to the caller", and recorded it where no caller could
 *  read it. A view that waits for onSize() -- Steinberg's own do -- kept its
 *  size, editorSize() never moved, and a caller following it had nothing to
 *  follow. The request is granted now as Steinberg's host grants it: the
 *  view is given the size through onSize() before resizeView returns, and
 *  the caller's window follows through editorSize(). */
struct PlugFrame {
  Steinberg_IPlugFrameVtbl* lpVtbl = nullptr;
  uint32_t requestedWidth = 0, requestedHeight = 0;
  bool resizeRequested = false;
#if defined(__linux__)
  /** VST3's name for a loop to live on. Asked of the FRAME, and a second
   *  interface on the same object. */
  struct RunLoop {
    Steinberg_Linux_IRunLoopVtbl* lpVtbl = nullptr;
    EditorLoop calls;
  } runLoop;
#endif
};

#if defined(__linux__)
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE rlQuery(void* self, const Steinberg_TUID iid,
                                                        void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  const bool ours = std::memcmp(iid, Steinberg_FUnknown_iid, sizeof(Steinberg_TUID)) == 0 ||
                    std::memcmp(iid, Steinberg_Linux_IRunLoop_iid, sizeof(Steinberg_TUID)) == 0;
  *obj = ours ? self : nullptr;
  return ours ? Steinberg_kResultOk : Steinberg_kNoInterface;
}

/** Held for as long as it may be called. */
template <typename Handler>
inline std::shared_ptr<Handler> heldHandler(Handler* handler) {
  handler->lpVtbl->addRef(handler);
  return std::shared_ptr<Handler>(handler, [](Handler* h) { h->lpVtbl->release(h); });
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE
rlRegisterEventHandler(void* self, Steinberg_Linux_IEventHandler* handler,
                       Steinberg_Linux_FileDescriptor fd) {
  if (!handler || fd < 0) return Steinberg_kInvalidArgument;
  static_cast<PlugFrame::RunLoop*>(self)->calls.watch(
      handler, (int) fd, POLLIN,
      [held = heldHandler(handler), fd](short) { held->lpVtbl->onFDIsSet(held.get(), fd); });
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE
rlUnregisterEventHandler(void* self, Steinberg_Linux_IEventHandler* handler) {
  return static_cast<PlugFrame::RunLoop*>(self)->calls.unwatchSocket((const void*) handler)
             ? Steinberg_kResultOk
             : Steinberg_kResultFalse;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE
rlRegisterTimer(void* self, Steinberg_Linux_ITimerHandler* handler,
                Steinberg_Linux_TimerInterval milliseconds) {
  if (!handler) return Steinberg_kInvalidArgument;
  static_cast<PlugFrame::RunLoop*>(self)->calls.every(
      handler, (double) milliseconds,
      [held = heldHandler(handler)] { held->lpVtbl->onTimer(held.get()); });
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE
rlUnregisterTimer(void* self, Steinberg_Linux_ITimerHandler* handler) {
  return static_cast<PlugFrame::RunLoop*>(self)->calls.stopTimer((const void*) handler)
             ? Steinberg_kResultOk
             : Steinberg_kResultFalse;
}

inline Steinberg_Linux_IRunLoopVtbl* runLoopVtbl() {
  static Steinberg_Linux_IRunLoopVtbl v = {
      rlQuery,         hostAddRefStatic,         hostReleaseStatic, rlRegisterEventHandler,
      rlUnregisterEventHandler, rlRegisterTimer, rlUnregisterTimer};
  return &v;
}
#endif

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE pfQuery(void* self, const Steinberg_TUID iid,
                                                        void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  if (std::memcmp(iid, Steinberg_FUnknown_iid, sizeof(Steinberg_TUID)) == 0 ||
      std::memcmp(iid, Steinberg_IPlugFrame_iid, sizeof(Steinberg_TUID)) == 0) {
    *obj = self;
    return Steinberg_kResultOk;
  }
#if defined(__linux__)
  if (std::memcmp(iid, Steinberg_Linux_IRunLoop_iid, sizeof(Steinberg_TUID)) == 0) {
    auto* frame = static_cast<PlugFrame*>(self);
    frame->runLoop.lpVtbl = runLoopVtbl();
    *obj = &frame->runLoop;
    return Steinberg_kResultOk;
  }
#endif
  *obj = nullptr;
  return Steinberg_kNoInterface;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE pfResizeView(void* self,
                                                             struct Steinberg_IPlugView* view,
                                                             struct Steinberg_ViewRect* rect) {
  auto* frame = static_cast<PlugFrame*>(self);
  if (!rect || !view) return Steinberg_kInvalidArgument;
  const int64_t width = (int64_t) rect->right - rect->left, height = (int64_t) rect->bottom - rect->top;
  // No size a screen has: refused, as a size of nothing is.
  if (width <= 0 || height <= 0 || width > 32768 || height > 32768) return Steinberg_kResultFalse;
  frame->requestedWidth = (uint32_t) width;
  frame->requestedHeight = (uint32_t) height;
  frame->resizeRequested = true;
  // onSize() inside resizeView, as Steinberg's own host calls it: that is
  // where a view takes the size it asked for, and kResultTrue says it has.
  Steinberg_ViewRect granted{0, 0, (Steinberg_int32) width, (Steinberg_int32) height};
  return view->lpVtbl->onSize(view, &granted) == Steinberg_kResultOk ? Steinberg_kResultTrue
                                                                    : Steinberg_kResultFalse;
}

inline Steinberg_IPlugFrameVtbl* plugFrameVtbl() {
  static Steinberg_IPlugFrameVtbl v = {pfQuery, hostAddRefStatic, hostReleaseStatic, pfResizeView};
  return &v;
}

/** An IBStream over a std::vector.
 *
 *  VST3 reads and writes state through a stream object rather than a buffer,
 *  so a host that wants the bytes has to provide one. Seek is implemented
 *  because setComponentState needs the stream rewound between the component
 *  and the controller -- both read it from the start. */
class MemoryStream {
public:
  /** A stream over `buffer`, which the caller owns and keeps alive, with
   *  the cursor at its first byte. A write lands at the cursor, overwriting
   *  and growing the vector past its end. */
  explicit MemoryStream(std::vector<uint8_t>* buffer) : buffer_(buffer) { lpVtbl = vtbl(); }
  /** The cursor back to the first byte, for a second reader of the same
   *  bytes. */
  void rewind() { pos_ = 0; }
  /** What answers a plugin that asks this stream for IStreamAttributes: which
   *  preset file it is. The caller's, and null for a state from no file. */
  void setAttributes(Steinberg_Vst_IStreamAttributes* attributes) { attributes_ = attributes; }

  Steinberg_IBStreamVtbl* lpVtbl = nullptr;

private:
  static MemoryStream* self(void* p) { return static_cast<MemoryStream*>(p); }

  static Steinberg_tresult SMTG_STDMETHODCALLTYPE msRead(void* p, void* dest,
                                                         Steinberg_int32 bytes,
                                                         Steinberg_int32* read) {
    MemoryStream* s = self(p);
    if (!dest || bytes < 0) return Steinberg_kInvalidArgument;
    const size_t left = s->pos_ < s->buffer_->size() ? s->buffer_->size() - s->pos_ : 0;
    const size_t take = (size_t) bytes < left ? (size_t) bytes : left;
    if (take > 0) std::memcpy(dest, s->buffer_->data() + s->pos_, take);
    s->pos_ += take;
    if (read) *read = (Steinberg_int32) take;
    return Steinberg_kResultOk;
  }
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE msWrite(void* p, void* src,
                                                          Steinberg_int32 bytes,
                                                          Steinberg_int32* written) {
    MemoryStream* s = self(p);
    if (!src || bytes < 0) return Steinberg_kInvalidArgument;
    // AT THE CURSOR, overwriting what is there and growing past the end. It
    // used to append whatever the cursor said, so a plugin that writes a
    // placeholder size, writes its data and seeks back to fill the size in --
    // an ordinary way to write a chunk -- produced a state with the size
    // tacked on at the end and the placeholder left in place.
    const auto* data = static_cast<const uint8_t*>(src);
    const size_t end = s->pos_ + (size_t) bytes;
    if (end > s->buffer_->size()) s->buffer_->resize(end, 0);
    if (bytes > 0) std::memcpy(s->buffer_->data() + s->pos_, data, (size_t) bytes);
    s->pos_ = end;
    if (written) *written = bytes;
    return Steinberg_kResultOk;
  }
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE msSeek(void* p, Steinberg_int64 pos,
                                                         Steinberg_int32 mode,
                                                         Steinberg_int64* result) {
    MemoryStream* s = self(p);
    Steinberg_int64 target = pos;
    if (mode == Steinberg_IBStream_IStreamSeekMode_kIBSeekCur) target += (Steinberg_int64) s->pos_;
    else if (mode == Steinberg_IBStream_IStreamSeekMode_kIBSeekEnd)
      target += (Steinberg_int64) s->buffer_->size();
    if (target < 0) target = 0;
    // Past the end is allowed, as for a file: the next write fills the gap
    // with zeros, and a read there reads nothing.
    s->pos_ = (size_t) target;
    if (result) *result = target;
    return Steinberg_kResultOk;
  }
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE msTell(void* p, Steinberg_int64* result) {
    if (result) *result = (Steinberg_int64) self(p)->pos_;
    return Steinberg_kResultOk;
  }
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE msQuery(void* p, const Steinberg_TUID iid, void** obj) {
    if (!obj || !iid) return Steinberg_kInvalidArgument;
    *obj = nullptr;
    if (sameTuid(iid, Steinberg_FUnknown_iid) || sameTuid(iid, Steinberg_IBStream_iid)) *obj = p;
    else if (sameTuid(iid, Steinberg_Vst_IStreamAttributes_iid)) *obj = self(p)->attributes_;
    return *obj ? Steinberg_kResultOk : Steinberg_kNoInterface;
  }
  static Steinberg_IBStreamVtbl* vtbl() {
    static Steinberg_IBStreamVtbl v = {
        msQuery,              hostAddRefStatic, hostReleaseStatic,
        msRead,               msWrite,          msSeek,
        msTell,
    };
    return &v;
  }

  std::vector<uint8_t>* buffer_ = nullptr;
  size_t pos_ = 0;
  Steinberg_Vst_IStreamAttributes* attributes_ = nullptr;
};

/** IEventList: a block's notes and MIDI, in either direction -- the events
 *  handed to process(), and the ones the plugin sends back out. The vector
 *  behind it is reserved before the block. */
struct EventList {
  Steinberg_Vst_IEventListVtbl* lpVtbl = nullptr;
  std::vector<Steinberg_Vst_Event>* events = nullptr;
  /** Where a plugin's OWN events go when this list is used as an output. Null
   *  on an input list, which is why addEvent checks. */
  MidiBuffer* produced = nullptr;
};

inline Steinberg_int32 SMTG_STDMETHODCALLTYPE elCount(void* self) {
  auto* el = static_cast<EventList*>(self);
  return el->events ? (Steinberg_int32) el->events->size() : 0;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE elGetEvent(void* self, Steinberg_int32 index,
                                                           struct Steinberg_Vst_Event* e) {
  auto* el = static_cast<EventList*>(self);
  if (!el->events || !e || index < 0 || index >= (Steinberg_int32) el->events->size())
    return Steinberg_kResultFalse;
  *e = (*el->events)[(size_t) index];
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE elAddEvent(void* self,
                                                           struct Steinberg_Vst_Event* e) {
  // A plugin's own events, kept. This refused everything while there was
  // nowhere to route an arpeggiator's notes; PluginGraph is that somewhere.
  auto* el = static_cast<EventList*>(self);
  if (!el || !el->produced || !e) return Steinberg_kNotImplemented;
  const int offset = e->sampleOffset < 0 ? 0 : e->sampleOffset;
  if (e->type == Steinberg_Vst_Event_EventTypes_kNoteOnEvent) {
    const auto& on = e->Steinberg_Vst_Event_noteOn;
    el->produced->addEvent(MidiMessage::noteOn(on.channel < 0 ? 0 : on.channel, on.pitch,
                                               MidiMessage::velocityFrom(on.velocity, 1)),
                           offset);
    return Steinberg_kResultOk;
  }
  if (e->type == Steinberg_Vst_Event_EventTypes_kNoteOffEvent) {
    const auto& off = e->Steinberg_Vst_Event_noteOff;
    el->produced->addEvent(MidiMessage::noteOff(off.channel < 0 ? 0 : off.channel, off.pitch,
                                                MidiMessage::velocityFrom(off.velocity)),
                           offset);
    return Steinberg_kResultOk;
  }
  // Controllers, channel pressure, pitch bend and program changes arrive as
  // kLegacyMIDICCOutEvent, poly pressure as its own event, SysEx as a data
  // event: all of them MIDI again here. They were refused, so a controller a
  // plugin emitted never reached the next plugin in a graph.
  if (e->type == Steinberg_Vst_Event_EventTypes_kLegacyMIDICCOutEvent) {
    const auto& cc = e->Steinberg_Vst_Event_midiCCOut;
    const int channel = cc.channel < 0 ? 0 : (cc.channel & 0x0F);
    const int value = cc.value & 0x7F, value2 = cc.value2 & 0x7F;
    if (cc.controlNumber < 128)
      el->produced->addEvent(MidiMessage(0xB0 | channel, cc.controlNumber, value), offset);
    else if (cc.controlNumber == Steinberg_Vst_ControllerNumbers_kAfterTouch)
      el->produced->addEvent(MidiMessage(0xD0 | channel, value, 0), offset);
    else if (cc.controlNumber == Steinberg_Vst_ControllerNumbers_kPitchBend)
      el->produced->addEvent(MidiMessage(0xE0 | channel, value, value2), offset);
    else if (cc.controlNumber == Steinberg_Vst_ControllerNumbers_kCtrlProgramChange)
      el->produced->addEvent(MidiMessage(0xC0 | channel, value, 0), offset);
    else
      return Steinberg_kNotImplemented;
    return Steinberg_kResultOk;
  }
  if (e->type == Steinberg_Vst_Event_EventTypes_kPolyPressureEvent) {
    const auto& pp = e->Steinberg_Vst_Event_polyPressure;
    // Held while still a float: a pressure far past 1 cast to int is
    // undefined, and came out as the most negative int, so no pressure at
    // all. NaN is none.
    const float scaled = pp.pressure * 127.0f + 0.5f;
    const int pressure = scaled >= 127.0f ? 127 : (scaled > 0.0f ? (int) scaled : 0);
    el->produced->addEvent(
        MidiMessage(0xA0 | (pp.channel < 0 ? 0 : (pp.channel & 0x0F)), pp.pitch & 0x7F, pressure),
        offset);
    return Steinberg_kResultOk;
  }
  if (e->type == Steinberg_Vst_Event_EventTypes_kDataEvent &&
      e->Steinberg_Vst_Event_data.type == Steinberg_Vst_DataEvent_DataTypes_kMidiSysEx) {
    const auto& d = e->Steinberg_Vst_Event_data;
    return el->produced->addSysex(d.bytes, d.size, offset) ? Steinberg_kResultOk
                                                           : Steinberg_kResultFalse;
  }
  // Anything else has no MidiBuffer shape here. Refused rather than
  // truncated into something that means a different thing.
  return Steinberg_kNotImplemented;
}

inline Steinberg_Vst_IEventListVtbl* eventListVtbl() {
  static Steinberg_Vst_IEventListVtbl v = {
      hostQueryNoInterface, hostAddRefStatic, hostReleaseStatic,
      elCount,              elGetEvent,       elAddEvent,
  };
  return &v;
}

// ── The host context: a name, messages, and the line between the halves ─────
//
// initialize() takes a context, and this host passed null. The context is
// where a plugin learns the host's name, and the only place it can get an
// IMessage: IHostApplication::createInstance is the factory for the messages
// and attribute lists a processor and its controller talk in. A plugin built
// on Steinberg's SDK -- most commercial VST3s -- makes one with
// allocateMessage(), which answers null without a context: its halves were
// connected and silent, an editor that never heard its own processor, and
// some refused to initialise at all.
//
// Unlike the objects above these are COUNTED, honestly: a plugin may keep a
// message, its attribute list or the context itself past the call that
// handed it over, and each lives until the last reference is given back.

/** IAttributeList: what a message carries, by name. Every value is COPIED
 *  in on set -- the sender's buffer is its own, often on its stack and
 *  reused at once -- and what a get hands back stays valid until that name
 *  is set again or the list goes. */
struct Vst3AttributeList {
  Steinberg_Vst_IAttributeListVtbl* lpVtbl = nullptr;
  std::atomic<uint32_t> refs{1};
  struct Value {
    enum class Kind { kInt, kFloat, kString, kBinary } kind = Kind::kInt;
    int64_t integer = 0;
    double number = 0.0;
    std::u16string text;
    std::vector<uint8_t> bytes;
  };
  std::map<std::string, Value> values;

  const Value* find(const char* id, Value::Kind kind) const {
    if (!id) return nullptr;
    const auto it = values.find(id);
    return it != values.end() && it->second.kind == kind ? &it->second : nullptr;
  }
  /** A fresh value under `id`, whatever was there before. */
  Value& reset(const char* id, Value::Kind kind) {
    Value& v = values[id];
    v = Value();
    v.kind = kind;
    return v;
  }
};

inline Vst3AttributeList* attributeList(void* self) {
  return static_cast<Vst3AttributeList*>(self);
}

inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE alAddRef(void* self) {
  return attributeList(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE alRelease(void* self) {
  Vst3AttributeList* list = attributeList(self);
  const uint32_t left = list->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) delete list;
  return left;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alQuery(void* self, const Steinberg_TUID iid,
                                                        void** obj) {
  if (!obj || !iid) return Steinberg_kInvalidArgument;
  if (sameTuid(iid, Steinberg_FUnknown_iid) || sameTuid(iid, Steinberg_Vst_IAttributeList_iid)) {
    alAddRef(self);
    *obj = self;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alSetInt(void* self,
                                                         Steinberg_Vst_IAttributeList_AttrID id,
                                                         Steinberg_int64 value) {
  if (!id) return Steinberg_kInvalidArgument;
  attributeList(self)->reset(id, Vst3AttributeList::Value::Kind::kInt).integer = value;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alGetInt(void* self,
                                                         Steinberg_Vst_IAttributeList_AttrID id,
                                                         Steinberg_int64* value) {
  if (!id || !value) return Steinberg_kInvalidArgument;
  const auto* v = attributeList(self)->find(id, Vst3AttributeList::Value::Kind::kInt);
  if (!v) return Steinberg_kResultFalse;
  *value = v->integer;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alSetFloat(void* self,
                                                           Steinberg_Vst_IAttributeList_AttrID id,
                                                           double value) {
  if (!id) return Steinberg_kInvalidArgument;
  attributeList(self)->reset(id, Vst3AttributeList::Value::Kind::kFloat).number = value;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alGetFloat(void* self,
                                                           Steinberg_Vst_IAttributeList_AttrID id,
                                                           double* value) {
  if (!id || !value) return Steinberg_kInvalidArgument;
  const auto* v = attributeList(self)->find(id, Vst3AttributeList::Value::Kind::kFloat);
  if (!v) return Steinberg_kResultFalse;
  *value = v->number;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alSetString(void* self,
                                                            Steinberg_Vst_IAttributeList_AttrID id,
                                                            const Steinberg_Vst_TChar* text) {
  if (!id || !text) return Steinberg_kInvalidArgument;
  size_t length = 0;
  while (text[length]) ++length;
  attributeList(self)->reset(id, Vst3AttributeList::Value::Kind::kString).text.assign(
      reinterpret_cast<const char16_t*>(text), length);
  return Steinberg_kResultOk;
}
/** Into a buffer of `sizeInBytes`, cut to fit and terminated whatever the
 *  length: a reader that sized its buffer for a short name gets the start
 *  of a long one, never an unterminated array. */
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alGetString(void* self,
                                                            Steinberg_Vst_IAttributeList_AttrID id,
                                                            Steinberg_Vst_TChar* text,
                                                            Steinberg_uint32 sizeInBytes) {
  if (!id || !text) return Steinberg_kInvalidArgument;
  const auto* v = attributeList(self)->find(id, Vst3AttributeList::Value::Kind::kString);
  const size_t room = sizeInBytes / sizeof(Steinberg_Vst_TChar);
  if (!v || room == 0) return Steinberg_kResultFalse;
  const size_t n = (std::min)(v->text.size(), room - 1);
  if (n > 0) std::memcpy(text, v->text.data(), n * sizeof(Steinberg_Vst_TChar));
  text[n] = 0;
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alSetBinary(void* self,
                                                            Steinberg_Vst_IAttributeList_AttrID id,
                                                            const void* data,
                                                            Steinberg_uint32 sizeInBytes) {
  if (!id || (!data && sizeInBytes > 0)) return Steinberg_kInvalidArgument;
  const auto* bytes = static_cast<const uint8_t*>(data);
  attributeList(self)->reset(id, Vst3AttributeList::Value::Kind::kBinary).bytes.assign(
      bytes, bytes + sizeInBytes);
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE alGetBinary(void* self,
                                                            Steinberg_Vst_IAttributeList_AttrID id,
                                                            const void** data,
                                                            Steinberg_uint32* sizeInBytes) {
  if (!id || !data || !sizeInBytes) return Steinberg_kInvalidArgument;
  const auto* v = attributeList(self)->find(id, Vst3AttributeList::Value::Kind::kBinary);
  if (!v) return Steinberg_kResultFalse;
  *data = v->bytes.data();
  *sizeInBytes = (Steinberg_uint32) v->bytes.size();
  return Steinberg_kResultOk;
}

inline Vst3AttributeList* makeVst3AttributeList() {
  static Steinberg_Vst_IAttributeListVtbl v = {
      alQuery,    alAddRef,   alRelease,   alSetInt,    alGetInt,    alSetFloat,
      alGetFloat, alSetString, alGetString, alSetBinary, alGetBinary,
  };
  auto* list = new Vst3AttributeList();
  list->lpVtbl = &v;
  return list;
}

/** IMessage: an id and an attribute list, which the message owns. */
struct Vst3Message {
  Steinberg_Vst_IMessageVtbl* lpVtbl = nullptr;
  std::atomic<uint32_t> refs{1};
  std::string id;
  bool hasId = false;
  Vst3AttributeList* attributes = nullptr;
};

inline Vst3Message* message(void* self) { return static_cast<Vst3Message*>(self); }

inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE msgAddRef(void* self) {
  return message(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE msgRelease(void* self) {
  Vst3Message* m = message(self);
  const uint32_t left = m->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) {
    if (m->attributes) alRelease(m->attributes);
    delete m;
  }
  return left;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE msgQuery(void* self, const Steinberg_TUID iid,
                                                         void** obj) {
  if (!obj || !iid) return Steinberg_kInvalidArgument;
  if (sameTuid(iid, Steinberg_FUnknown_iid) || sameTuid(iid, Steinberg_Vst_IMessage_iid)) {
    msgAddRef(self);
    *obj = self;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
inline Steinberg_FIDString SMTG_STDMETHODCALLTYPE msgGetId(void* self) {
  return message(self)->hasId ? message(self)->id.c_str() : nullptr;
}
inline void SMTG_STDMETHODCALLTYPE msgSetId(void* self, Steinberg_FIDString id) {
  Vst3Message* m = message(self);
  m->hasId = id != nullptr;
  m->id = id ? id : "";
}
/** The message's own list, with no reference added: the interface hands it
 *  out the way Steinberg's host does, and a caller keeping it past the
 *  message adds its own. */
inline struct Steinberg_Vst_IAttributeList* SMTG_STDMETHODCALLTYPE msgAttributes(void* self) {
  return reinterpret_cast<Steinberg_Vst_IAttributeList*>(message(self)->attributes);
}

inline Vst3Message* makeVst3Message() {
  static Steinberg_Vst_IMessageVtbl v = {msgQuery, msgAddRef,     msgRelease,
                                         msgGetId, msgSetId, msgAttributes};
  auto* m = new Vst3Message();
  m->lpVtbl = &v;
  m->attributes = makeVst3AttributeList();
  return m;
}

/** IHostApplication, and IPlugInterfaceSupport as its second face: what
 *  initialize() is handed. One per loaded plugin, counted like the rest, so
 *  a plugin that keeps its context until terminate() -- Steinberg's
 *  ComponentBase does -- holds a live object, whatever order things go in. */
struct Vst3HostContext;
struct Vst3InterfaceSupportFace {
  Steinberg_Vst_IPlugInterfaceSupportVtbl* lpVtbl = nullptr;
  Vst3HostContext* self = nullptr;
};
struct Vst3HostContext {
  Steinberg_Vst_IHostApplicationVtbl* lpVtbl = nullptr;
  Vst3InterfaceSupportFace support;
  std::atomic<uint32_t> refs{1};
  /** UTF-16, terminated, at most 127 units: a String128. */
  Steinberg_Vst_String128 name{};
};

inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE ctxAddRef(void* self) {
  return static_cast<Vst3HostContext*>(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE ctxRelease(void* self) {
  auto* ctx = static_cast<Vst3HostContext*>(self);
  const uint32_t left = ctx->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) delete ctx;
  return left;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ctxQuery(void* self, const Steinberg_TUID iid,
                                                         void** obj) {
  if (!obj || !iid) return Steinberg_kInvalidArgument;
  auto* ctx = static_cast<Vst3HostContext*>(self);
  if (sameTuid(iid, Steinberg_FUnknown_iid) || sameTuid(iid, Steinberg_Vst_IHostApplication_iid))
    *obj = ctx;
  else if (sameTuid(iid, Steinberg_Vst_IPlugInterfaceSupport_iid))
    *obj = &ctx->support;
  else {
    *obj = nullptr;
    return Steinberg_kNoInterface;
  }
  ctxAddRef(ctx);
  return Steinberg_kResultOk;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ctxGetName(void* self,
                                                           Steinberg_Vst_String128 name) {
  if (!name) return Steinberg_kInvalidArgument;
  std::memcpy(name, static_cast<Vst3HostContext*>(self)->name, sizeof(Steinberg_Vst_String128));
  return Steinberg_kResultOk;
}
/** The factory a plugin's allocateMessage() calls: IMessage's id as the
 *  class, and IAttributeList's for a bare list. A new object, with the one
 *  reference the caller owns. */
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE ctxCreateInstance(void*, Steinberg_TUID cid,
                                                                  Steinberg_TUID iid, void** obj) {
  if (!obj) return Steinberg_kInvalidArgument;
  *obj = nullptr;
  if (!cid || !iid) return Steinberg_kInvalidArgument;
  if (sameTuid(cid, Steinberg_Vst_IMessage_iid)) {
    Vst3Message* m = makeVst3Message();
    const Steinberg_tresult result = msgQuery(m, iid, obj);
    msgRelease(m); // the query's reference is the caller's; this was ours
    return result;
  }
  if (sameTuid(cid, Steinberg_Vst_IAttributeList_iid)) {
    Vst3AttributeList* list = makeVst3AttributeList();
    const Steinberg_tresult result = alQuery(list, iid, obj);
    alRelease(list);
    return result;
  }
  return Steinberg_kResultFalse;
}

inline Steinberg_tresult SMTG_STDMETHODCALLTYPE supportQuery(void* self, const Steinberg_TUID iid,
                                                             void** obj) {
  return ctxQuery(static_cast<Vst3InterfaceSupportFace*>(self)->self, iid, obj);
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE supportAddRef(void* self) {
  return ctxAddRef(static_cast<Vst3InterfaceSupportFace*>(self)->self);
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE supportRelease(void* self) {
  return ctxRelease(static_cast<Vst3InterfaceSupportFace*>(self)->self);
}
/** Yes for exactly the plugin interfaces this host asks a plugin for and
 *  uses, so a plugin that adapts to what its host can do adapts to this
 *  one; no for everything else. */
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE supportIsSupported(void*,
                                                                   const Steinberg_TUID iid) {
  if (!iid) return Steinberg_kInvalidArgument;
  const char* const used[] = {
      Steinberg_Vst_IComponent_iid,      Steinberg_Vst_IAudioProcessor_iid,
      Steinberg_Vst_IEditController_iid, Steinberg_Vst_IConnectionPoint_iid,
      Steinberg_Vst_IUnitInfo_iid,       Steinberg_Vst_IMidiMapping_iid,
      Steinberg_IPlugViewContentScaleSupport_iid, Steinberg_Vst_ChannelContext_IInfoListener_iid,
  };
  for (const char* known : used)
    if (std::memcmp(iid, known, sizeof(Steinberg_TUID)) == 0) return Steinberg_kResultOk;
  return Steinberg_kResultFalse;
}

/** UTF-8 to UTF-16 by hand: the one place this file goes that way. At most
 *  `room` units, no terminator and never half a pair; a byte that starts no
 *  character, or a sequence cut short, is U+FFFD. */
inline std::vector<Steinberg_Vst_TChar> vst3Utf16(const std::string& utf8, size_t room) {
  std::vector<Steinberg_Vst_TChar> out;
  for (size_t i = 0; i < utf8.size();) {
    const auto lead = (unsigned char) utf8[i];
    const int extra = lead < 0x80                    ? 0
                      : lead >= 0xF0 && lead < 0xF5 ? 3
                      : lead >= 0xE0 && lead < 0xF0 ? 2
                      : lead >= 0xC2 && lead < 0xE0 ? 1
                                                    : -1;
    uint32_t cp = extra == 0   ? lead
                  : extra == 1 ? (lead & 0x1Fu)
                  : extra == 2 ? (lead & 0x0Fu)
                               : (lead & 0x07u);
    bool good = extra >= 0 && i + (size_t) extra < utf8.size();
    for (int k = 1; good && k <= extra; ++k) {
      const auto next = (unsigned char) utf8[i + (size_t) k];
      if ((next & 0xC0u) != 0x80u) good = false;
      cp = (cp << 6) | (next & 0x3Fu);
    }
    if (!good || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    i += good ? (size_t) extra + 1 : 1;
    if (out.size() + (cp >= 0x10000 ? 2 : 1) > room) break;
    if (cp >= 0x10000) {
      out.push_back((Steinberg_Vst_TChar) (0xD800 + ((cp - 0x10000) >> 10)));
      out.push_back((Steinberg_Vst_TChar) (0xDC00 + ((cp - 0x10000) & 0x3FF)));
    } else {
      out.push_back((Steinberg_Vst_TChar) cp);
    }
  }
  return out;
}

/** IStreamAttributes: which preset file a state stream is. Lives as long as
 *  the call that hands the stream over, as the stream does. */
struct Vst3PresetOrigin {
  Steinberg_Vst_IStreamAttributesVtbl* lpVtbl = nullptr;
  Vst3AttributeList* attributes = nullptr;
  std::string name;

  /** Of the file at `path`, UTF-8. */
  explicit Vst3PresetOrigin(const std::string& path) {
    static Steinberg_Vst_IStreamAttributesVtbl v = {query, hostAddRefStatic, hostReleaseStatic, fileName, list};
    lpVtbl = &v;
    attributes = makeVst3AttributeList();
    std::vector<Steinberg_Vst_TChar> wide = vst3Utf16(path, 32767);
    wide.push_back(0);
    alSetString(attributes, Steinberg_Vst_PresetAttributes_kFilePathStringType, wide.data());
    name = path.substr(path.find_last_of("/\\") + 1); // npos + 1 is 0
  }
  ~Vst3PresetOrigin() { alRelease(attributes); }
  Vst3PresetOrigin(const Vst3PresetOrigin&) = delete;
  Vst3PresetOrigin& operator=(const Vst3PresetOrigin&) = delete;

private:
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE query(void* self, const Steinberg_TUID iid, void** obj) {
    if (!obj || !iid) return Steinberg_kInvalidArgument;
    const bool ours = sameTuid(iid, Steinberg_FUnknown_iid) || sameTuid(iid, Steinberg_Vst_IStreamAttributes_iid);
    *obj = ours ? self : nullptr;
    return ours ? Steinberg_kResultOk : Steinberg_kNoInterface;
  }
  static Steinberg_tresult SMTG_STDMETHODCALLTYPE fileName(void* self, Steinberg_Vst_String128 out) {
    if (!out) return Steinberg_kInvalidArgument;
    std::vector<Steinberg_Vst_TChar> wide = vst3Utf16(static_cast<Vst3PresetOrigin*>(self)->name, 127);
    wide.push_back(0);
    std::memcpy(out, wide.data(), wide.size() * sizeof(wide[0]));
    return Steinberg_kResultOk;
  }
  static Steinberg_Vst_IAttributeList* SMTG_STDMETHODCALLTYPE list(void* self) {
    return (Steinberg_Vst_IAttributeList*) static_cast<Vst3PresetOrigin*>(self)->attributes;
  }
};

/** [main-thread] A context going by `utf8Name`, which is cut to the 127
 *  UTF-16 units a String128 holds -- never mid-pair. */
inline Vst3HostContext* makeVst3HostContext(const std::string& utf8Name) {
  static Steinberg_Vst_IHostApplicationVtbl app = {ctxQuery, ctxAddRef, ctxRelease, ctxGetName,
                                                   ctxCreateInstance};
  static Steinberg_Vst_IPlugInterfaceSupportVtbl support = {supportQuery, supportAddRef,
                                                            supportRelease, supportIsSupported};
  auto* ctx = new Vst3HostContext();
  ctx->lpVtbl = &app;
  ctx->support.lpVtbl = &support;
  ctx->support.self = ctx;
  const std::vector<Steinberg_Vst_TChar> name = vst3Utf16(utf8Name, 127); // a String128 and its terminator
  std::copy(name.begin(), name.end(), ctx->name);
  ctx->name[name.size()] = 0;
  return ctx;
}

/**
 * What each half is connected TO: a proxy for the other half, as Steinberg's
 * own hosting code connects them, rather than the other half itself.
 *
 * Two reasons. A connection carries notify(), which the format confines to
 * the main thread and which plugins call from process() anyway -- a
 * processor publishing a meter, a waveform -- and connected directly, the
 * controller's notify(), UI code that allocates and locks and redraws, ran
 * on the audio thread. The proxy delivers only on the thread that loaded the
 * plugin, and never from inside its process(), so a block called on that
 * same thread -- an offline render -- is covered too; anything else is
 * refused, as Steinberg's proxy refuses it. And the host can cut a proxy:
 * a plugin that keeps the pointer it was given after disconnect() reaches a
 * line that answers false, not a half that has been terminated.
 */
struct Vst3ConnectionProxy {
  Steinberg_Vst_IConnectionPointVtbl* lpVtbl = nullptr;
  std::atomic<uint32_t> refs{1};
  /** The half messages go to, until the host cuts the line. */
  std::atomic<Steinberg_Vst_IConnectionPoint*> peer{nullptr};
  std::thread::id mainThread;
  /** The thread inside the plugin's process() right now, if any, which the
   *  plugin object publishes; null once the line is cut. */
  const std::atomic<std::thread::id>* audioThread = nullptr;
};

inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE cpxAddRef(void* self) {
  return static_cast<Vst3ConnectionProxy*>(self)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}
inline Steinberg_uint32 SMTG_STDMETHODCALLTYPE cpxRelease(void* self) {
  auto* proxy = static_cast<Vst3ConnectionProxy*>(self);
  const uint32_t left = proxy->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) delete proxy;
  return left;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE cpxQuery(void* self, const Steinberg_TUID iid,
                                                         void** obj) {
  if (!obj || !iid) return Steinberg_kInvalidArgument;
  if (sameTuid(iid, Steinberg_FUnknown_iid) || sameTuid(iid, Steinberg_Vst_IConnectionPoint_iid)) {
    cpxAddRef(self);
    *obj = self;
    return Steinberg_kResultOk;
  }
  *obj = nullptr;
  return Steinberg_kNoInterface;
}
/** The host makes and breaks the connection; a plugin asking the proxy to is
 *  told no. */
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE cpxConnect(void*,
                                                           struct Steinberg_Vst_IConnectionPoint*) {
  return Steinberg_kResultFalse;
}
inline Steinberg_tresult SMTG_STDMETHODCALLTYPE cpxNotify(void* self,
                                                          struct Steinberg_Vst_IMessage* msg) {
  auto* proxy = static_cast<Vst3ConnectionProxy*>(self);
  if (!msg) return Steinberg_kInvalidArgument;
  // The thread first, which touches nothing but the proxy: a call from the
  // audio thread or any other is refused before it can read anything the
  // main thread may be tearing down.
  const std::thread::id caller = std::this_thread::get_id();
  if (caller != proxy->mainThread) return Steinberg_kResultFalse;
  Steinberg_Vst_IConnectionPoint* to = proxy->peer.load(std::memory_order_acquire);
  if (!to) return Steinberg_kResultFalse;
  if (proxy->audioThread && proxy->audioThread->load(std::memory_order_acquire) == caller)
    return Steinberg_kResultFalse;
  return to->lpVtbl->notify(to, msg);
}

/** [main-thread] A line to `peer`, delivering on this thread only. */
inline Vst3ConnectionProxy* makeVst3ConnectionProxy(
    Steinberg_Vst_IConnectionPoint* peer, const std::atomic<std::thread::id>* audioThread) {
  static Steinberg_Vst_IConnectionPointVtbl v = {cpxQuery,   cpxAddRef,  cpxRelease,
                                                 cpxConnect, cpxConnect, cpxNotify};
  auto* proxy = new Vst3ConnectionProxy();
  proxy->lpVtbl = &v;
  proxy->peer.store(peer, std::memory_order_release);
  proxy->mainThread = std::this_thread::get_id();
  proxy->audioThread = audioThread;
  return proxy;
}

/** [main-thread] Cut the line and let go of it: whatever the plugin still
 *  holds of it answers false from now on. */
inline void cutVst3ConnectionProxy(Vst3ConnectionProxy*& proxy) {
  if (!proxy) return;
  proxy->peer.store(nullptr, std::memory_order_release);
  proxy->audioThread = nullptr;
  cpxRelease(proxy);
  proxy = nullptr;
}

/** A VST3 string -- UTF-16, up to 128 units -- as UTF-8, which is what every
 *  string a caller of this host sees is. Narrowed one unit at a time, as it
 *  was, "µs" and "Größe" came out as Latin-1 bytes: invalid UTF-8 in a
 *  parameter list, and anything outside Latin-1 cut to garbage. */
inline std::string utf8FromVst3(const Steinberg_char16* text, int capacity = 128) {
  std::string out;
  if (!text) return out;
  for (int i = 0; i < capacity && text[i]; ++i) {
    uint32_t cp = (uint32_t) text[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < capacity && text[i + 1] >= 0xDC00 &&
        text[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + ((uint32_t) text[i + 1] - 0xDC00);
      ++i;
    } else if (cp >= 0xD800 && cp <= 0xDFFF) {
      cp = 0xFFFD;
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

} // namespace detail

class Vst3Plugin;
inline std::unique_ptr<HostedPlugin> loadVst3(const PluginDescription&);

/** The VST3 side of it: a module's component and its controller, connected
 *  to each other and driven as HostedPlugin describes. Made by loadVst3();
 *  the COM objects above are what it hands the plugin. */
class Vst3Plugin final : public HostedPlugin {
public:
  /** [main-thread, audio stopped] Release, close the editor, disconnect and
   *  terminate both halves, and close the module. */
  ~Vst3Plugin() override { unload(); }

  const PluginDescription& description() const override { return desc_; }
  bool isValid() const override { return processor_ != nullptr; }

  bool prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels = 2) override {
    if (!processor_ || !component_) return false;
    const detail::SwitchingPlugin switching(handler_);
    if (active_) release();
    tellController(early_); // what the last block left: its boxes are made anew below
    // Before anything is laid out for the parameters, and while nothing runs
    // that reads them.
    if (handler_.infoStale.load(std::memory_order_acquire)) refreshParameterInfo();
    if (listStale_) readParameters();
    readMidiMap();
    readBusKinds();

    maxBlock_ = maxBlockSize > 0 ? maxBlockSize : 1;
    channels_ = numChannels > 0 ? (numChannels > 8 ? 8 : numChannels) : 1;
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;

    negotiateBuses();

    Steinberg_Vst_ProcessSetup setup{};
    processMode_ = offline_ ? Steinberg_Vst_ProcessModes_kOffline : Steinberg_Vst_ProcessModes_kRealtime;
    setup.processMode = processMode_;
    setup.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
    setup.maxSamplesPerBlock = (Steinberg_int32) maxBlock_;
    setup.sampleRate = sampleRate_;
    if (processor_->lpVtbl->setupProcessing(processor_, &setup) != Steinberg_kResultOk)
      return false;

    // The main buses on, or a host gets silence out of a plugin that is
    // working, and of the others the ones that were asked for. All of them
    // were, and a compressor told that its sidechain is connected listens to
    // it: to silence, here, and it did not compress.
    for (Steinberg_int32 dir = 0; dir < 2; ++dir) {
      const Steinberg_Vst_BusDirection d =
          dir == 0 ? Steinberg_Vst_BusDirections_kInput : Steinberg_Vst_BusDirections_kOutput;
      const Steinberg_int32 n =
          component_->lpVtbl->getBusCount(component_, Steinberg_Vst_MediaTypes_kAudio, d);
      for (Steinberg_int32 i = 0; i < n; ++i)
        component_->lpVtbl->activateBus(component_, Steinberg_Vst_MediaTypes_kAudio, d, i,
                                        i == 0 || busWanted(dir == 0, (size_t) i) ? 1 : 0);
      const Steinberg_int32 e =
          component_->lpVtbl->getBusCount(component_, Steinberg_Vst_MediaTypes_kEvent, d);
      for (Steinberg_int32 i = 0; i < e; ++i)
        component_->lpVtbl->activateBus(component_, Steinberg_Vst_MediaTypes_kEvent, d, i, 1);
    }

    component_->lpVtbl->setActive(component_, 1);
    active_ = true;

    // A buffer for every bus at its agreed width -- the plugin reads its
    // sidechain and its second channel from these whatever the caller has.
    layoutBuses(inWidth_, inStorage_, inPtrs_, inBuses_);
    layoutBuses(outWidth_, outStorage_, outPtrs_, outBuses_);
    for (const bool input : {true, false}) {
      const std::vector<Steinberg_Vst_AudioBusBuffers>& all = input ? inBuses_ : outBuses_;
      laySideBuses(input, all.size(), maxBlock_);
      for (size_t b = 1; b < all.size(); ++b) {
        float* const* channels = all[b].Steinberg_Vst_AudioBusBuffers_channelBuffers32;
        side_[input ? 0 : 1][b].channels.assign(channels, channels + all[b].numChannels);
      }
    }
    // Room for a full MidiBuffer of notes, for a plugin with an event input
    // to hear them on. process() lists none for any other, and the 48 KB was
    // held by every effect for nothing.
    if (acceptsMidi_) events_.reserve((size_t) MidiBuffer::kMaxEvents + MidiBuffer::kMaxSysex);
    // queues_ carries BOTH the caller's queued parameter changes and the
    // controller messages translated out of this block's MIDI, so it is sized
    // for both. Sizing it for one would silently drop the other's tail.
    layAutomation();
    movePoints_.clear();
    movePoints_.reserve((size_t) movesRoom_ * 3); // the step, the sample before it, and the block's start
    held_.clear();
    for (const Span& span : spans_)
      held_.push_back(controller_->lpVtbl->getParamNormalized(controller_, (Steinberg_Vst_ParamID) span.id));
    heard_.reset(spans_.empty() ? nullptr : new Mailbox[spans_.size()]);
    given_.reset(spans_.empty() ? nullptr : new Mailbox[spans_.size()]);
    heardCount_ = spans_.size();
    queues_.reserve(params_.size() + kMaxQueuedParams + (size_t) MidiBuffer::kMaxEvents + movesRoom_);
    if (midiMapping_) {
      controllerMoves_.reserve((size_t) MidiBuffer::kMaxEvents);
      controllerPoints_.resize((size_t) MidiBuffer::kMaxEvents);
    }
    // Room for every parameter the controller has, hidden ones included, to
    // report a change in the same block -- a preset recalled on the audio
    // thread does exactly that. A LISTED parameter's newest value always
    // reaches drainParameterEdits() (its own mailbox). The ones the host does
    // not list -- hidden, the controller's business only -- are found by a
    // walk capped at 64 a block, and travel by a bounded queue that refuses
    // the newest when it is full: a limit, stated, rather than a promise.
    {
      const Steinberg_int32 n = controller_ ? controller_->lpVtbl->getParameterCount(controller_)
                                            : (Steinberg_int32) params_.size();
      const size_t room = (size_t) (n > 0 ? n : 0) + 16;
      outQueues_.clear();
      outQueues_.reserve(room < kMaxOutQueues ? room : kMaxOutQueues);
      std::fill(outSlotOf_.begin(), outSlotOf_.end(), -1);
    }

    processor_->lpVtbl->setProcessing(processor_, 1);
    processing_ = true;
    return true;
  }

  void release() override {
    const detail::SwitchingPlugin switching(handler_);
    lastProcessNs_.store(0, std::memory_order_relaxed); // no block to wait for
    if (processing_ && processor_) {
      processor_->lpVtbl->setProcessing(processor_, 0);
      processing_ = false;
    }
    if (active_ && component_) {
      component_->lpVtbl->setActive(component_, 0);
      active_ = false;
    }
  }

  void reset() override {
    // VST3 has no reset(); a host cycles processing off and on, which is what
    // the spec says clears a plugin's internal state.
    if (!processor_ || !processing_) return;
    // Not inside a process() of flushWhileIdle()'s, which the caller, on
    // another thread, cannot see: it waits as process() does.
    bool expected = false;
    while (!gate_.compare_exchange_weak(expected, true, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
      expected = false;
      std::this_thread::yield();
    }
    processor_->lpVtbl->setProcessing(processor_, 0);
    processor_->lpVtbl->setProcessing(processor_, 1);
    gate_.store(false, std::memory_order_release);
  }

  void process(AudioBlock<float>& io, const MidiBuffer* midi = nullptr) override;

  uint32_t latencySamples() const override {
    return processor_ ? (uint32_t) processor_->lpVtbl->getLatencySamples(processor_) : 0;
  }
  bool takeRestartRequest() override {
    return handler_.restartRequested.exchange(false, std::memory_order_acq_rel);
  }
  bool takeStateDirty() override {
    return handler_.stateDirty.exchange(false, std::memory_order_acq_rel);
  }
  /** ChannelContext::IInfoListener, on the controller. The colour is ARGB. */
  bool setTrackInfo(const TrackInfo& track) override {
    if (!controller_) return false;
    Steinberg_Vst_ChannelContext_IInfoListener* listener = nullptr;
    if (controller_->lpVtbl->queryInterface(controller_, Steinberg_Vst_ChannelContext_IInfoListener_iid,
                                            (void**) &listener) != Steinberg_kResultOk ||
        !listener)
      return false;
    detail::Vst3AttributeList* list = detail::makeVst3AttributeList();
    if (track.hasName) {
      std::vector<Steinberg_Vst_TChar> name = detail::vst3Utf16(track.name, 4095);
      detail::alSetInt(list, Steinberg_Vst_ChannelContext_kChannelNameLengthKey, (Steinberg_int64) name.size());
      name.push_back(0);
      detail::alSetString(list, Steinberg_Vst_ChannelContext_kChannelNameKey, name.data());
    }
    if (track.hasColour)
      detail::alSetInt(list, Steinberg_Vst_ChannelContext_kChannelColorKey,
                       (Steinberg_int64) (((uint32_t) track.alpha << 24) | ((uint32_t) track.red << 16) |
                                          ((uint32_t) track.green << 8) | (uint32_t) track.blue));
    const Steinberg_tresult heard = listener->lpVtbl->setChannelContextInfos(
        listener, reinterpret_cast<Steinberg_Vst_IAttributeList*>(list));
    detail::alRelease(list);
    listener->lpVtbl->release(listener);
    return heard == Steinberg_kResultOk;
  }
  bool takeParameterInfoChanged() override {
    if (handler_.infoStale.load(std::memory_order_acquire)) refreshParameterInfo();
    const bool changed = infoChanged_;
    infoChanged_ = false;
    return changed;
  }
  uint32_t tailSamples() const override {
    return processor_ ? (uint32_t) processor_->lpVtbl->getTailSamples(processor_) : 0;
  }
  bool acceptsMidi() const override { return acceptsMidi_; }
  bool hasAudioInput() const override { return hasAudioInput_; }

  int numParameters() const override { return (int) params_.size(); }
  const HostedParam& parameter(int index) const override { return params_[(size_t) index]; }

  double parameterValue(int index) const override {
    if (!controller_ || index < 0 || index >= numParameters()) return 0.0;
    // VST3 speaks NORMALISED everywhere; the plain value is the plugin's own
    // idea and has to be asked for separately.
    const double norm = controller_->lpVtbl->getParamNormalized(
        controller_, (Steinberg_Vst_ParamID) params_[(size_t) index].id);
    return controller_->lpVtbl->normalizedParamToPlain(
        controller_, (Steinberg_Vst_ParamID) params_[(size_t) index].id, norm);
  }

  bool setParameterValue(int index, double value) override {
    if (!controller_ || index < 0 || index >= numParameters()) return false;
    if (params_[(size_t) index].readOnly) return false;
    const auto id = (Steinberg_Vst_ParamID) params_[(size_t) index].id;
    double norm = value == value ? controller_->lpVtbl->plainParamToNormalized(controller_, id, value) : value;
    if (!(norm == norm)) return false; // a NaN is no value
    norm = norm < 0.0 ? 0.0 : (norm > 1.0 ? 1.0 : norm);
    // The controller hears what has played before what is set now: a program
    // told to it later would take this with it. The program itself is a
    // preset, before which what was set is heard, as in loadPreset().
    const bool program = hasProgramParam_ && id == programParam_;
    double waiting = 0.0;
    bool before = false;
    for (size_t i = 0; program && i < params_.size() && !before; ++i)
      before = i != (size_t) index && pending_.peek(i, waiting);
    if (before) settle();
    if (heardAny_.load(std::memory_order_acquire) || outAny_.load(std::memory_order_acquire)) tellController(early_);
    detail::dropValues(early_, program ? -1 : index);
    // The PROCESSOR is told at its next block -- writing into a plugin that is
    // processing is the race the event list exists to avoid -- and the
    // controller immediately, so a read-back is coherent.
    if (!postToProcessor(id, norm)) return false;
    controller_->lpVtbl->setParamNormalized(controller_, id, norm);
    return true;
  }

  double toNormalised(int index, double plain) const override {
    if (!controller_ || index < 0 || index >= numParameters()) return 0.0;
    const double n = controller_->lpVtbl->plainParamToNormalized(
        controller_, (Steinberg_Vst_ParamID) params_[(size_t) index].id, plain);
    return n >= 0.0 ? (n > 1.0 ? 1.0 : n) : 0.0;
  }
  double fromNormalised(int index, double normalised) const override {
    if (!controller_ || index < 0 || index >= numParameters()) return 0.0;
    return controller_->lpVtbl->normalizedParamToPlain(
        controller_, (Steinberg_Vst_ParamID) params_[(size_t) index].id,
        normalised >= 0.0 ? (normalised > 1.0 ? 1.0 : normalised) : 0.0);
  }

  std::string parameterText(int index, double value) const override {
    if (!controller_ || index < 0 || index >= numParameters()) return std::string();
    const auto id = (Steinberg_Vst_ParamID) params_[(size_t) index].id;
    const double norm = controller_->lpVtbl->plainParamToNormalized(controller_, id, value);
    Steinberg_Vst_String128 text{};
    if (controller_->lpVtbl->getParamStringByValue(controller_, id, norm, text) !=
        Steinberg_kResultOk)
      return std::string();
    return withUnit(detail::utf8FromVst3(text), paramUnits_[(size_t) index]);
  }
  /** The plugin's text for a value with the unit it names beside it, where a
   *  VST3 plugin has it: "-6.0" and "dB". Shown as it came, it was a bare
   *  number. Not after a word ("Off"), nor after a unit that is in the text
   *  already ("2.30 kHz", for one in Hz). */
  static std::string withUnit(std::string text, const std::string& unit) {
    if (text.empty() || unit.empty()) return text;
    if (text.size() >= unit.size() && text.compare(text.size() - unit.size(), unit.size(), unit) == 0)
      return text;
    size_t at = text.find_first_not_of(" +-");
    const bool number = at != std::string::npos &&
                        ((text[at] >= '0' && text[at] <= '9') || text[at] == '.' || text[at] == ',' ||
                         text.compare(at, 3, "inf") == 0 || text.compare(at, 2, "oo") == 0 ||
                         text.compare(at, 3, "\xE2\x88\x9E") == 0);
    // A letter or a sign that is no part of a number is a unit of its own.
    if (!number || text.find_first_not_of("0123456789.,+- e'inofINF\xE2\x88\x9E", at) != std::string::npos)
      return text;
    return text + " " + unit;
  }

  const MidiBuffer& producedMidi() const override { return produced_; }

  std::vector<HostedBus> buses(bool input) const override {
    std::vector<HostedBus> all;
    if (!component_) return all;
    const Steinberg_Vst_BusDirection dir =
        input ? Steinberg_Vst_BusDirections_kInput : Steinberg_Vst_BusDirections_kOutput;
    const Steinberg_int32 n = (std::min)(
        component_->lpVtbl->getBusCount(component_, Steinberg_Vst_MediaTypes_kAudio, dir),
        (Steinberg_int32) kMaxBuses);
    for (Steinberg_int32 i = 0; i < n; ++i) {
      Steinberg_Vst_BusInfo info{};
      HostedBus bus;
      if (component_->lpVtbl->getBusInfo(component_, Steinberg_Vst_MediaTypes_kAudio, dir, i,
                                         &info) == Steinberg_kResultOk) {
        bus.name = detail::utf8FromVst3(info.name);
        if (info.channelCount > 0)
          bus.channels = (std::min)((uint32_t) info.channelCount, (uint32_t) kMaxBusChannels);
      }
      all.push_back(bus);
    }
    return all;
  }

  bool hasBypass() const override { return bypassParam_ >= 0; }
  bool isBypassed() const override {
    return bypassParam_ >= 0 && parameterValue(bypassParam_) >= 0.5;
  }
  bool setBypassed(bool bypassed) override {
    if (bypassParam_ < 0) return false;
    return setParameterValue(bypassParam_, bypassed ? 1.0 : 0.0);
  }

  /** The window kind this platform hands over. */
  static Steinberg_FIDString nativePlatformType() {
#if defined(_WIN32)
    return Steinberg_kPlatformTypeHWND;
#elif defined(__APPLE__)
    return Steinberg_kPlatformTypeNSView;
#else
    return Steinberg_kPlatformTypeX11EmbedWindowID;
#endif
  }

  bool hasEditor() const override { return hasEditor_; }

  bool openEditor(void* parent) override {
    if (view_ || !parent || !controller_) return false;
    // The scale goes on BEFORE attach: that is what decides how big the
    // window it creates is.
    const bool applyScale = editorScale_ > 0.0;
    // "editor" is the name the format reserves for the main one. Asking for
    // any other name is asking for a view a host has no contract with.
    view_ = controller_->lpVtbl->createView(controller_, Steinberg_Vst_ViewType_kEditor);
    if (!view_) return false;
    if (view_->lpVtbl->isPlatformTypeSupported(view_, nativePlatformType()) !=
        Steinberg_kResultOk) {
      view_->lpVtbl->release(view_);
      view_ = nullptr;
      return false;
    }
    // The frame goes on BEFORE attach: a plugin that wants to size itself
    // does it during attach, and a view with no frame at that moment has
    // nobody to ask.
    frame_.lpVtbl = detail::plugFrameVtbl();
    frame_.resizeRequested = false;
    view_->lpVtbl->setFrame(view_, (Steinberg_IPlugFrame*) &frame_);
    if (applyScale) applyScaleToView();
    if (view_->lpVtbl->attached(view_, parent, nativePlatformType()) != Steinberg_kResultOk) {
#if defined(__linux__)
      frame_.runLoop.calls.clear();
#endif
      view_->lpVtbl->setFrame(view_, nullptr);
      view_->lpVtbl->release(view_);
      view_ = nullptr;
      return false;
    }
    return true;
  }

  void closeEditor() override {
    if (!view_) return;
    // removed() before the frame is taken away and before release: the view
    // is still attached to a window the caller owns, and detaching it after
    // dropping the reference means detaching nothing.
    view_->lpVtbl->removed(view_);
#if defined(__linux__)
    frame_.runLoop.calls.clear(); // whatever it forgot, before the view it points into goes
#endif
    view_->lpVtbl->setFrame(view_, nullptr);
    view_->lpVtbl->release(view_);
    view_ = nullptr;
  }

  /** The same as CLAP, and for the same reason: only X11 has no loop of its
   *  own to run the view. */
  void idleEditor() override {
#if defined(__linux__)
    frame_.runLoop.calls.run();
#endif
  }

  bool setEditorScale(double scale) override {
    if (!(scale > 0.0)) return false;
    editorScale_ = scale;
    // Remembered even with no view open, because a host knows the scale
    // before it knows the window -- and applying it at attach is the only way
    // the FIRST window comes up the right size rather than being corrected a
    // frame later.
    if (!view_) return true;
    return applyScaleToView();
  }

  bool editorSize(uint32_t& width, uint32_t& height) const override {
    if (!view_) return false;
    Steinberg_ViewRect rect{};
    if (view_->lpVtbl->getSize(view_, &rect) != Steinberg_kResultOk) return false;
    width = (uint32_t) (rect.right - rect.left);
    height = (uint32_t) (rect.bottom - rect.top);
    return true;
  }

  /** VST3's way: a view that canResize() is asked to constrain the size
   *  (checkSizeConstraint), then given it with onSize(), as Steinberg's
   *  hosts do when a plugin window's frame is dragged. */
  bool setEditorSize(uint32_t width, uint32_t height) override {
    if (!view_ || width == 0 || height == 0) return false;
    if (view_->lpVtbl->canResize(view_) != Steinberg_kResultTrue) return false;
    Steinberg_ViewRect rect{0, 0, (Steinberg_int32) width, (Steinberg_int32) height};
    view_->lpVtbl->checkSizeConstraint(view_, &rect);
    if (rect.right - rect.left <= 0 || rect.bottom - rect.top <= 0) return false;
    return view_->lpVtbl->onSize(view_, &rect) == Steinberg_kResultOk;
  }

  size_t drainParameterEdits(std::vector<ParamEdit>& out) override {
    flushWhileIdle();
    if (handler_.midiMapStale.load(std::memory_order_acquire)) readMidiMap();
    const size_t before = out.size();
    std::vector<ParamEdit> early;
    early.swap(early_);
    out.insert(out.end(), early.begin(), early.end());
    // What the plugin said through the component handler, in order, from
    // whichever thread it said it on.
    ParamEdit edit;
    while (edits_.pop(edit)) out.push_back(edit);
    // What the processor reported from its blocks. The controller is told
    // here, on its own thread, or a plugin whose DSP moves a value -- or
    // publishes a meter as a read-only parameter -- shows the old one in its
    // own editor for ever; and the caller hears it as an edit like any other,
    // unless it is a meter, which is nobody's edit.
    //
    // The newest value of each listed parameter, from its own mailbox. They
    // came through one queue of 1,024 before, and the NEWEST were the ones a
    // full queue refused: a meter reporting every block filled it between
    // two drains, and anything else the DSP moved in that time was lost --
    // the editor and the caller kept the old value for good.
    tellController(out);
    // The ones the host does not list -- hidden parameters, the controller's
    // business only -- by queue.
    QueuedParam change;
    while (outChanges_.pop(change))
      if (controller_ && change.load == loads_.load(std::memory_order_acquire))
        controller_->lpVtbl->setParamNormalized(controller_, change.id, change.value);
    // A plugin that reported kParamValuesChanged is owed a re-read. Doing it
    // here rather than inside restartComponent keeps the host off the
    // plugin's own stack, and this is a plain main-thread call.
    if (handler_.valuesStale.exchange(false, std::memory_order_acq_rel) && controller_) {
      for (size_t i = 0; i < params_.size(); ++i) {
        const auto id = (Steinberg_Vst_ParamID) params_[i].id;
        const double norm = controller_->lpVtbl->getParamNormalized(controller_, id);
        out.push_back({ParamEdit::Kind::kValue, (int) i,
                       controller_->lpVtbl->normalizedParamToPlain(controller_, id, norm)});
      }
    }
    // A meter is nobody's edit, whichever way it was told of.
    out.erase(std::remove_if(out.begin() + (ptrdiff_t) before, out.end(),
                             [this](const ParamEdit& e) {
                               return e.index >= 0 && (size_t) e.index < params_.size() &&
                                      params_[(size_t) e.index].readOnly;
                             }),
              out.end());
    return out.size() - before;
  }

  int numPresets() const override { return (int) presetNames_.size(); }
  std::string presetName(int index) const override {
    if (index < 0 || index >= numPresets()) return std::string();
    return presetNames_[(size_t) index];
  }
  bool loadPreset(int index) override {
    if (index < 0 || index >= numPresets() || !hasProgramParam_ || !controller_) return false;
    // Selected through the parameter the plugin flagged kIsProgramChange,
    // which is the only way VST3 offers -- there is no "load program" call.
    //
    // And it goes to BOTH sides, exactly like any other parameter. Telling
    // only the controller moves the editor and leaves the processor on the
    // old preset, which is a plugin whose knobs say one thing and whose
    // sound says another. In a separate-component plugin that is the whole
    // failure; in a single-component one it happens to work, which is worse,
    // because it works until the first plugin that is not built like ours.
    //
    // What was set before it first: in the same block as the program, a knob
    // turned before it was heard after it, and was not where the preset has it.
    settle();
    tellController(early_);
    const double norm = (std::min)((double) index / presetSteps(), 1.0);
    const Steinberg_Vst_ParamID id = programParam_;
    if (!postToProcessor(id, norm)) return false;
    controller_->lpVtbl->setParamNormalized(controller_, id, norm);
    return true;
  }
  /** What the program control stands at, which its window moves too. */
  int currentPreset() const override {
    if (!hasProgramParam_ || !controller_ || numPresets() == 0) return -1;
    const double at = controller_->lpVtbl->getParamNormalized(controller_, programParam_) * presetSteps();
    return at >= 0.0 && at < (double) numPresets() - 0.5 ? (int) (at + 0.5) : -1;
  }

  bool saveState(std::vector<uint8_t>& out) const override;
  bool loadState(const uint8_t* data, size_t size) override { return restore(data, size, nullptr); }
  bool loadPresetState(const uint8_t* data, size_t size, const std::string& path) override {
    detail::Vst3PresetOrigin origin(path);
    return restore(data, size, (Steinberg_Vst_IStreamAttributes*) &origin);
  }

private:
  bool restore(const uint8_t* data, size_t size, Steinberg_Vst_IStreamAttributes* origin);

  friend std::unique_ptr<HostedPlugin> loadVst3(const PluginDescription&);
  Vst3Plugin() = default;

  static constexpr size_t kMaxQueuedParams = 64;
  /** Output changes to parameters the host does not list, on their way to
   *  the main thread, and the most parameters one block may report. */
  static constexpr size_t kMaxOutChanges = 1024;
  static constexpr size_t kMaxOutQueues = 4096;

  void unload();
  void readCapabilities();

  /** One parameter value on its way across a thread boundary, normalised as
   *  VST3 speaks it: a host write waiting to become a point in the next
   *  block's IParameterChanges, or a change the plugin reported in process()
   *  waiting for the main thread to hand it to the controller. */
  struct QueuedParam {
    Steinberg_Vst_ParamID id;
    double value;
    uint32_t load = 0; ///< loads_ as it was sent.
  };

  detail::LibHandle lib_ = nullptr;
  bool moduleEntered_ = false; // its exit is owed only after this
  Steinberg_IPluginFactory* factory_ = nullptr;
  /** What both halves' initialize() is given; this object's reference. */
  detail::Vst3HostContext* context_ = nullptr;
  Steinberg_Vst_IComponent* component_ = nullptr;
  /** terminate() is owed only for an initialize() that succeeded. */
  bool componentInitialized_ = false;
  Steinberg_Vst_IAudioProcessor* processor_ = nullptr;
  Steinberg_Vst_IEditController* controller_ = nullptr;
  /** Looked up once, because CC and pitch bend have no event form in this
   *  format and every block that carries one needs the mapping. */
  Steinberg_Vst_IMidiMapping* midiMapping_ = nullptr;
  /** What it answered, for each channel and controller: a parameter's id, or
   *  kUnmapped. It is the UI thread's to ask, and process() asked it for every
   *  message -- of a plugin that may be changing it, its user having just
   *  learned a knob. Each entry is read by itself, so a block that meets the
   *  table half read again has old answers and new ones, and no wrong one. */
  std::unique_ptr<std::atomic<uint32_t>[]> midiMap_;
  static constexpr uint32_t kUnmapped = 0xFFFFFFFFu;
  static constexpr int kMappedControllers = Steinberg_Vst_ControllerNumbers_kCtrlProgramChange + 1;
  /** [main-thread] */
  void readMidiMap() {
    handler_.midiMapStale.store(false, std::memory_order_release); // and then the answers: a later one says so again
    if (!midiMapping_) return;
    if (!midiMap_) {
      midiMap_.reset(new std::atomic<uint32_t>[(size_t) (16 * kMappedControllers)]);
      for (int i = 0; i < 16 * kMappedControllers; ++i) midiMap_[(size_t) i].store(kUnmapped, std::memory_order_relaxed);
    }
    for (int channel = 0; channel < 16; ++channel)
      for (int controller = 0; controller < kMappedControllers; ++controller) {
        Steinberg_Vst_ParamID id = 0;
        const bool mapped = midiMapping_->lpVtbl->getMidiControllerAssignment(
                                midiMapping_, 0, (Steinberg_int16) channel, (Steinberg_Vst_CtrlNumber) controller,
                                &id) == Steinberg_kResultOk;
        midiMap_[(size_t) (channel * kMappedControllers + controller)].store(mapped ? (uint32_t) id : kUnmapped,
                                                                            std::memory_order_relaxed);
      }
  }
  bool controllerIsSeparate_ = false;
  /** The two halves' IConnectionPoints, joined at load and parted at unload,
   *  for a plugin whose controller is a separate object. */
  Steinberg_Vst_IConnectionPoint* componentPoint_ = nullptr;
  Steinberg_Vst_IConnectionPoint* controllerPoint_ = nullptr;
  /** What each half is connected to: the line to the other one. */
  detail::Vst3ConnectionProxy* toController_ = nullptr;
  detail::Vst3ConnectionProxy* toComponent_ = nullptr;
  /** The thread inside process() while it is there, else none: a message a
   *  plugin sends from there is not delivered. */
  std::atomic<std::thread::id> processThread_{std::thread::id()};
  Steinberg_int32 processMode_ = Steinberg_Vst_ProcessModes_kRealtime; // as prepared

  /** The component handler's forward: an edit from the controller, queued
   *  for the processor's next block like any parameter change. */
  static void forwardEdit(void* owner, Steinberg_Vst_ParamID id, double normalized) {
    static_cast<Vst3Plugin*>(owner)->postToProcessor(id, normalized);
  }

  /** [main-thread, not active] Whether it has an audio input and takes notes.
   *  By every prepare() as well as at load: a plugin may change its buses
   *  (kIoChanged), and one that gained its note input then was never played. */
  void readBusKinds() {
    const auto inputs = [&](Steinberg_Vst_MediaType type) {
      return component_->lpVtbl->getBusCount(component_, type, Steinberg_Vst_BusDirections_kInput) > 0;
    };
    hasAudioInput_ = inputs(Steinberg_Vst_MediaTypes_kAudio);
    acceptsMidi_ = inputs(Steinberg_Vst_MediaTypes_kEvent);
  }
  /** [main-thread] One listed parameter, as the plugin describes it now. */
  HostedParam describe(const Steinberg_Vst_ParameterInfo& info) const;
  /** [main-thread, not processing] The parameter list, read from scratch,
   *  and everything laid out by it. */
  void readParameters();
  /** [main-thread] What each parameter is called, read again in its place. A
   *  list with other parameters in it is left as it is, for prepare(): the
   *  audio thread goes by the places. */
  void refreshParameterInfo();
  /** The list is to be read again; the caller is owed the news of new names. */
  bool listStale_ = false, infoChanged_ = false;

  /** What a listed parameter was last set to, until the next block. */
  detail::PendingParams pending_;
  struct Mailbox {
    std::atomic<double> value{0.0};
    std::atomic<uint32_t> load{0}; ///< loads_ as its block began.
    std::atomic<uint64_t> turn{0}; ///< Which block, by blockTurn_.
    std::atomic<bool> dirty{false};
    void put(double v, uint32_t loads, uint64_t at) {
      value.store(v, std::memory_order_relaxed);
      turn.store(at, std::memory_order_relaxed);
      load.store(loads, std::memory_order_relaxed);
      dirty.store(true, std::memory_order_release);
    }
  };
  /** [main-thread] Take what `box` holds of listed parameter `index`. Not what
   *  is older than a loadState(): the controller was given that, and then the
   *  automation played before it, which the next save wrote. Nor what is older
   *  than a value on its way to the processor, whose block empties the box: it
   *  stays, and `left` says that something did. */
  bool takeFrom(Mailbox& box, size_t index, double& value, bool& left) {
    if (!box.dirty.load(std::memory_order_acquire)) return false;
    double set = 0.0;
    if (pending_.peek(index, set)) {
      left = true;
      return false;
    }
    if (!box.dirty.exchange(false, std::memory_order_acq_rel)) return false;
    value = box.value.load(std::memory_order_acquire);
    return box.load.load(std::memory_order_relaxed) == loads_.load(std::memory_order_acquire);
  }
  /** Edits heard before their time, by what must not be overwritten by them:
   *  the next drainParameterEdits() begins with these. */
  std::vector<ParamEdit> early_;
  /** What a block left for the controller, on its way there. */
  struct Told {
    uint64_t order; ///< The block; in it the program, what was set, what was automated, what the plugin made.
    size_t index;
    double value;
    bool made; ///< By the plugin: news to the caller.
  };
  std::vector<Told> told_;
  void tellController(std::vector<ParamEdit>& out);
  /** The other direction: the newest value the processor reported for each
   *  listed parameter, until drainParameterEdits() takes it. */
  std::unique_ptr<Mailbox[]> outBoxes_;
  /** Automation: this block's points; the value each parameter was left at,
   *  or NaN for one nobody here has moved since the plugin may have; and the
   *  newest of each for the controller, until drainParameterEdits(). As many
   *  as spans_, and nothing without room for automation. */
  std::vector<detail::ParamQueue::Point> movePoints_;
  std::vector<double> held_;
  std::unique_ptr<Mailbox[]> heard_;
  size_t heardCount_ = 0;
  /** What setParameterValue() last had delivered, and in which block: see
   *  tellController(). As many as heard_, never `dirty`. */
  std::unique_ptr<Mailbox[]> given_;
  std::atomic<bool> heardAny_{false}, heldStale_{false};
  void addMoves(uint32_t frames);
  size_t outBoxCount_ = 0;
  std::atomic<bool> outAny_{false};
  /** Each listed parameter's queue in the block under way, or -1. */
  std::vector<int32_t> outSlotOf_;

  /**
   * A value on its way to the processor's next block, from any thread.
   *
   * A listed parameter keeps its newest one. The others go through a queue, and
   * false is for one of those when it is full.
   */
  bool postToProcessor(Steinberg_Vst_ParamID id, double normalized) {
    const int index = paramIndex_.find((uint32_t) id);
    if (index < 0 || (size_t) index >= params_.size()) {
      if (!queued_.push({id, normalized, loads_.load(std::memory_order_relaxed)})) return false;
      queuedAny_.store(true, std::memory_order_release);
    } else {
      pending_.post((size_t) index, normalized);
    }
    // One the plugin makes in a flush is no reason for another: that would
    // make it again, and so on until audio runs. It waits for a block.
    if (!flushing_.load(std::memory_order_relaxed) ||
        processThread_.load(std::memory_order_acquire) != std::this_thread::get_id())
      flushOwed_.store(true, std::memory_order_release);
    return true;
  }
  /** [main-thread] The changes no block has come to take, given to the
   *  processor as VST3 has it: a process() of no samples and no buffers. It
   *  heard them at its next block and not before, so a project saved while
   *  the song was stopped had the values from before them, and an editor
   *  drawing what its processor reports stood still.
   *
   *  Only with the plugin active and audio idle for a tenth of a second: until
   *  then the next block does it. The gate keeps one that starts meanwhile
   *  from running beside this. */
  void flushWhileIdle();
  /** Process() with this block's parameter changes, both ways: queues_ in,
   *  and what the processor reports to the mailboxes. */
  void callProcessor(Steinberg_Vst_ProcessData& data);
  /** The host's own changes into queues_, which is empty before. */
  void takeHostChanges();
  static int64_t steadyNs() {
    return (int64_t) std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  static constexpr int64_t kIdleNs = 100000000;
  /** Inside process() or reset(), on whichever thread. */
  std::atomic<bool> gate_{false};
  std::atomic<int64_t> lastProcessNs_{0};
  /** Something is waiting that a flush is to deliver if no block does; and
   *  one is under way, on the thread processThread_ names. */
  std::atomic<bool> flushOwed_{false}, flushing_{false};
  /** A hidden parameter's change is waiting in queued_. */
  std::atomic<bool> queuedAny_{false};
  /** Counts loadState(): one that was sent before the last is dropped, or it
   *  would land on top of what was loaded. */
  std::atomic<uint32_t> loads_{0};
  uint32_t blockLoads_ = 0; ///< As the block under way began.
  uint64_t blockTurn_ = 0;  ///< Counts them.
  void settle();

  PluginDescription desc_;
  std::vector<HostedParam> params_;
  detail::ParamIdIndex paramIndex_;

  uint32_t maxBlock_ = 0, channels_ = 2;
  bool active_ = false, processing_ = false;
  bool acceptsMidi_ = false, hasAudioInput_ = true;
  int bypassParam_ = -1;
  /** The plugin's program-change control, which may be one it hides, and the
   *  steps it counts. The presets themselves are named by the program list of
   *  the unit it is in, not by the parameter. */
  double presetSteps() const {
    return programSteps_ > 0 ? (double) programSteps_ : numPresets() > 1 ? (double) (numPresets() - 1) : 1.0;
  }
  Steinberg_Vst_ParamID programParam_ = 0;
  Steinberg_int32 programSteps_ = 0;
  Steinberg_Vst_UnitID programUnit_ = 0;
  bool hasProgramParam_ = false;
  std::vector<std::string> presetNames_;
  /** The unit of measure each listed parameter names beside its text. */
  std::vector<std::string> paramUnits_;
  /** The groups, which VST3 calls units: each one's path, "Part 1/Filter", and
   *  its list of programs. The root is the plugin, and no group. */
  struct Group {
    Steinberg_Vst_UnitID id, parent;
    Steinberg_Vst_ProgramListID programs;
    std::string name;
  };
  std::vector<Group> groups_;
  void readGroups();
  std::string groupPath(Steinberg_Vst_UnitID unit) const;
  /** The names in the program list of programUnit_. After readParameters(). */
  void readPrograms();
  /** Ask the view for its scale interface and hand the factor over. A view
   *  that does not implement it is saying it is not DPI aware, which is a
   *  legitimate thing to say. */
  bool applyScaleToView() {
    if (!view_) return false;
    Steinberg_IPlugViewContentScaleSupport* support = nullptr;
    if (view_->lpVtbl->queryInterface(view_, Steinberg_IPlugViewContentScaleSupport_iid,
                                      (void**) &support) != Steinberg_kResultOk ||
        !support)
      return false;
    const Steinberg_tresult result =
        support->lpVtbl->setContentScaleFactor(support, (float) editorScale_);
    support->lpVtbl->release(support);
    return result == Steinberg_kResultOk;
  }

  detail::ComponentHandler handler_;
  /** The handler's edits, filled from any thread, drained on the main one. */
  detail::MpscQueue<ParamEdit, detail::ComponentHandler::kMaxEdits> edits_;
  double editorScale_ = 0.0; ///< What setEditorScale() was given, 0 for nothing.
  detail::PlugFrame frame_;
  Steinberg_IPlugView* view_ = nullptr;
  bool hasEditor_ = false;
  int64_t projectTime_ = 0;
  transportdetail::BeatCount beats_;
  double sampleRate_ = 48000.0;

  std::vector<float> inStorage_, outStorage_;
  /** Every bus's channel pointers, bus after bus; the bus buffers index in. */
  std::vector<float*> inPtrs_, outPtrs_;
  std::vector<Steinberg_Vst_AudioBusBuffers> inBuses_, outBuses_;
  /** Each audio bus's agreed width, in the plugin's own bus order. */
  std::vector<uint32_t> inWidth_, outWidth_;
  /** Bounded, so a plugin declaring absurd numbers runs out of buses, not
   *  memory. */
  static constexpr Steinberg_int32 kMaxBuses = 32;
  static constexpr uint32_t kMaxBusChannels = 64;

  /** The arrangement a caller's channel count means: kMono for one -- a
   *  single CENTRE speaker; kSpeakerL, which this asked for, is one left
   *  speaker and a plugin taking mono refuses it -- then stereo, and the
   *  usual layouts up to 7.1.
   *
   *  The speakers N channels are here, which is rolesFromMask()'s order: VST3
   *  numbers the ones in question as defaultChannelMask() does, and a bus has
   *  them lowest first. By name, two were another layout: 6.1 was asked for
   *  as k61Music, which has no centre, and the caller's went to the
   *  subwoofer; 7.1 as k71Cine, whose last two are in front. */
  static Steinberg_Vst_SpeakerArrangement arrangementFor(uint32_t channels) {
    if (channels == 1) return Steinberg_Vst_SpeakerArr_kMono;
    if (channels < 3 || channels > 8) return Steinberg_Vst_SpeakerArr_kStereo;
    return (Steinberg_Vst_SpeakerArrangement) defaultChannelMask(channels);
  }

  static uint32_t channelsIn(Steinberg_Vst_SpeakerArrangement arrangement) {
    uint32_t n = 0;
    for (; arrangement; arrangement &= arrangement - 1) ++n;
    return n;
  }

  /**
   * Agree an arrangement for EVERY audio bus, then read back what was agreed.
   *
   * The request asks for the caller's width on the main buses -- the first
   * each way -- and leaves the others as the plugin has them. All of them go
   * in one call because the specification says so, and a plugin given one
   * bus of two may refuse the lot. Refused or not, each bus is then asked
   * what it is: a refusal leaves the plugin at an arrangement of its own
   * choosing, and the buffers process() hands over must be that wide. This
   * asked for one bus each way, ignored the answer, and passed the caller's
   * width regardless.
   */
  void negotiateBuses() {
    const auto busCount = [&](Steinberg_Vst_BusDirection dir) {
      Steinberg_int32 n =
          component_->lpVtbl->getBusCount(component_, Steinberg_Vst_MediaTypes_kAudio, dir);
      return n < 0 ? 0 : (n > kMaxBuses ? kMaxBuses : n);
    };
    const Steinberg_int32 nIn = busCount(Steinberg_Vst_BusDirections_kInput);
    const Steinberg_int32 nOut = busCount(Steinberg_Vst_BusDirections_kOutput);
    const auto current = [&](Steinberg_Vst_BusDirection dir, Steinberg_int32 index) {
      Steinberg_Vst_SpeakerArrangement arr = 0;
      if (processor_->lpVtbl->getBusArrangement(processor_, dir, index, &arr) ==
          Steinberg_kResultOk)
        return arr;
      // A plugin that will not say: its bus info's channel count, as the
      // nearest arrangement.
      Steinberg_Vst_BusInfo info{};
      if (component_->lpVtbl->getBusInfo(component_, Steinberg_Vst_MediaTypes_kAudio, dir, index,
                                         &info) == Steinberg_kResultOk &&
          info.channelCount > 0)
        return arrangementFor((uint32_t) info.channelCount);
      return (Steinberg_Vst_SpeakerArrangement) 0;
    };
    std::vector<Steinberg_Vst_SpeakerArrangement> ins((size_t) nIn), outs((size_t) nOut);
    for (Steinberg_int32 i = 0; i < nIn; ++i) ins[(size_t) i] = current(Steinberg_Vst_BusDirections_kInput, i);
    for (Steinberg_int32 i = 0; i < nOut; ++i) outs[(size_t) i] = current(Steinberg_Vst_BusDirections_kOutput, i);
    const Steinberg_Vst_SpeakerArrangement wanted = arrangementFor(channels_);
    const auto propose = [&](Steinberg_Vst_SpeakerArrangement main) {
      if (nIn > 0) ins[0] = main;
      if (nOut > 0) outs[0] = main;
      processor_->lpVtbl->setBusArrangements(processor_, nIn > 0 ? ins.data() : nullptr, nIn,
                                             nOut > 0 ? outs.data() : nullptr, nOut);
    };
    propose(wanted);
    // A plugin from when 7.1 was the cinema's knows no other: six channels
    // are the same ones, and the sides are better heard than left out.
    const auto asWide = [&](Steinberg_Vst_BusDirection dir, Steinberg_int32 n) {
      return n == 0 || channelsIn(current(dir, 0)) == channels_;
    };
    if (channels_ == 8 && !(asWide(Steinberg_Vst_BusDirections_kInput, nIn) &&
                            asWide(Steinberg_Vst_BusDirections_kOutput, nOut)))
      propose(Steinberg_Vst_SpeakerArr_k71Cine);
    inWidth_.assign((size_t) nIn, 0u);
    outWidth_.assign((size_t) nOut, 0u);
    for (Steinberg_int32 i = 0; i < nIn; ++i) {
      const uint32_t w = channelsIn(current(Steinberg_Vst_BusDirections_kInput, i));
      inWidth_[(size_t) i] = w > kMaxBusChannels ? kMaxBusChannels : w;
    }
    for (Steinberg_int32 i = 0; i < nOut; ++i) {
      const uint32_t w = channelsIn(current(Steinberg_Vst_BusDirections_kOutput, i));
      outWidth_[(size_t) i] = w > kMaxBusChannels ? kMaxBusChannels : w;
    }
  }

  /** Storage, pointers and bus buffers for buses of these widths. */
  void layoutBuses(const std::vector<uint32_t>& widths, std::vector<float>& storage,
                   std::vector<float*>& ptrs, std::vector<Steinberg_Vst_AudioBusBuffers>& buses) {
    size_t total = 0;
    for (uint32_t w : widths) total += w;
    storage.assign(total * maxBlock_, 0.0f);
    ptrs.assign(total, nullptr);
    for (size_t c = 0; c < total; ++c) ptrs[c] = storage.data() + c * maxBlock_;
    buses.assign(widths.size(), Steinberg_Vst_AudioBusBuffers{});
    size_t at = 0;
    for (size_t bus = 0; bus < widths.size(); ++bus) {
      buses[bus].numChannels = (Steinberg_int32) widths[bus];
      buses[bus].silenceFlags = 0;
      buses[bus].Steinberg_Vst_AudioBusBuffers_channelBuffers32 = ptrs.data() + at;
      at += widths[bus];
    }
  }
  std::vector<Steinberg_Vst_Event> events_;
  detail::MpscQueue<QueuedParam, kMaxQueuedParams> queued_;
  std::vector<detail::ParamQueue> queues_;
  /** This block's controller messages in the order they came, each with the
   *  queue it belongs in, and then the same points gathered queue by queue. */
  struct ControllerMove {
    size_t queue = 0;
    detail::ParamQueue::Point point;
  };
  std::vector<ControllerMove> controllerMoves_;
  std::vector<detail::ParamQueue::Point> controllerPoints_;
  /** This block's output parameter changes, and the way they travel to
   *  drainParameterEdits(): the controller belongs to the main thread. */
  std::vector<detail::OutParamQueue> outQueues_;
  detail::MpscQueue<QueuedParam, kMaxOutChanges> outChanges_;
  MidiBuffer produced_;
};

inline void Vst3Plugin::unload() {
  release();
  // Released in the reverse order they were made. terminate() is owed once
  // per object and release() once per reference, which for a component that
  // is its own controller are not the same count.
  // The view belongs to the controller and must not outlive it.
  closeEditor();
  // The handler is a member of THIS object and the plugin holds a raw pointer
  // to it. Taking it back before the object goes away is the difference
  // between a clean teardown and a plugin calling into freed memory.
  if (controller_) {
    controller_->lpVtbl->setComponentHandler(controller_, nullptr);
    handler_.edits = nullptr;
    handler_.params = nullptr;
    handler_.controller = nullptr;
    handler_.forward = nullptr;
    handler_.owner = nullptr;
  }
  // Disconnected each from the other before either is terminated, the
  // reverse of how they were joined, and the lines cut: a half that kept
  // its pointer reaches nothing.
  if (componentPoint_ && controllerPoint_) {
    componentPoint_->lpVtbl->disconnect(
        componentPoint_, reinterpret_cast<Steinberg_Vst_IConnectionPoint*>(toController_));
    controllerPoint_->lpVtbl->disconnect(
        controllerPoint_, reinterpret_cast<Steinberg_Vst_IConnectionPoint*>(toComponent_));
  }
  detail::cutVst3ConnectionProxy(toController_);
  detail::cutVst3ConnectionProxy(toComponent_);
  if (componentPoint_) componentPoint_->lpVtbl->release(componentPoint_);
  if (controllerPoint_) controllerPoint_->lpVtbl->release(controllerPoint_);
  componentPoint_ = controllerPoint_ = nullptr;
  // Every queryInterface that succeeded handed over a reference, and each is
  // owed back. The first version released the controller only when it was a
  // separate object and the MIDI mapping never, so a plugin whose component
  // is its own controller -- every SDK plugin, and most single-class ones --
  // was left two references up and never destroyed: its destructor never ran,
  // and ExitDll and the unload below took its code away from under it.
  if (midiMapping_) midiMapping_->lpVtbl->release(midiMapping_);
  midiMapping_ = nullptr;
  if (controller_) {
    // terminate() pairs with the initialize() this host called, which it only
    // did for a separate controller; the component's own runs further down.
    if (controllerIsSeparate_) controller_->lpVtbl->terminate(controller_);
    controller_->lpVtbl->release(controller_);
  }
  controller_ = nullptr;
  if (processor_) processor_->lpVtbl->release(processor_);
  processor_ = nullptr;
  if (component_) {
    // Owed for an initialize() that succeeded, and only then: one that
    // refused was told it was being shut down without ever having started.
    if (componentInitialized_) component_->lpVtbl->terminate(component_);
    component_->lpVtbl->release(component_);
  }
  component_ = nullptr;
  componentInitialized_ = false;
  // After both halves are terminated, which is where a plugin lets go of
  // the context it kept; one that keeps it longer keeps it alive.
  if (context_) detail::ctxRelease(context_);
  context_ = nullptr;
  if (factory_) factory_->lpVtbl->release(factory_);
  factory_ = nullptr;
  if (lib_) {
    if (moduleEntered_) detail::vst3ModuleRelease(lib_);
    detail::closeLib(lib_);
  }
  moduleEntered_ = false;
  lib_ = nullptr;
}

inline void Vst3Plugin::readCapabilities() {
  // Asked once and remembered, because asking means CREATING a view: a plugin
  // that is queried every time a menu is drawn would build and tear down its
  // editor for the privilege of being greyed out.
  if (controller_) {
    Steinberg_IPlugView* probe =
        controller_->lpVtbl->createView(controller_, Steinberg_Vst_ViewType_kEditor);
    if (probe) {
      hasEditor_ =
          probe->lpVtbl->isPlatformTypeSupported(probe, nativePlatformType()) ==
          Steinberg_kResultOk;
      probe->lpVtbl->release(probe);
    }
  }

  readBusKinds();
  if (!controller_) return;

  readParameters();
  readMidiMap();
}

inline void Vst3Plugin::readGroups() {
  groups_.clear();
  Steinberg_Vst_IUnitInfo* units = nullptr;
  if (controller_->lpVtbl->queryInterface(controller_, Steinberg_Vst_IUnitInfo_iid, (void**) &units) !=
          Steinberg_kResultOk ||
      !units)
    return;
  const Steinberg_int32 n =
      (Steinberg_int32) detail::heldCount(units->lpVtbl->getUnitCount(units), detail::kMaxParameters);
  for (Steinberg_int32 i = 0; i < n; ++i) {
    Steinberg_Vst_UnitInfo info{};
    if (units->lpVtbl->getUnitInfo(units, i, &info) != Steinberg_kResultOk) continue;
    groups_.push_back({info.id, info.parentUnitId, info.programListId, detail::utf8FromVst3(info.name)});
  }
  units->lpVtbl->release(units);
}

inline std::string Vst3Plugin::groupPath(Steinberg_Vst_UnitID unit) const {
  std::string path;
  // As deep as anyone nests them, and not round in a circle for a plugin that
  // has a unit inside itself.
  for (int depth = 0; depth < 16 && unit != Steinberg_Vst_kRootUnitId; ++depth) {
    const auto at = std::find_if(groups_.begin(), groups_.end(), [unit](const Group& g) { return g.id == unit; });
    if (at == groups_.end()) break;
    if (!at->name.empty()) path = path.empty() ? at->name : at->name + "/" + path;
    unit = at->parent;
  }
  return path;
}

inline void Vst3Plugin::readPrograms() {
  presetNames_.clear();
  Steinberg_Vst_IUnitInfo* units = nullptr;
  if (controller_->lpVtbl->queryInterface(controller_, Steinberg_Vst_IUnitInfo_iid, (void**) &units) !=
          Steinberg_kResultOk ||
      !units)
    return;
  // The list of the unit the program-change parameter is in, as Steinberg has
  // the two belong together. It was the first list, whatever it was of, and
  // the last such parameter: a plugin of several parts was shown the presets
  // of its first and had one loaded into its last.
  Steinberg_Vst_ProgramListID wanted = Steinberg_Vst_kNoProgramListId;
  if (hasProgramParam_)
    for (const Group& g : groups_)
      if (g.id == programUnit_) wanted = g.programs;
  const Steinberg_int32 lists = (Steinberg_int32) detail::heldCount(
      units->lpVtbl->getProgramListCount(units), detail::kMaxParameters);
  Steinberg_Vst_ProgramListInfo list{};
  bool found = false;
  for (Steinberg_int32 i = 0; i < lists && !found; ++i) {
    list = Steinberg_Vst_ProgramListInfo{};
    found = units->lpVtbl->getProgramListInfo(units, i, &list) == Steinberg_kResultOk && list.id == wanted;
  }
  // A plugin that does not say which: its first.
  if (!found && lists > 0) {
    list = Steinberg_Vst_ProgramListInfo{};
    found = units->lpVtbl->getProgramListInfo(units, 0, &list) == Steinberg_kResultOk;
  }
  if (found) {
    const Steinberg_int32 programs =
        (Steinberg_int32) detail::heldCount(list.programCount, detail::kMaxPresets);
    for (Steinberg_int32 i = 0; i < programs; ++i) {
      // One without a name keeps its place, or every one after it would load
      // the program before the one it names.
      Steinberg_Vst_String128 name{};
      const bool named = units->lpVtbl->getProgramName(units, list.id, i, name) == Steinberg_kResultOk;
      presetNames_.push_back(named ? detail::utf8FromVst3(name) : std::string());
    }
  }
  units->lpVtbl->release(units);
}

inline HostedParam Vst3Plugin::describe(const Steinberg_Vst_ParameterInfo& info) const {
  HostedParam p;
  p.id = (uint32_t) info.id;
  p.name = detail::utf8FromVst3(info.title);
  p.module = groupPath(info.unitId);
  // VST3 parameters are normalised 0..1 on the wire; the range a user sees
  // is whatever the plugin maps that onto, so ask it.
  p.minValue = controller_->lpVtbl->normalizedParamToPlain(controller_, info.id, 0.0);
  p.maxValue = controller_->lpVtbl->normalizedParamToPlain(controller_, info.id, 1.0);
  p.defaultValue = controller_->lpVtbl->normalizedParamToPlain(controller_, info.id,
                                                               info.defaultNormalizedValue);
  p.stepped = info.stepCount > 0;
  p.readOnly = (info.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsReadOnly) != 0;
  p.automatable = !p.readOnly && (info.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate) != 0;
  return p;
}

inline void Vst3Plugin::refreshParameterInfo() {
  handler_.infoStale.store(false, std::memory_order_release);
  if (!controller_) return;
  const Steinberg_int32 n = (Steinberg_int32) detail::heldCount(
      controller_->lpVtbl->getParameterCount(controller_), detail::kMaxParameters);
  readGroups();
  // The same ids in the same order, or it is another list.
  std::vector<std::string> units;
  std::vector<HostedParam> now;
  now.reserve(params_.size());
  bool same = true;
  for (Steinberg_int32 i = 0; i < n && same; ++i) {
    Steinberg_Vst_ParameterInfo info{};
    if (controller_->lpVtbl->getParameterInfo(controller_, i, &info) != Steinberg_kResultOk) continue;
    if (info.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden) continue;
    same = now.size() < params_.size() && params_[now.size()].id == (uint32_t) info.id;
    if (same) {
      now.push_back(describe(info));
      units.push_back(detail::utf8FromVst3(info.units));
    }
  }
  if (same && now.size() == params_.size()) {
    // Field by field, and not the id: process() may be reading that one, in
    // this very list, on the audio thread. The rest is the main thread's.
    for (size_t i = 0; i < now.size(); ++i) {
      HostedParam& p = params_[i];
      p.name.swap(now[i].name);
      p.module.swap(now[i].module);
      p.minValue = now[i].minValue;
      p.maxValue = now[i].maxValue;
      p.defaultValue = now[i].defaultValue;
      p.stepped = now[i].stepped;
      p.readOnly = now[i].readOnly;
      p.automatable = now[i].automatable;
    }
    paramUnits_.swap(units);
    readPrograms();
    infoChanged_ = true;
    return;
  }
  listStale_ = true;
  handler_.restartRequested.store(true, std::memory_order_release);
}

inline void Vst3Plugin::readParameters() {
  // Edits and reports still waiting name places in the list being replaced.
  // At load there are none.
  if (listStale_) {
    ParamEdit stale;
    while (edits_.pop(stale)) {
    }
    outAny_.store(false, std::memory_order_release);
    handler_.valuesStale.store(true, std::memory_order_release); // tell them all again
    infoChanged_ = true;
    listStale_ = false;
  }
  // What the caller set and no block has delivered goes to the same parameter
  // wherever that is now. It went with the old list.
  std::vector<std::pair<uint32_t, double>> waiting;
  pending_.take([&](size_t i, double value) { waiting.push_back({params_[i].id, value}); });
  params_.clear();
  paramUnits_.clear();
  bypassParam_ = -1;
  hasProgramParam_ = false;
  if (!controller_) return;
  readGroups();
  const Steinberg_int32 n = (Steinberg_int32) detail::heldCount(
      controller_->lpVtbl->getParameterCount(controller_), detail::kMaxParameters);
  params_.reserve((size_t) (n < 4096 ? n : 4096)); // past that, grown as the plugin proves it
  for (Steinberg_int32 i = 0; i < n; ++i) {
    Steinberg_Vst_ParameterInfo info{};
    if (controller_->lpVtbl->getParameterInfo(controller_, i, &info) != Steinberg_kResultOk)
      continue;
    // Hidden parameters are skipped, and this matters more than it sounds: an
    // instrument publishes 2080 of them for MIDI controller routing, and a
    // host that put those in a user's parameter list would be unusable.
    if (!hasProgramParam_ && (info.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsProgramChange)) {
      hasProgramParam_ = true;
      programParam_ = info.id;
      programSteps_ = info.stepCount;
      programUnit_ = info.unitId;
    }
    if (info.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsHidden) continue;
    if (info.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kIsBypass)
      bypassParam_ = (int) params_.size();
    params_.push_back(describe(info));
    paramUnits_.push_back(detail::utf8FromVst3(info.units));
  }
  // The reserve above counted the hidden parameters too, and an instrument's
  // 2080 MIDI controller parameters left 217 KB of room behind the handful
  // it lists -- held for as long as the plugin is, by every instance. Down
  // to what was listed: one move of the list, at load.
  params_.shrink_to_fit();
  paramIndex_.build(params_);
  // Made here at load, because they are met on the audio and UI threads, where
  // nothing may allocate.
  pending_.reset(params_.size());
  for (const auto& w : waiting) {
    const int at = paramIndex_.find(w.first);
    if (at >= 0) pending_.post((size_t) at, w.second);
  }
  readPrograms();
  outBoxes_.reset(new Mailbox[params_.size() > 0 ? params_.size() : 1]);
  outBoxCount_ = params_.size();
  outSlotOf_.assign(params_.size(), -1);
}

inline void Vst3Plugin::takeHostChanges() {
  const auto deliver = [&](Steinberg_Vst_ParamID id, double value) {
    detail::ParamQueue pq;
    pq.lpVtbl = detail::paramQueueVtbl();
    pq.id = id;
    pq.value = value;
    queues_.push_back(pq);
  };
  queuedAny_.store(false, std::memory_order_relaxed); // and then the queue: a later one says so again
  QueuedParam q;
  const uint32_t loads = blockLoads_ = loads_.load(std::memory_order_acquire);
  ++blockTurn_;
  while (queues_.size() < kMaxQueuedParams && queued_.pop(q))
    if (q.load == loads) deliver(q.id, q.value);
  if (heldStale_.exchange(false, std::memory_order_acquire))
    std::fill(held_.begin(), held_.end(), std::numeric_limits<double>::quiet_NaN());
  pending_.take([&](size_t i, double value) {
    deliver((Steinberg_Vst_ParamID) params_[i].id, value);
    if (i < held_.size()) held_[i] = value;
    // Newer than what an earlier block left for the controller, which has it.
    if (i < heardCount_) {
      heard_[i].dirty.store(false, std::memory_order_relaxed);
      given_[i].value.store(value, std::memory_order_relaxed);
      given_[i].load.store(loads, std::memory_order_relaxed);
      given_[i].turn.store(blockTurn_, std::memory_order_release);
    }
    if (i < outBoxCount_) outBoxes_[i].dirty.store(false, std::memory_order_relaxed);
  });
}

/**
 * [main-thread] The controller is told what the blocks left for it: what
 * automate() moved, which the caller knows of, and what the plugin made of it
 * or by itself, which goes to `out` as well.
 *
 * In the order it was played. A program sets every parameter, so one told
 * after a knob moved since put the knob back where the preset has it, and in
 * a plugin of one component that is what it then played with. What was set in
 * the program's block or later is told again after it, for the same reason.
 */
inline void Vst3Plugin::tellController(std::vector<ParamEdit>& out) {
  if (!controller_) return;
  const bool heard = heardAny_.exchange(false, std::memory_order_acq_rel);
  const bool made = outAny_.exchange(false, std::memory_order_acq_rel);
  if (!heard && !made) return;
  told_.clear();
  const auto isProgram = [this](size_t i) {
    return hasProgramParam_ && (Steinberg_Vst_ParamID) params_[i].id == programParam_;
  };
  uint64_t program = 0; // its block; there is no block 0
  bool heardLeft = false, madeLeft = false;
  double value = 0.0;
  for (size_t i = 0; heard && i < heardCount_; ++i)
    if (takeFrom(heard_[i], i, value, heardLeft)) {
      const uint64_t turn = heard_[i].turn.load(std::memory_order_relaxed);
      if (isProgram(i)) program = turn;
      told_.push_back({turn * 4 + (isProgram(i) ? 0u : 2u), i, value, false});
    }
  for (size_t i = 0; made && i < outBoxCount_; ++i)
    if (takeFrom(outBoxes_[i], i, value, madeLeft)) {
      const uint64_t turn = outBoxes_[i].turn.load(std::memory_order_relaxed);
      if (isProgram(i)) program = (std::max)(program, turn);
      told_.push_back({turn * 4 + (isProgram(i) ? 0u : 3u), i, value, true});
    }
  if (heardLeft) heardAny_.store(true, std::memory_order_release);
  if (madeLeft) outAny_.store(true, std::memory_order_release);
  const uint32_t loads = loads_.load(std::memory_order_acquire);
  for (size_t i = 0; program > 0 && i < heardCount_; ++i) {
    const uint64_t turn = given_[i].turn.load(std::memory_order_acquire);
    if (turn >= program && !isProgram(i) && given_[i].load.load(std::memory_order_relaxed) == loads)
      told_.push_back({turn * 4 + 1u, i, given_[i].value.load(std::memory_order_relaxed), false});
  }
  std::stable_sort(told_.begin(), told_.end(), [](const Told& a, const Told& b) { return a.order < b.order; });
  for (const Told& t : told_) {
    const auto id = (Steinberg_Vst_ParamID) params_[t.index].id;
    controller_->lpVtbl->setParamNormalized(controller_, id, t.value);
    if (t.made && !params_[t.index].readOnly)
      out.push_back({ParamEdit::Kind::kValue, (int) t.index,
                     controller_->lpVtbl->normalizedParamToPlain(controller_, id, t.value)});
  }
  // And what the processor has yet to hear, which is newer than all of it.
  for (size_t i = 0; program > 0 && i < params_.size(); ++i)
    if (!isProgram(i) && pending_.peek(i, value))
      controller_->lpVtbl->setParamNormalized(controller_, (Steinberg_Vst_ParamID) params_[i].id, value);
}

/** [audio-thread] automate()'s moves as VST3 has them: a queue for each
 *  parameter, whose points a plugin may join with straight lines. A step is
 *  therefore two of them, the old value on the sample before and the new one;
 *  where the old is not known the plugin goes there from its own. */
inline void Vst3Plugin::addMoves(uint32_t frames) {
  movePoints_.clear();
  if (moves_.empty()) return;
  // By parameter. No two are the same parameter on the same sample.
  std::sort(moves_.begin(), moves_.end(), [](const Move& a, const Move& b) {
    return a.index != b.index ? a.index < b.index : a.frame < b.frame;
  });
  const size_t delivered = queues_.size();
  for (size_t i = 0; i < moves_.size();) {
    const int index = moves_[i].index;
    const auto id = (Steinberg_Vst_ParamID) spans_[(size_t) index].id;
    // One set as well, for the start of the block, has its queue already.
    size_t slot = 0;
    while (slot < delivered && queues_[slot].id != id) ++slot;
    const size_t first = movePoints_.size();
    if (slot < delivered) {
      movePoints_.push_back({0, queues_[slot].value});
    } else {
      slot = queues_.size();
      detail::ParamQueue pq;
      pq.lpVtbl = detail::paramQueueVtbl();
      pq.id = id;
      queues_.push_back(pq);
    }
    double held = held_[(size_t) index];
    for (; i < moves_.size() && moves_[i].index == index; ++i) {
      const auto at = (Steinberg_int32) (std::min)(moves_[i].frame, frames - 1);
      const double value = moves_[i].value;
      const bool any = movePoints_.size() > first;
      if (at > 0 && held == held && held != value && (!any || movePoints_.back().offset < at - 1))
        movePoints_.push_back({at - 1, held});
      if (any && movePoints_.back().offset == at) movePoints_.back().value = value;
      else movePoints_.push_back({at, value});
      held = value;
    }
    queues_[slot].points = movePoints_.data() + first;
    queues_[slot].count = (Steinberg_int32) (movePoints_.size() - first);
    held_[(size_t) index] = held;
    heard_[(size_t) index].put(held, blockLoads_, blockTurn_);
    // Where a preset leaves the others is the plugin's to know.
    if (hasProgramParam_ && id == programParam_)
      for (size_t k = 0; k < held_.size(); ++k)
        if (k != (size_t) index) held_[k] = std::numeric_limits<double>::quiet_NaN();
  }
  heardAny_.store(true, std::memory_order_release);
}

inline void Vst3Plugin::callProcessor(Steinberg_Vst_ProcessData& data) {
  detail::ParameterChanges changes{};
  changes.lpVtbl = detail::paramChangesVtbl();
  changes.queues = &queues_;
  data.inputParameterChanges = (Steinberg_Vst_IParameterChanges*) &changes;
  // Room for what the plugin changed itself. Left null, a processor had no
  // way to say so: a meter published as a read-only parameter never moved,
  // and a value its DSP set stayed old in its editor.
  outQueues_.clear();
  detail::OutParameterChanges outChanges{};
  outChanges.lpVtbl = detail::outParamChangesVtbl();
  outChanges.queues = &outQueues_;
  outChanges.index = &paramIndex_;
  outChanges.slotOf = outSlotOf_.empty() ? nullptr : outSlotOf_.data();
  outChanges.listedCount = outSlotOf_.size();
  data.outputParameterChanges = (Steinberg_Vst_IParameterChanges*) &outChanges;

  processThread_.store(std::this_thread::get_id(), std::memory_order_release);
  processor_->lpVtbl->process(processor_, &data);
  processThread_.store(std::thread::id(), std::memory_order_release);

  bool reported = false;
  for (const detail::OutParamQueue& queue : outQueues_) {
    if (queue.listed >= 0) outSlotOf_[(size_t) queue.listed] = -1; // ready for the next block
    if (queue.points <= 0) continue;
    if (queue.listed >= 0 && (size_t) queue.listed < outBoxCount_) {
      outBoxes_[(size_t) queue.listed].put(queue.value, blockLoads_, blockTurn_);
      if ((size_t) queue.listed < held_.size()) held_[(size_t) queue.listed] = queue.value;
      reported = true;
    } else {
      outChanges_.push({queue.id, queue.value, blockLoads_}); // false when full: bounded, never grown
    }
  }
  if (reported) outAny_.store(true, std::memory_order_release);
  pending_.heard(); // last: what this block left for the controller is newer
}

inline void Vst3Plugin::flushWhileIdle() {
  if (!processor_ || !processing_) return;
  if (!flushOwed_.load(std::memory_order_acquire)) return;
  if (!pending_.any() && !queuedAny_.load(std::memory_order_acquire)) return;
  if (steadyNs() - lastProcessNs_.load(std::memory_order_relaxed) <= kIdleNs) return;
  bool expected = false;
  if (!gate_.compare_exchange_strong(expected, true, std::memory_order_acquire)) return;
  flushOwed_.store(false, std::memory_order_relaxed); // and then what waits: a later one says so again
  queues_.clear();
  takeHostChanges();
  // Where the song stands, for a plugin that reads it without asking whether
  // there is one: stopped.
  Steinberg_Vst_ProcessContext context{};
  context.state = Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid |
                  Steinberg_Vst_ProcessContext_StatesAndFlags_kTimeSigValid;
  context.sampleRate = sampleRate_;
  context.projectTimeSamples = projectTime_;
  context.tempo = 120.0;
  context.timeSigNumerator = 4;
  context.timeSigDenominator = 4;
  detail::EventList outEvents{}; // which refuses: there is no block for a note to be in
  outEvents.lpVtbl = detail::eventListVtbl();
  Steinberg_Vst_ProcessData data{};
  data.processMode = processMode_;
  data.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  data.outputEvents = (Steinberg_Vst_IEventList*) &outEvents;
  data.processContext = &context;
  flushing_.store(true, std::memory_order_relaxed);
  callProcessor(data);
  flushing_.store(false, std::memory_order_relaxed);
  gate_.store(false, std::memory_order_release);
}

/** [main-thread] Return once the processor has all that was set before this:
 *  from the next block, or from a process() of no samples here when there is
 *  none. A processor hears nothing unless it is active, so one that is not is
 *  made so for that. Given up after three tenths of a second, for a caller that
 *  never stops setting things or has its blocks refused. */
inline void Vst3Plugin::settle() {
  const auto owed = [this] { return pending_.any() || queuedAny_.load(std::memory_order_acquire); };
  if (!processing_) {
    if (owed() && prepare(sampleRate_, maxBlock_ > 0 ? maxBlock_ : 512, channels_)) {
      flushWhileIdle();
      release();
    }
    return;
  }
  const int64_t until = steadyNs() + 3 * kIdleNs;
  flushWhileIdle();
  while (owed() && steadyNs() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    flushWhileIdle();
  }
  // Taken at the start of a block, and known to the plugin by its end.
  while (gate_.load(std::memory_order_acquire) && steadyNs() < until) std::this_thread::yield();
}

inline void Vst3Plugin::process(AudioBlock<float>& io, const MidiBuffer* midi) {
  const MovesOver over{moves_};
  produced_.clear(); // this block's emissions only, whether or not it is processed
  const TransportInfo* song = takeTransport((uint32_t) io.getNumSamples(), sampleRate_);
  beginSideBuses((uint32_t) io.getNumSamples());
  if (!processor_ || !processing_) return;
  const uint32_t frames = (uint32_t) io.getNumSamples();
  if (frames == 0 || frames > maxBlock_) return;
  // Held against this only by flushWhileIdle(), after a tenth of a second
  // with no block: the most it waits is the first one after a stop, for as
  // long as a process() of no samples takes.
  bool expected = false;
  while (!gate_.compare_exchange_weak(expected, true, std::memory_order_acquire,
                                      std::memory_order_relaxed)) {
    expected = false;
    std::this_thread::yield();
  }

  // The caller's channels meet the MAIN input bus, the first; every other
  // input has what feedBus() gave it, or silence, and says which. A mono
  // caller is heard on every channel of a wider bus.
  const uint32_t chans = (uint32_t) io.getNumChannels();
  for (size_t bus = 1; bus < inBuses_.size(); ++bus)
    inBuses_[bus].silenceFlags = side_[0][bus].connected ? 0 : ~(Steinberg_uint64) 0;
  if (!inBuses_.empty()) {
    const Steinberg_Vst_AudioBusBuffers& b = inBuses_[0];
    for (Steinberg_int32 c = 0; c < b.numChannels; ++c) {
      const uint32_t from = chans == 1 ? 0u : (uint32_t) c;
      const float* src = from < chans ? io.getChannelPointer(from) : nullptr;
      float* dst = b.Steinberg_Vst_AudioBusBuffers_channelBuffers32[c];
      if (src) std::memcpy(dst, src, frames * sizeof(float));
      else std::memset(dst, 0, frames * sizeof(float));
    }
  }
  for (float* out : outPtrs_) std::memset(out, 0, frames * sizeof(float));

  events_.clear();
  if (midi && acceptsMidi_) {
    // Inside the block, as the CLAP side already keeps them: a MidiBuffer
    // does not know how long its block is, and one filled by a caller can
    // hold a position at or past the end, which went to the plugin as a
    // sampleOffset past numSamples. The buffer is sorted, and clamping keeps
    // it so.
    const int last = (int) frames - 1;
    int at = 0; // and never back: a list of events is in time order
    const auto stamped = [&](int position) {
      at = (std::max)(at, (std::min)(position, last));
      Steinberg_Vst_Event e{};
      e.busIndex = 0;
      e.sampleOffset = at;
      e.flags = Steinberg_Vst_Event_EventFlags_kIsLive;
      return e;
    };
    const auto shortMessage = [&](const MidiBuffer::Entry& entry) {
      const MidiMessage& m = entry.getMessage();
      Steinberg_Vst_Event e = stamped(entry.samplePosition);
      if (m.isNoteOn()) {
        e.type = Steinberg_Vst_Event_EventTypes_kNoteOnEvent;
        e.Steinberg_Vst_Event_noteOn.channel = (Steinberg_int16) (m.getChannel() - 1);
        e.Steinberg_Vst_Event_noteOn.pitch = (Steinberg_int16) m.getNoteNumber();
        e.Steinberg_Vst_Event_noteOn.velocity = m.getFloatVelocity();
        e.Steinberg_Vst_Event_noteOn.noteId = -1;
      } else if (m.isNoteOff()) {
        e.type = Steinberg_Vst_Event_EventTypes_kNoteOffEvent;
        e.Steinberg_Vst_Event_noteOff.channel = (Steinberg_int16) (m.getChannel() - 1);
        e.Steinberg_Vst_Event_noteOff.pitch = (Steinberg_int16) m.getNoteNumber();
        e.Steinberg_Vst_Event_noteOff.velocity = m.getFloatVelocity();
        e.Steinberg_Vst_Event_noteOff.noteId = -1;
      } else if (m.isPolyPressure()) {
        // One key's pressure has an event of its own, and no controller
        // number for the mapping below: it was taken for one of those, and
        // was lost.
        e.type = Steinberg_Vst_Event_EventTypes_kPolyPressureEvent;
        e.Steinberg_Vst_Event_polyPressure.channel = (Steinberg_int16) (m.getChannel() - 1);
        e.Steinberg_Vst_Event_polyPressure.pitch = (Steinberg_int16) m.getNoteNumber();
        e.Steinberg_Vst_Event_polyPressure.pressure = (float) m.getRawData2() / 127.0f;
        e.Steinberg_Vst_Event_polyPressure.noteId = -1;
      } else {
        // Everything else -- CC, pitch bend, channel pressure -- is NOT an
        // event in this format. It travels as a parameter change on an id the
        // plugin publishes through IMidiMapping, so it is turned into one below.
        return;
      }
      if (events_.size() < events_.capacity()) events_.push_back(e);
    };
    // A data event, its bytes in the caller's buffer for the call. None of it
    // was sent: a patch dump or a tuning reached a hosted Audio Unit and no
    // other format.
    const auto sysex = [&](const MidiBuffer::SysexEntry& entry) {
      Steinberg_Vst_Event e = stamped(entry.samplePosition);
      e.type = Steinberg_Vst_Event_EventTypes_kDataEvent;
      e.Steinberg_Vst_Event_data.type = Steinberg_Vst_DataEvent_DataTypes_kMidiSysEx;
      e.Steinberg_Vst_Event_data.size = entry.length;
      e.Steinberg_Vst_Event_data.bytes = midi->sysexData(entry);
      if (events_.size() < events_.capacity()) events_.push_back(e);
    };
    forEachInOrder(*midi, shortMessage, sysex);
  }

  queues_.clear();
  takeHostChanges();
  addMoves(frames);
  // The controller messages that have no event form: one queue for each
  // controller, however often it moves, and each move where it was played.
  // They all went at the start of the block, a queue apiece: a pedal lifted
  // late in a block let go of a note struck before it was lifted, and the same
  // song was another performance at another block size.
  //
  // Which of two controllers moved first is only in their offsets. One that
  // speaks twice on one sample, with another in between (two registered
  // parameters, one after the other), therefore has the second a sample later,
  // and nothing after it any earlier.
  if (midi && midiMap_) {
    const size_t firstController = queues_.size();
    const int lastFrame = (int) frames - 1;
    Steinberg_int32 earliest = 0;
    controllerMoves_.clear();
    for (const auto& entry : *midi) {
      const MidiMessage& m = entry.getMessage();
      int controller = -1;
      double normalised = 0.0;
      if (m.isController()) {
        controller = m.getControllerNumber();
        normalised = m.getControllerValue() / 127.0;
      } else if (m.isPitchWheel()) {
        controller = Steinberg_Vst_ControllerNumbers_kPitchBend;
        normalised = m.getPitchWheelValue() / 16383.0;
      } else if (m.isChannelPressure()) {
        controller = Steinberg_Vst_ControllerNumbers_kAfterTouch;
        normalised = m.getChannelPressureValue() / 127.0;
      } else if (m.isProgramChange()) {
        controller = Steinberg_Vst_ControllerNumbers_kCtrlProgramChange;
        normalised = m.getProgramChangeNumber() / 127.0;
      }
      if (controller < 0 || controllerMoves_.size() >= controllerMoves_.capacity()) continue;
      const uint32_t mapped = midiMap_[(size_t) ((m.getChannel() - 1) * kMappedControllers + controller)].load(
          std::memory_order_relaxed);
      if (mapped == kUnmapped) continue;
      const auto id = (Steinberg_Vst_ParamID) mapped;
      size_t slot = firstController;
      while (slot < queues_.size() && queues_[slot].id != id) ++slot;
      if (slot == queues_.size()) {
        if (queues_.size() >= queues_.capacity()) continue;
        detail::ParamQueue pq;
        pq.lpVtbl = detail::paramQueueVtbl();
        pq.id = id;
        queues_.push_back(pq);
      }
      const int at = entry.samplePosition;
      earliest = (std::max)(earliest, (Steinberg_int32) (at < 0 ? 0 : (at > lastFrame ? lastFrame : at)));
      if (queues_[slot].count > 0) {
        size_t previous = controllerMoves_.size();
        while (controllerMoves_[previous - 1].queue != slot) --previous;
        earliest = (std::max)(earliest, controllerMoves_[previous - 1].point.offset + 1);
      }
      earliest = (std::min)(earliest, (Steinberg_int32) lastFrame);
      ++queues_[slot].count;
      ControllerMove move;
      move.queue = slot;
      move.point.offset = earliest;
      move.point.value = normalised;
      controllerMoves_.push_back(move);
    }
    // Every queue's points side by side: count them out, then deal them in.
    detail::ParamQueue::Point* room = controllerPoints_.data();
    for (size_t slot = firstController; slot < queues_.size(); ++slot) {
      queues_[slot].points = room;
      room += queues_[slot].count;
      queues_[slot].count = 0;
    }
    for (const ControllerMove& move : controllerMoves_) {
      detail::ParamQueue& queue = queues_[move.queue];
      const size_t at = (size_t) (queue.points - controllerPoints_.data()) + (size_t) queue.count++;
      controllerPoints_[at] = move.point;
    }
    // A listed parameter moved so is moved for the plugin's window and for the
    // caller too. Only the processor was told: a filter followed the wheel, and
    // the knob, parameterValue() and a recording of it stayed where they were.
    // The hidden ones are the plugin's own way in for MIDI, and no knob.
    for (size_t slot = firstController; slot < queues_.size(); ++slot) {
      const int index = paramIndex_.find((uint32_t) queues_[slot].id);
      if (index < 0 || (size_t) index >= outBoxCount_) continue;
      const double value = queues_[slot].points[queues_[slot].count - 1].value;
      if (hasProgramParam_ && queues_[slot].id == programParam_)
        std::fill(held_.begin(), held_.end(), std::numeric_limits<double>::quiet_NaN());
      if ((size_t) index < held_.size()) held_[(size_t) index] = value;
      outBoxes_[(size_t) index].put(value, blockLoads_, blockTurn_);
      outAny_.store(true, std::memory_order_release);
    }
  }

  detail::EventList inEvents{};
  inEvents.lpVtbl = detail::eventListVtbl();
  inEvents.events = &events_;
  detail::EventList outEvents{};
  outEvents.lpVtbl = detail::eventListVtbl();
  outEvents.produced = &produced_;


  Steinberg_Vst_ProcessContext context{};
  context.state = Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying |
                  Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid |
                  Steinberg_Vst_ProcessContext_StatesAndFlags_kTimeSigValid |
                  Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid;
  // The session's rate, and a musical position that MOVES. The context said
  // 48 kHz whatever the plugin was prepared at, and flagged a project time in
  // beats as valid while leaving it at zero -- so a tempo-synced LFO or an
  // arpeggiator hosted here saw a song frozen on its first beat. Still the
  // fixed 120 BPM in 4/4 this host has always reported, until setTransport()
  // says where the song is.
  context.sampleRate = sampleRate_;
  context.projectTimeSamples = projectTime_;
  context.tempo = 120.0;
  context.timeSigNumerator = 4;
  context.timeSigDenominator = 4;
  context.projectTimeMusic = (double) projectTime_ / sampleRate_ * (context.tempo / 60.0);
  context.barPositionMusic = std::floor(context.projectTimeMusic / 4.0) * 4.0;
  context.state |= Steinberg_Vst_ProcessContext_StatesAndFlags_kBarPositionValid;
  if (song) {
    // The numbers are filled in even where the flags say that nobody gave
    // them: there are plugins that do not look at the flags.
    context.state = Steinberg_Vst_ProcessContext_StatesAndFlags_kContTimeValid |
                    Steinberg_Vst_ProcessContext_StatesAndFlags_kTimeSigValid;
    const auto flag = [&context](bool on, Steinberg_uint32 bit) {
      if (on) context.state |= bit;
    };
    flag(song->isPlaying, Steinberg_Vst_ProcessContext_StatesAndFlags_kPlaying);
    flag(song->isRecording, Steinberg_Vst_ProcessContext_StatesAndFlags_kRecording);
    flag(song->isLooping, Steinberg_Vst_ProcessContext_StatesAndFlags_kCycleActive);
    flag(song->hasLoop, Steinberg_Vst_ProcessContext_StatesAndFlags_kCycleValid);
    flag(song->hasTempo, Steinberg_Vst_ProcessContext_StatesAndFlags_kTempoValid);
    flag(song->hasBeats, Steinberg_Vst_ProcessContext_StatesAndFlags_kProjectTimeMusicValid);
    flag(song->hasBeats, Steinberg_Vst_ProcessContext_StatesAndFlags_kBarPositionValid);
    context.continousTimeSamples = projectTime_;
    // VST3 has no flag for this one. Without a position in seconds it is the
    // running count it always was.
    const double samples = std::floor(song->positionSeconds * sampleRate_ + 0.5);
    if (song->hasSeconds && samples > -9.0e18 && samples < 9.0e18)
      context.projectTimeSamples = (Steinberg_Vst_TSamples) samples;
    TransportInfo here = *song;
    beats_.fill(here);
    beats_.ran(here, (double) frames / sampleRate_);
    context.projectTimeMusic = here.positionBeats;
    context.barPositionMusic = here.barStartBeats;
    context.cycleStartMusic = song->hasLoop ? song->loopStartBeats : 0.0;
    context.cycleEndMusic = song->hasLoop ? song->loopEndBeats : 0.0;
    context.tempo = song->tempo;
    context.timeSigNumerator = song->timeSigNumerator;
    context.timeSigDenominator = song->timeSigDenominator;
  }

  Steinberg_Vst_ProcessData data{};
  data.processMode = processMode_;
  data.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
  data.numSamples = (Steinberg_int32) frames;
  data.numInputs = (Steinberg_int32) inBuses_.size();
  data.numOutputs = (Steinberg_int32) outBuses_.size();
  data.inputs = inBuses_.empty() ? nullptr : inBuses_.data();
  data.outputs = outBuses_.empty() ? nullptr : outBuses_.data();
  data.inputEvents = events_.empty() ? nullptr : (Steinberg_Vst_IEventList*) &inEvents;
  data.outputEvents = (Steinberg_Vst_IEventList*) &outEvents;
  data.processContext = &context;

  callProcessor(data);
  endSideBuses(frames);
  projectTime_ += frames;

  // Back from the MAIN output bus only; aux outputs are the plugin's own. A
  // caller wider than the bus gets its last channel repeated, so a mono
  // output fills every channel, and no output bus at all leaves silence.
  const Steinberg_Vst_AudioBusBuffers* mainOut =
      !outBuses_.empty() && outBuses_[0].numChannels > 0 ? &outBuses_[0] : nullptr;
  for (uint32_t c = 0; c < chans; ++c) {
    float* dst = io.getChannelPointer(c);
    if (mainOut) {
      const Steinberg_int32 from =
          (Steinberg_int32) c < mainOut->numChannels ? (Steinberg_int32) c : mainOut->numChannels - 1;
      std::memcpy(dst, mainOut->Steinberg_Vst_AudioBusBuffers_channelBuffers32[from],
                  frames * sizeof(float));
    } else {
      std::memset(dst, 0, frames * sizeof(float));
    }
  }
  lastProcessNs_.store(steadyNs(), std::memory_order_relaxed);
  gate_.store(false, std::memory_order_release);
}

inline bool Vst3Plugin::saveState(std::vector<uint8_t>& out) const {
  if (!component_) return false;
  // What was set since the last block belongs in it. The plugin's state is
  // what moves here, not anything a caller of this object can see.
  const_cast<Vst3Plugin*>(this)->settle();
  out.clear();
  std::vector<uint8_t> component;
  detail::MemoryStream stream(&component);
  if (component_->lpVtbl->getState(component_, (Steinberg_IBStream*) &stream) != Steinberg_kResultOk)
    return false;
  // And the controller's own: an editor's open tab, a zoom, anything a
  // plugin keeps in its controller alone. Saved without it, a session
  // reopened with the sound restored and the editor at its defaults.
  std::vector<uint8_t> controller;
  if (controller_) {
    detail::MemoryStream controllerStream(&controller);
    if (controller_->lpVtbl->getState(controller_, (Steinberg_IBStream*) &controllerStream) !=
        Steinberg_kResultOk)
      controller.clear();
  }
  detail::joinVst3State(std::move(component), controller, out);
  return true;
}

inline bool Vst3Plugin::restore(const uint8_t* data, size_t size, Steinberg_Vst_IStreamAttributes* origin) {
  // What was set before it, first: a block that runs beside a slow setState()
  // handed over what was still waiting, on top of the state. With no blocks
  // there is nobody to take it, and it goes below.
  if (processing_) settle();
  heldStale_.store(true, std::memory_order_release); // the values are the state's from here
  if (!component_ || (!data && size > 0)) return false;
  std::vector<uint8_t> component, controller;
  const bool framed = detail::splitVst3State(data, size, component, controller);
  // What the plugin said of its values until now is not news after it.
  ParamEdit said;
  while (edits_.pop(said)) early_.push_back(said);
  detail::MemoryStream stream(&component);
  stream.setAttributes(origin);
  if (component_->lpVtbl->setState(component_, (Steinberg_IBStream*) &stream) !=
      Steinberg_kResultOk)
    return false;
  // Set before this and not taken, it would land on top of it.
  loads_.fetch_add(1, std::memory_order_acq_rel);
  pending_.clear();
  // Again: a block beside the load has answered the first, and kept the values
  // of before it.
  heldStale_.store(true, std::memory_order_release);
  detail::dropValues(early_);
  // The controller has its own copy of the values and will keep showing the
  // old ones unless it is told. A host that skips this gets a plugin that
  // SOUNDS restored and LOOKS unchanged.
  if (controller_ && controllerIsSeparate_) {
    stream.rewind();
    controller_->lpVtbl->setComponentState(controller_, (Steinberg_IBStream*) &stream);
  }
  // Then its own state, after the component's, as the specification orders
  // them.
  if (controller_ && framed && !controller.empty()) {
    detail::MemoryStream controllerStream(&controller);
    controllerStream.setAttributes(origin);
    controller_->lpVtbl->setState(controller_, (Steinberg_IBStream*) &controllerStream);
  }
  readMidiMap(); // the knobs its user learned are in there
  return true;
}

#endif // SONORE_HOST_VST3

#if defined(SONORE_HOST_LV2)

// ── The LV2 side ─────────────────────────────────────────────────────────────
//
// The format that describes itself in RDF. A CLAP module tells you what is
// inside it through a factory call and a VST3 through a class list; an LV2
// bundle tells you through a Turtle document beside the binary, and a host
// that cannot read that cannot learn a plugin's name, let alone its ports.
//
// So the shape here is different again: parse manifest.ttl, follow
// rdfs:seeAlso to the file with the port descriptions, then dlopen the binary
// and match by URI. The plugin's own code is barely involved until the last
// step.

// -- The LV2 UI ABI, from the host's side ------------------------------------
//
// Spelled again rather than included. The plugin-side copy in lv2_ui.h drags
// in a webview backend and a compiled-in plugin descriptor, neither of which
// belongs anywhere near a host, and the extension's own header is not part of
// the core LV2 package this SDK carries. These five types are the entire
// surface a host touches.

#define SONORE_HOST_LV2_UI_URI "http://lv2plug.in/ns/extensions/ui"
#define SONORE_HOST_LV2_UI__parent SONORE_HOST_LV2_UI_URI "#parent"
#define SONORE_HOST_LV2_UI__idleInterface SONORE_HOST_LV2_UI_URI "#idleInterface"
#define SONORE_HOST_LV2_UI__resize SONORE_HOST_LV2_UI_URI "#resize"
#define SONORE_HOST_LV2_UI__scaleFactor SONORE_HOST_LV2_UI_URI "#scaleFactor"
#define SONORE_HOST_LV2_UI__portMap SONORE_HOST_LV2_UI_URI "#portMap"
#define SONORE_HOST_LV2_UI__touch SONORE_HOST_LV2_UI_URI "#touch"
// Not LV2's but this SDK's, as lv2_ui.h spells it: an interface resized by its
// host says the size it took, where that is not the one it was given.
#define SONORE_HOST_LV2_UI__sizeTaken "urn:sonorie:ui:sizeTaken"

namespace detail {

/** LV2_Feature: a URI and whatever the extension it names hands over. */
struct HostLv2Feature {
  const char* URI;
  void* data;
};

// -- options:options and buf-size, from the host's side ----------------------
//
// Spelled here for the same reason: neither header is in the core package
// this SDK carries. A plugin built with the DPF framework -- a large share of
// the LV2 plugins there are -- will not instantiate without options:options,
// and reads its block size and rate from it.

#define SONORE_HOST_LV2_TIME "http://lv2plug.in/ns/ext/time#"
#define SONORE_HOST_LV2_OPTIONS__options "http://lv2plug.in/ns/ext/options#options"
#define SONORE_HOST_LV2_BUF_SIZE_URI "http://lv2plug.in/ns/ext/buf-size"
#define SONORE_HOST_LV2_BUF_SIZE__boundedBlockLength SONORE_HOST_LV2_BUF_SIZE_URI "#boundedBlockLength"
#define SONORE_HOST_LV2_BUF_SIZE__maxBlockLength SONORE_HOST_LV2_BUF_SIZE_URI "#maxBlockLength"
#define SONORE_HOST_LV2_BUF_SIZE__minBlockLength SONORE_HOST_LV2_BUF_SIZE_URI "#minBlockLength"
#define SONORE_HOST_LV2_BUF_SIZE__sequenceSize SONORE_HOST_LV2_BUF_SIZE_URI "#sequenceSize"
#define SONORE_HOST_LV2_PARAMETERS__sampleRate "http://lv2plug.in/ns/ext/parameters#sampleRate"
#define SONORE_HOST_LV2_LOG_URI "http://lv2plug.in/ns/ext/log#"

/** LV2_Log_Log: printf for a plugin, with the kind of message by URID. */
struct HostLv2Log {
  void* handle;
  int (*printf)(void* handle, LV2_URID type, const char* fmt, ...);
  int (*vprintf)(void* handle, LV2_URID type, const char* fmt, va_list ap);
};

/** LV2_Options_Option: one value the host states, keyed and typed by URID.
 *  A list ends with an entry whose key and value are both zero. */
struct HostLv2Option {
  uint32_t context; // LV2_OPTIONS_INSTANCE, 0
  uint32_t subject;
  LV2_URID key;
  uint32_t size;
  LV2_URID type;
  const void* value;
};

// -- worker:schedule, from the host's side -----------------------------------
//
// A plugin's slow work -- loading a sample, building an impulse response --
// cannot happen in run(), and a plugin owns no thread to do it on. It asks
// the host's: run() schedules a job, the host does it elsewhere through the
// plugin's work(), and the answer comes back through work_response() in the
// audio thread, after a run() and before the next. Samplers and convolvers
// will not instantiate without it.

#define SONORE_HOST_LV2_WORKER__schedule "http://lv2plug.in/ns/ext/worker#schedule"
#define SONORE_HOST_LV2_WORKER__interface "http://lv2plug.in/ns/ext/worker#interface"

/** LV2_Worker_Status is 0 for success and 2 for "no space". */
using HostLv2WorkerRespond = uint32_t (*)(void* handle, uint32_t size, const void* data);

/** LV2_Worker_Schedule: the host's half, given to the plugin. */
struct HostLv2WorkerSchedule {
  void* handle;
  uint32_t (*schedule_work)(void* handle, uint32_t size, const void* data);
};

/** LV2_Worker_Interface: the plugin's half, from extension_data(). */
struct HostLv2WorkerInterface {
  uint32_t (*work)(LV2_Handle, HostLv2WorkerRespond respond, void* respondHandle, uint32_t size,
                   const void* data);
  uint32_t (*work_response)(LV2_Handle, uint32_t size, const void* body);
  uint32_t (*end_run)(LV2_Handle);
};

/**
 * One direction of the worker's traffic: whole messages, each a 32-bit
 * length and its bytes, in a ring one thread writes and one reads. Lock-free
 * and allocation-free once made, because one end is the audio thread. A
 * message that does not fit is refused: LV2 has "no space" for exactly that.
 */
class HostLv2WorkRing {
public:
  void allocate(size_t bytes) {
    buffer_.assign(bytes, 0);
    write_.store(0, std::memory_order_relaxed);
    read_.store(0, std::memory_order_relaxed);
  }
  size_t capacity() const { return buffer_.size(); }

  bool write(uint32_t size, const void* data) {
    const size_t cap = buffer_.size();
    const size_t w = write_.load(std::memory_order_relaxed);
    const size_t used = w - read_.load(std::memory_order_acquire);
    const size_t need = sizeof(uint32_t) + (size_t) size;
    if (cap == 0 || (size && !data) || need > cap - used) return false;
    copyIn(w, &size, sizeof(uint32_t));
    copyIn(w + sizeof(uint32_t), data, size);
    write_.store(w + need, std::memory_order_release);
    return true;
  }

  /** The next message into `out`, which holds capacity() bytes. */
  bool read(uint8_t* out, uint32_t* size) {
    const size_t r = read_.load(std::memory_order_relaxed);
    if (r == write_.load(std::memory_order_acquire)) return false;
    uint32_t n = 0;
    copyOut(r, &n, sizeof(uint32_t));
    copyOut(r + sizeof(uint32_t), out, n);
    read_.store(r + sizeof(uint32_t) + n, std::memory_order_release);
    *size = n;
    return true;
  }

private:
  // The positions only grow; the index into the buffer is their remainder.
  void copyIn(size_t at, const void* from, size_t n) {
    const size_t cap = buffer_.size(), i = at % cap, first = n < cap - i ? n : cap - i;
    if (first) std::memcpy(buffer_.data() + i, from, first);
    if (n > first) std::memcpy(buffer_.data(), static_cast<const uint8_t*>(from) + first, n - first);
  }
  void copyOut(size_t at, void* to, size_t n) const {
    const size_t cap = buffer_.size(), i = at % cap, first = n < cap - i ? n : cap - i;
    if (first) std::memcpy(to, buffer_.data() + i, first);
    if (n > first) std::memcpy(static_cast<uint8_t*>(to) + first, buffer_.data(), n - first);
  }

  std::vector<uint8_t> buffer_;
  std::atomic<size_t> write_{0}, read_{0};
};

/** How an interface tells the host a control moved. Format 0 means the buffer
 *  is one float and the port is an ordinary control port. */
using HostLv2UiWrite = void (*)(void* controller, uint32_t portIndex, uint32_t bufferSize,
                                uint32_t format, const void* buffer);

/** LV2UI_Descriptor: what a UI binary exports, one per UI it contains. */
struct HostLv2UiDescriptor {
  const char* URI;
  void* (*instantiate)(const struct HostLv2UiDescriptor* descriptor, const char* pluginUri,
                       const char* bundlePath, HostLv2UiWrite writeFunction, void* controller,
                       void** widget, const HostLv2Feature* const* features);
  void (*cleanup)(void* ui);
  void (*port_event)(void* ui, uint32_t portIndex, uint32_t bufferSize, uint32_t format,
                     const void* buffer);
  const void* (*extension_data)(const char* uri);
};

/** LV2UI_Idle_Interface: called on the host's UI tick. A non-zero answer
 *  means the UI has closed itself. */
struct HostLv2UiIdle {
  int (*idle)(void* ui);
};

/** LV2UI_Resize, both ways round: as a feature the host offers, an
 *  interface asks for a size through it; as an interface's extension data,
 *  the host tells the interface its new size (the handle field then unused,
 *  the interface's own handle passed instead). Zero is success. */
struct HostLv2UiResize {
  void* handle;
  int (*ui_resize)(void* handle, int width, int height);
};

/** LV2UI_Port_Map: a port's index by its symbol, for an interface that knows
 *  its plugin's ports by name. Answers 0xFFFFFFFF for one there is not. */
struct HostLv2UiPortMap {
  void* handle;
  uint32_t (*port_index)(void* handle, const char* symbol);
};

/** LV2UI_Touch: the user took hold of a control, or let it go. */
struct HostLv2UiTouch {
  void* handle;
  void (*touch)(void* handle, uint32_t portIndex, bool grabbed);
};

/** The one type of UI this platform can embed. A bundle built for X11 is
 *  faceless on Windows and saying otherwise puts an empty window in front of
 *  someone. */
inline const char* nativeLv2UiType() {
#if defined(_WIN32)
  return "http://lv2plug.in/ns/extensions/ui#WindowsUI";
#elif defined(__APPLE__)
  return "http://lv2plug.in/ns/extensions/ui#CocoaUI";
#else
  return "http://lv2plug.in/ns/extensions/ui#X11UI";
#endif
}

/** The file name out of a resolved lv2:binary reference. The manifest writes
 *  it relative to the bundle and the parser resolves it, so this takes the
 *  leaf back off rather than guessing at path separators twice. */
inline std::string binaryLeaf(const std::string& resolved) {
  const size_t slash = resolved.find_last_of("/\\");
  return slash == std::string::npos ? resolved : resolved.substr(slash + 1);
}

/** The file a bundle means by a reference the parser has resolved. A link has no
 *  spaces in it, so a name that has them is written with %20: the part that came
 *  out of the file, that is, and not the folder the user keeps it in. */
inline std::string bundleFile(const std::string& bundle, const std::string& resolved) {
  std::string folder = bundle;
  if (folder.empty() || (folder.back() != '/' && folder.back() != '\\')) folder += '/';
  const bool inside = resolved.compare(0, folder.size(), folder) == 0;
  std::string name;
  const auto digit = [](char c) {
    if (c >= '0' && c <= '9') return c - '0';
    const char lower = (char) (c | 0x20);
    return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
  };
  for (size_t i = inside ? folder.size() : 0; i < resolved.size(); ++i) {
    const bool escaped = resolved[i] == '%' && i + 2 < resolved.size();
    const int high = escaped ? digit(resolved[i + 1]) : -1;
    const int low = escaped ? digit(resolved[i + 2]) : -1;
    if (high < 0 || low < 0 || high + low == 0) {
      name += resolved[i];
    } else {
      name += (char) (high * 16 + low);
      i += 2;
    }
  }
  return folder + (inside ? name : binaryLeaf(name));
}

/** One port of an LV2 plugin, as the bundle's Turtle describes it: kind and
 *  direction, range and default, and what its values are called. */
struct Lv2Port {
  int index = -1;
  std::string symbol;
  bool isControl = false, isAudio = false, isAtom = false, isCv = false;
  bool isInput = false, isOutput = false;
  float defaultValue = 0.0f, minValue = 0.0f, maxValue = 1.0f;
  size_t atomBytes = 0; // what rsz:minimumSize says an atom port needs
  float* block = nullptr; // an audio port's buffer, from prepare() on
  /** The three as the bundle has them, and which it has. lv2:sampleRate makes
   *  the bounds fractions of the rate: "0 to 0.5" is up to Nyquist. */
  float statedDefault = 0.0f, statedMin = 0.0f, statedMax = 1.0f;
  bool hasDefault = false, hasMin = false, hasMax = false, ofRate = false;
  bool notAutomatic = false, notOnGui = false; ///< Not for modulation; not to be shown.

  /** The range at this rate. "Hosts that support bounds at all MUST support
   *  this property", says the core spec, and this one read a filter's 0.5 as
   *  half a hertz. A default inside the bounds as written is a fraction like
   *  them; one outside, 1000 between 0 and 0.5, can only be a value. */
  void resolveRange(double rate) {
    const float scale = ofRate ? (float) rate : 1.0f;
    const bool fraction = (!hasMin || statedDefault >= statedMin) && (!hasMax || statedDefault <= statedMax);
    const float def = hasDefault ? (fraction ? statedDefault * scale : statedDefault) : 0.0f;
    minValue = hasMin ? statedMin * scale : 0.0f;
    maxValue = hasMax ? statedMax * scale : 1.0f;
    // An end the plugin leaves out goes where the range still holds the other
    // one and the default. It was 0 or 1 whatever those were: from 20 up came
    // out as 20 to 1, where nothing can be set.
    if (!hasMin) minValue = (std::min)((std::min)(0.0f, def), hasMax ? maxValue - 1.0f : 0.0f);
    if (!hasMax) maxValue = (std::max)((std::max)(1.0f, def), minValue + 1.0f);
    defaultValue = hasDefault ? def : (minValue <= 0.0f && maxValue >= 0.0f ? 0.0f : minValue);
  }
  std::string name;
  // What a value of this control is called: lv2:integer, lv2:toggled or an
  // lv2:enumeration of whole numbers make it stepped; scale points name
  // values; the unit's symbol follows a number.
  bool stepped = false, toggled = false;
  std::vector<std::pair<float, std::string>> scalePoints;
  std::string unit;
  // An atom port's atom:supports: whether it names midi:MidiEvent, and
  // whether it names anything at all -- a port that says it carries patch
  // messages is not where MIDI goes.
  bool supportsMidi = false, declaresSupport = false;
  bool supportsPatch = false; // patch:Message: the settings that are no port
  /** An atom port that takes time:Position, which is how the song's position
   *  reaches an LV2 plugin. It may well be the MIDI one. */
  bool supportsTime = false;
  // What the port is FOR, when it is the host's rather than the user's: its
  // lv2:designation (lv2:latency, lv2:enabled, lv2:freeWheeling), and whether
  // it carries lv2:reportsLatency, the older way to say the first.
  std::string designation;
  bool reportsLatency = false;
  /** An audio port that is not one of the main ones: a sidechain, or in a group
   *  other than the one the plugin calls its main. The caller has nothing for
   *  such an input, which is silent, and hears nothing of such an output. */
  bool isSidechain = false;
  std::string group, groupName; ///< The port group it is in and what that is called, or empty.
  /** Which of the plugin's buses it is in, and which channel of that. */
  uint32_t bus = 0, channel = 0;
};

/** The loudspeaker an lv2:designation names, or kChannelUnknown. */
inline uint8_t lv2Speaker(const std::string& designation) {
  static const std::string kGroups = "http://lv2plug.in/ns/ext/port-groups#";
  static const struct {
    const char* name;
    uint8_t role;
  } kNames[] = {{"left", kChannelFL},        {"right", kChannelFR},        {"center", kChannelFC},
                {"rearLeft", kChannelBL},    {"rearRight", kChannelBR},    {"rearCenter", kChannelBC},
                {"sideLeft", kChannelSL},    {"sideRight", kChannelSR},    {"centerLeft", kChannelFLC},
                {"centerRight", kChannelFRC}, {"lowFrequencyEffects", kChannelLFE}};
  if (designation.compare(0, kGroups.size(), kGroups) != 0) return kChannelUnknown;
  for (const auto& known : kNames)
    if (designation.compare(kGroups.size(), std::string::npos, known.name) == 0) return known.role;
  return kChannelUnknown;
}

/**
 * One parsed document's triples by subject, for a loader that asks it
 * hundreds of questions.
 *
 * turtle::Document reads every triple to answer one object() or objects(),
 * which is right for a question or two. Loading an LV2 plugin asks a dozen questions of every port and two of
 * every port of every preset: a plugin with 256 parameters and 16 presets
 * made thirteen thousand such reads of documents of up to twelve thousand
 * triples, 180 ms per instance, and nine seconds for a session with fifty.
 * Here a subject's triples are found by a binary search instead.
 *
 * The answers are the document's own, in its order: the triples of one
 * subject are kept in the order the file wrote them, so object() is the
 * first one Document::object() finds and objects() the list it returns.
 * The document must outlive the index and not change while it is used.
 */
class TripleIndex {
public:
  explicit TripleIndex(const turtle::Document& doc) : doc_(&doc) {
    order_.resize(doc.triples.size());
    for (size_t i = 0; i < order_.size(); ++i) order_[i] = i;
    std::stable_sort(order_.begin(), order_.end(), [&doc](size_t a, size_t b) {
      return doc.triples[a].subject < doc.triples[b].subject;
    });
  }

  /** Positions in the document of the triples about one subject. */
  struct Range {
    std::vector<size_t>::const_iterator first, last;
    std::vector<size_t>::const_iterator begin() const { return first; }
    std::vector<size_t>::const_iterator end() const { return last; }
  };

  Range about(const std::string& subject) const {
    const auto& triples = doc_->triples;
    const auto first = std::lower_bound(order_.begin(), order_.end(), subject,
                                        [&triples](size_t i, const std::string& s) { return triples[i].subject < s; });
    const auto last = std::upper_bound(first, order_.end(), subject,
                                       [&triples](const std::string& s, size_t i) { return s < triples[i].subject; });
    return Range{first, last};
  }

  const turtle::Triple& at(size_t position) const { return doc_->triples[position]; }

  /** As Document::object(). */
  std::string object(const std::string& subject, const std::string& predicate) const {
    for (size_t i : about(subject))
      if (doc_->triples[i].predicate == predicate) return doc_->triples[i].object;
    return std::string();
  }

  /** As Document::objects(). */
  std::vector<std::string> objects(const std::string& subject, const std::string& predicate) const {
    std::vector<std::string> found;
    for (size_t i : about(subject))
      if (doc_->triples[i].predicate == predicate) found.push_back(doc_->triples[i].object);
    return found;
  }

private:
  const turtle::Document* doc_;
  std::vector<size_t> order_; // positions, by subject, each subject's in document order
};

/** The symbol of an LV2 units:unit -- one of the extension's own, or a unit
 *  the bundle declares with units:symbol (else rdfs:label). Empty for none,
 *  and for the units whose number is the whole story (coef, midiNote).
 *  `doc` is the bundle's turtle::Document, or a detail::TripleIndex of it. */
template <typename Triples>
inline std::string lv2UnitSymbol(const Triples& doc, const std::string& unit) {
  static const std::string kUnits = "http://lv2plug.in/ns/extensions/units#";
  if (unit.empty()) return std::string();
  if (unit.compare(0, kUnits.size(), kUnits) == 0) {
    static const char* const kSymbols[][2] = {
        {"db", "dB"},       {"hz", "Hz"},     {"khz", "kHz"},  {"mhz", "MHz"},
        {"ms", "ms"},       {"s", "s"},       {"min", "min"},  {"pc", "%"},
        {"cent", "ct"},     {"semitone12TET", "semi"},         {"bpm", "bpm"},
        {"oct", "oct"},     {"degree", "deg"},                 {"frame", "frames"},
        {"beat", "beats"},  {"bar", "bars"},  {"m", "m"},      {"cm", "cm"},
        {"mm", "mm"},       {"km", "km"},     {"inch", "in"},  {"mile", "mi"},
    };
    const std::string name = unit.substr(kUnits.size());
    for (const auto& u : kSymbols)
      if (name == u[0]) return u[1];
    return std::string();
  }
  std::string symbol = doc.object(unit, kUnits + "symbol");
  if (symbol.empty()) symbol = doc.object(unit, "http://www.w3.org/2000/01/rdf-schema#label");
  return symbol;
}

/** One pset:Preset, reduced to what applying it costs: port indices and the
 *  values they take.
 *
 *  A preset that says nothing about a port leaves it alone -- that is LV2's
 *  rule, not a shortcut here, and it is why this is a sparse list rather than
 *  a full control vector. What it says of the plugin's own state (state:state)
 *  is kept beside it, by the plugin: a value is told by its URID. */
struct Lv2Preset {
  std::string uri;  ///< The preset's own URI.
  std::string name; ///< Its rdfs:label, the name a menu shows.
  std::vector<std::pair<int, float>> values; ///< (port index, value) for each port it sets.
};

/**
 * Atoms between an interface's thread and the audio thread, one direction
 * each: a single-producer, single-consumer ring of records, each a port
 * index and an atom -- header and body -- of any size the ring can hold.
 *
 * Variable-sized, which MpscQueue's fixed slots are not: what an interface
 * writes may be a file path, and what a plugin sends back its whole state as
 * text, and a slot big enough for those would make a queue enormous to carry
 * three bytes of MIDI. Single-producer is the format's own rule: an
 * interface calls write_function from its one thread, and only process()
 * writes the other way. Nothing allocates once it is made, and a producer
 * never waits -- a record that does not fit now is refused, and the caller
 * counts it.
 */
class AtomRing {
public:
  /** [main-thread, nothing running] `capacity`: a power of two, at least 8. */
  void allocate(size_t capacity) {
    storage_.assign(capacity, 0);
    mask_ = capacity - 1;
    head_.store(0, std::memory_order_relaxed);
    tail_.store(0, std::memory_order_relaxed);
  }

  /** [producer] One record. False, and nothing written, when it does not
   *  fit in what the consumer has left free. */
  bool push(uint32_t port, const void* atom, uint32_t size) {
    if (storage_.empty() || (!atom && size > 0)) return false;
    const size_t need = kHeader + padded(size);
    const size_t head = head_.load(std::memory_order_relaxed);
    const size_t used = head - tail_.load(std::memory_order_acquire);
    if (need > storage_.size() - used) return false;
    const uint32_t header[2] = {port, size};
    copyIn(head, header, kHeader);
    copyIn(head + kHeader, atom, size);
    head_.store(head + need, std::memory_order_release);
    return true;
  }

  /** [consumer] The next record's port and size, left where it is. */
  bool peek(uint32_t& port, uint32_t& size) const {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    if (storage_.empty() || head_.load(std::memory_order_acquire) == tail) return false;
    uint32_t header[2];
    copyOut(tail, header, kHeader);
    port = header[0];
    size = header[1];
    return true;
  }
  /** [consumer] The next record's atom into `out`, which has room for the
   *  size peek() gave, and the record taken. */
  void take(void* out) {
    uint32_t port = 0, size = 0;
    if (!peek(port, size)) return;
    const size_t tail = tail_.load(std::memory_order_relaxed);
    copyOut(tail + kHeader, out, size);
    tail_.store(tail + kHeader + padded(size), std::memory_order_release);
  }
  /** [consumer] The next record, dropped. */
  void skip() {
    uint32_t port = 0, size = 0;
    if (!peek(port, size)) return;
    tail_.store(tail_.load(std::memory_order_relaxed) + kHeader + padded(size),
                std::memory_order_release);
  }
  /** Has the consumer taken all there is? */
  bool empty() const { return tail_.load(std::memory_order_acquire) == head_.load(std::memory_order_acquire); }
  /** [consumer] Everything written so far, dropped. */
  void clear() { tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release); }

private:
  /** Port and size, ahead of every record; with every record padded to 8,
   *  a header never straddles the end of the storage. */
  static constexpr size_t kHeader = 8;
  static size_t padded(size_t n) { return (n + 7u) & ~(size_t) 7u; }

  void copyIn(size_t at, const void* from, size_t n) {
    const size_t start = at & mask_, first = (std::min)(n, storage_.size() - start);
    if (first > 0) std::memcpy(storage_.data() + start, from, first);
    if (n > first) std::memcpy(storage_.data(), static_cast<const uint8_t*>(from) + first, n - first);
  }
  void copyOut(size_t at, void* to, size_t n) const {
    const size_t start = at & mask_, first = (std::min)(n, storage_.size() - start);
    if (first > 0) std::memcpy(to, storage_.data() + start, first);
    if (n > first) std::memcpy(static_cast<uint8_t*>(to) + first, storage_.data(), n - first);
  }

  std::vector<uint8_t> storage_;
  size_t mask_ = 0;
  /** Bytes ever written and ever taken: each grows, and only its own side
   *  writes it. */
  std::atomic<size_t> head_{0}, tail_{0};
};

} // namespace detail

class Lv2Plugin;
inline std::unique_ptr<HostedPlugin> loadLv2(const PluginDescription&);

/** The LV2 side of it: a plugin loaded from its bundle -- the Turtle read for
 *  its ports and presets, the binary for its code -- and driven as
 *  HostedPlugin describes. Made by loadLv2(). Control ports are floats the
 *  host owns; a value's text comes from the bundle, since LV2 has no call
 *  that asks the plugin. */
class Lv2Plugin final : public HostedPlugin {
public:
  /** [main-thread, audio stopped] Release, close the interface, stop the
   *  worker, clean the instance up and close the binary. */
  ~Lv2Plugin() override { unload(); }

  const PluginDescription& description() const override { return desc_; }
  bool isValid() const override { return descriptor_ != nullptr; }

  bool prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels = 2) override;
  /** deactivate() only after activate(): the specification pairs them, and a
   *  release before any prepare, or a second release, deactivated an instance
   *  that was not active -- which a plugin may answer by freeing what it never
   *  allocated. */
  void release() override {
    if (active_ && handle_ && descriptor_ && descriptor_->deactivate) {
      // deactivate() is in the instantiation class too: not beside a work()
      // the worker is still doing. This is the main thread, which may wait.
      std::lock_guard<std::mutex> alone(workRunning_);
      descriptor_->deactivate(handle_);
    }
    active_ = false;
    resetPending_.store(false, std::memory_order_relaxed);
  }
  void reset() override {
    // LV2 has no reset entry point. Deactivating and reactivating is what the
    // specification says clears a plugin's state, and it is what a host does.
    // But both are in the instantiation class -- nothing else on the
    // instance beside them -- and a reset straight from here ran beside a
    // state restore on the main thread and the worker's work(). So it is
    // applied at the start of the next block, under the gate the block takes,
    // when no work() is under way (see process()), as CLAP's reset is.
    if (!handle_ || !descriptor_ || !active_) return;
    resetPending_.store(true, std::memory_order_release);
  }

  void process(AudioBlock<float>& io, const MidiBuffer* midi = nullptr) override;

  /** The lv2:latency output, as the last block left it, and only if it is a
   *  number of samples: below a billion, as the LADSPA side has it. The port
   *  is a float the plugin writes, and 1e10 converted to uint32 is undefined
   *  -- it came back as 1,410,065,408 -- and it was read from the port
   *  itself, which the audio thread writes during run(). */
  uint32_t latencySamples() const override {
    if (latencyPort_ < 0 || (size_t) latencyPort_ >= controls_.size()) return 0;
    const size_t at = (size_t) latencyPort_;
    const float value = at < outputControl_.size() && outputControl_[at]
                            ? reported_[at].load(std::memory_order_relaxed)
                            : wanted_[at].load(std::memory_order_relaxed);
    return value > 0.0f && value < 1.0e9f ? (uint32_t) (value + 0.5f) : 0u;
  }
  uint32_t tailSamples() const override { return 0; } // LV2 core has no tail
  bool takeStateDirty() override { return stateDirty_.exchange(false, std::memory_order_acq_rel); }
  bool takeParameterInfoChanged() override {
    const bool changed = infoChanged_;
    infoChanged_ = false;
    return changed;
  }
  bool acceptsMidi() const override { return atomInPort_ >= 0; }
  std::vector<HostedBus> buses(bool input) const override { return portBuses_[input ? 0 : 1]; }
  bool hasAudioInput() const override { return !audioIn_.empty(); }

  int numParameters() const override { return (int) params_.size(); }
  const HostedParam& parameter(int index) const override { return params_[(size_t) index]; }

  double parameterValue(int index) const override {
    if (index < 0 || index >= numParameters()) return 0.0;
    const HostedParam& p = params_[(size_t) index];
    // A meter as the last block left it, from the copy the interface reads.
    return (p.readOnly ? reported_ : wanted_)[(size_t) p.id].load(std::memory_order_relaxed);
  }

  bool setParameterValue(int index, double value) override {
    if (index < 0 || index >= numParameters()) return false;
    const HostedParam& p = params_[(size_t) index];
    if (p.readOnly) return false;
    if (value != value) return false; // clamping keeps it, and the plugin would read it
    double clamped = value < p.minValue ? p.minValue : (value > p.maxValue ? p.maxValue : value);
    if (p.stepped) clamped = std::floor(clamped + 0.5); // there is nothing between two choices
    if (provisional((size_t) p.id)) clamped = value;
    // Into the port at the next block (see want()): the format has no event
    // list, but the port is read by run() on the audio thread, and written
    // here while it ran it was a data race -- and a plugin that reads its
    // port more than once a block saw two values in one.
    want((size_t) p.id, (float) clamped);
    return true;
  }

  /** What the bundle lets a value be called: a scale point's label, On or
   *  Off for a toggle, else the number -- whole for a stepped control -- and
   *  the unit's symbol. LV2 has no call into the plugin for its own text, so
   *  this is everything there is to say. */
  std::string parameterText(int index, double value) const override {
    const detail::Lv2Port* port = nullptr;
    if (index >= 0 && index < (int) params_.size())
      for (const detail::Lv2Port& p : ports_)
        if (p.index == (int) params_[(size_t) index].id) port = &p;
    char buffer[96];
    if (!port) {
      numtext::format(buffer, sizeof(buffer), value, "%g");
      return std::string(buffer);
    }
    const double tolerance = 1e-6 * (std::fabs(value) > 1.0 ? std::fabs(value) : 1.0);
    for (const auto& point : port->scalePoints)
      if (std::fabs((double) point.first - value) <= tolerance) return point.second;
    if (port->toggled) return value >= 0.5 ? "On" : "Off";
    if (port->stepped) std::snprintf(buffer, sizeof(buffer), "%.0f", value);
    else numtext::format(buffer, sizeof(buffer), value, "%g");
    std::string text(buffer);
    if (!port->unit.empty()) text += " " + port->unit;
    return text;
  }

  bool saveState(std::vector<uint8_t>& out) const override;
  bool loadState(const uint8_t* data, size_t size) override;

  const MidiBuffer& producedMidi() const override { return produced_; }

  /** Nothing, unless an interface is open.
   *
   *  The PLUGIN has no channel for this and cannot have one: an LV2 control
   *  port is a float the host owns and the plugin only reads. What can report
   *  is the UI, which is a separate binary with a separate lifetime, talking
   *  through the write function it was handed at instantiate. So a closed
   *  editor reports nothing and an open one reports what the user did to it,
   *  which is the truth about the format rather than a shape borrowed from
   *  the other two. */
  size_t drainParameterEdits(std::vector<ParamEdit>& out) override {
    const size_t added = edits_.size();
    out.insert(out.end(), edits_.begin(), edits_.end());
    edits_.clear();
    return added;
  }

  int numProperties() const override { return (int) properties_.size(); }
  const HostedProperty& property(int index) const override { return properties_[(size_t) index].info; }
  HostedPropertyValue propertyValue(int index) const override {
    return index >= 0 && index < numProperties() ? properties_[(size_t) index].value : HostedPropertyValue();
  }
  bool setPropertyValue(int index, const HostedPropertyValue& value) override {
    if (index < 0 || index >= numProperties()) return false;
    Property& p = properties_[(size_t) index];
    if (p.info.readOnly) return false;
    HostedPropertyValue v = value;
    const bool isText = p.info.type >= HostedProperty::Type::kText;
    if (isText) {
      v.number = 0.0;
      if (v.text.size() > 4000 || v.text.find('\0') != std::string::npos) return false;
    } else {
      v.text.clear();
      if (!(v.number == v.number)) return false;
      if (p.info.hasMin) v.number = (std::max)(v.number, p.info.minValue);
      if (p.info.hasMax) v.number = (std::min)(v.number, p.info.maxValue);
    }
    std::vector<uint8_t> bytes;
    atomBody(p, v, bytes);
    // What was told before has all been heard: only what follows is waiting.
    if (propertyIn_.empty())
      for (Property& q : properties_) q.waiting = false;
    if (!tellProperty(patch_.set, p.key, p.atomType, bytes)) return false;
    readAtomBody(p.atomType, bytes.data(), bytes.size(), v); // as the plugin has it: a whole number is one
    p.value = v;
    p.waiting = true;
    return true;
  }
  size_t drainPropertyChanges(std::vector<int>& out) override {
    hearProperties();
    size_t added = 0;
    for (size_t i = 0; i < properties_.size(); ++i) {
      if (!properties_[i].changed) continue;
      properties_[i].changed = false;
      out.push_back((int) i);
      ++added;
    }
    return added;
  }

  bool hasEditor() const override { return !uiBinary_.empty() && !uiUri_.empty(); }

  bool openEditor(void* parent) override {
    if (uiHandle_ || !parent || !hasEditor()) return false;
    uiLib_ = detail::openLib(uiBinary_.c_str());
    if (!uiLib_) return false;

    auto entry =
        (const detail::HostLv2UiDescriptor* (*) (uint32_t)) detail::libSymbol(uiLib_, "lv2ui_descriptor");
    if (!entry) {
      detail::closeLib(uiLib_);
      uiLib_ = nullptr;
      return false;
    }
    // By URI, not by index. One binary is allowed to carry several interfaces
    // and taking the first would be taking whichever happened to be built
    // first -- a different plugin's face, in a bundle that ships two.
    for (uint32_t i = 0;; ++i) {
      const detail::HostLv2UiDescriptor* d = entry(i);
      if (!d) break;
      if (d->URI && uiUri_ == d->URI) {
        uiDesc_ = d;
        break;
      }
    }
    if (!uiDesc_ || !uiDesc_->instantiate) {
      detail::closeLib(uiLib_);
      uiLib_ = nullptr;
      return false;
    }

    // urid:map and unmap beside the parent: an interface that talks to its
    // plugin in atoms names everything it says -- atom:eventTransfer, its
    // own message types -- through the map, and was given none, so it could
    // say nothing. The same map the plugin has, so both ends agree on ids.
    map_.handle = this;
    map_.map = mapUri;
    unmap_.handle = this;
    unmap_.unmap = unmapUri;
    detail::HostLv2Feature parentFeature{SONORE_HOST_LV2_UI__parent, parent};
    detail::HostLv2Feature mapFeature{LV2_URID__map, &map_};
    detail::HostLv2Feature unmapFeature{LV2_URID__unmap, &unmap_};
    // The plugin's own options, the rate among them: an interface built with
    // the DPF framework will not instantiate without them either. Before the
    // first prepare() the list is empty -- its first entry is the end.
    // And how many device pixels a logical one is, where it is known: an
    // interface is told as it is made, or never.
    size_t given = 0;
    for (; given < sizeof(options_) / sizeof(options_[0]) && options_[given].key != 0; ++given)
      uiOptions_[given] = options_[given];
    uiScale_ = (float) editorScale_;
    if (uiScale_ > 0.0f)
      uiOptions_[given++] = {0, 0, mapUri(this, SONORE_HOST_LV2_UI__scaleFactor), (uint32_t) sizeof(float),
                             mapUri(this, LV2_ATOM__Float), &uiScale_};
    uiOptions_[given] = detail::HostLv2Option{};
    detail::HostLv2Feature optionsFeature{SONORE_HOST_LV2_OPTIONS__options, uiOptions_};
    // ui:resize, so the interface can say the size it wants: heard here and
    // answered by editorSize(), where the widget's own size cannot be read.
    uiRequestedWidth_ = uiRequestedHeight_ = 0;
    uiResizeRequest_.handle = this;
    uiResizeRequest_.ui_resize = uiAsksForSize;
    detail::HostLv2Feature resizeFeature{SONORE_HOST_LV2_UI__resize, &uiResizeRequest_};
    uiSizeTaken_.handle = this;
    uiSizeTaken_.ui_resize = uiTookSize;
    detail::HostLv2Feature sizeTakenFeature{SONORE_HOST_LV2_UI__sizeTaken, &uiSizeTaken_};
    // "To indicate support, the host should pass a feature to instantiate()
    // with this URI": idleEditor() called an interface that had not been told
    // it would be, and one that looks may refuse to open.
    detail::HostLv2Feature idleFeature{SONORE_HOST_LV2_UI__idleInterface, nullptr};
    uiPortMap_.handle = this;
    uiPortMap_.port_index = uiPortIndex;
    detail::HostLv2Feature portMapFeature{SONORE_HOST_LV2_UI__portMap, &uiPortMap_};
    // ui:touch, LV2's gesture marks: the caller got them from the other
    // formats and never from this one.
    uiTouch_.handle = this;
    uiTouch_.touch = uiTouched;
    detail::HostLv2Feature touchFeature{SONORE_HOST_LV2_UI__touch, &uiTouch_};
    const detail::HostLv2Feature* features[] = {&parentFeature,  &mapFeature,  &unmapFeature,
                                        &optionsFeature, &resizeFeature, &idleFeature,
                                        &portMapFeature, &touchFeature, &sizeTakenFeature, nullptr};

    // The queues the interface and the audio thread pass atoms through, made
    // at the first open and kept until the plugin goes, never remade, so
    // neither end allocates. 64 KB toward the plugin holds dozens of
    // messages between two blocks; 128 KB toward the interface holds five
    // full output buffers, a few blocks' worth of a busy notify port between
    // two of the caller's idle ticks. Past that, dropped and counted. They
    // were made at load, and a session of LV2 plugins whose editors were
    // never opened held 192 KB per plugin for them. Before instantiate(): an
    // interface may write as it starts. Published to the audio thread by
    // uiRings_, which deliverFromUi() reads before it touches fromUi_.
    if (uridEventTransfer_ != 0 && !uiRings_.load(std::memory_order_relaxed)) {
      fromUi_.allocate((size_t) 1 << 16);
      toUi_.allocate((size_t) 1 << 17);
      uiRings_.store(true, std::memory_order_release);
    }

    uiWidget_ = nullptr;
    uiHandle_ = uiDesc_->instantiate(uiDesc_, desc_.id.c_str(), (desc_.path + "/").c_str(),
                                     uiWrite, this, &uiWidget_, features);
    if (!uiHandle_) {
      detail::closeLib(uiLib_);
      uiLib_ = nullptr;
      uiDesc_ = nullptr;
      return false;
    }

    if (uiDesc_->extension_data)
      uiIdle_ = static_cast<const detail::HostLv2UiIdle*>(
          uiDesc_->extension_data(SONORE_HOST_LV2_UI__idleInterface));

    // The interface starts blank and the ports are not at their defaults if
    // this plugin has been played with. Sending the current value of every
    // control is what a host owes a UI it just opened -- the outputs too.
    uiEchoed_.assign(controls_.size(), 0.0f);
    for (const detail::Lv2Port& p : ports_)
      if (p.isControl && (p.isInput || p.isOutput)) sendPortToUi(p.index, true);
    // What the plugin sent while no interface listened is a closed one's
    // news; from here on its atom outputs are copied for this one.
    toUi_.clear();
    uiListening_.store(true, std::memory_order_release);

    // The size it was closed at. The other formats' plugins keep it; an LV2
    // interface is gone once closed and has nowhere to, so each one came back
    // as it was designed. Not one that opened at some size of its own.
    // At another scale it is as many times larger as it opens.
    const UiSize closed = uiClosed_;
    uiOpened_ = UiSize();
    uiOpened_.scale = uiScale_;
    if (editorSize(uiOpened_.width, uiOpened_.height) && closed.openedWidth > 0) {
      const double by = closed.scale == uiScale_ ? 1.0 : (double) uiOpened_.width / closed.openedWidth;
      const auto scaled = [by](uint32_t v) { return (uint32_t) ((double) v * by + 0.5); };
      if (uiOpened_.width == scaled(closed.openedWidth) && uiOpened_.height == scaled(closed.openedHeight) &&
          (closed.width != closed.openedWidth || closed.height != closed.openedHeight))
        setEditorSize(scaled(closed.width), scaled(closed.height));
    }
    return true;
  }

  /** The interface's own ui:resize: the widget is sized first, as a host
   *  does when its window is dragged, and the interface is then told. One
   *  without the interface cannot be resized from here. */
  bool setEditorSize(uint32_t width, uint32_t height) override {
    if (!uiHandle_ || !uiDesc_ || !uiDesc_->extension_data || width == 0 || height == 0) return false;
    const auto* resize =
        static_cast<const detail::HostLv2UiResize*>(uiDesc_->extension_data(SONORE_HOST_LV2_UI__resize));
    if (!resize || !resize->ui_resize) return false;
#if defined(_WIN32)
    if (uiWidget_)
      SetWindowPos((HWND) uiWidget_, nullptr, 0, 0, (int) width, (int) height,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
    // Before the call: an interface that takes another size says so from inside
    // it, by our sizeTaken feature or by ui:resize, and that is the one to keep.
    const uint32_t wasWidth = uiRequestedWidth_, wasHeight = uiRequestedHeight_;
    uiRequestedWidth_ = width;
    uiRequestedHeight_ = height;
    if (resize->ui_resize(uiHandle_, (int) width, (int) height) == 0) return true;
    if (uiRequestedWidth_ == width && uiRequestedHeight_ == height) { // refused, and named no other
      uiRequestedWidth_ = wasWidth;
      uiRequestedHeight_ = wasHeight;
    }
    return false;
  }

  void closeEditor() override {
    uiListening_.store(false, std::memory_order_release);
    UiSize now = uiOpened_;
    now.openedWidth = uiOpened_.width;
    now.openedHeight = uiOpened_.height;
    if (editorSize(now.width, now.height)) uiClosed_ = now;
    if (uiHandle_ && uiDesc_ && uiDesc_->cleanup) uiDesc_->cleanup(uiHandle_);
    // Closed with a control still held: nobody is left to let go of it.
    while (!uiHeld_.empty()) uiTouched(this, uiHeld_.back(), false);
    uiHandle_ = nullptr;
    uiWidget_ = nullptr;
    uiIdle_ = nullptr;
    uiDesc_ = nullptr;
    if (uiLib_) detail::closeLib(uiLib_);
    uiLib_ = nullptr;
  }

  /** LV2 is the one format here that needs the host to keep the interface
   *  alive. There is no message loop of the plugin's own: the bundle asks for
   *  ui:idleInterface and the host calls it, which is where a webview gets
   *  pumped and where anything the page said becomes a port write. Skipping
   *  it gives a face that draws once and then stops responding. */
  void idleEditor() override {
    // Non-zero is the interface saying it has closed itself -- a close box
    // of its own, a renderer that died -- and the host is to stop calling
    // it. This went on calling idle() and port_event() on it every tick,
    // and kept it "open", so the caller could not open it again: an editor
    // gone from the screen and impossible to bring back. It is an embedded
    // one, with no showInterface to show it again by, so it is cleaned up
    // as if the caller had closed it -- editorSize() says no more, and
    // openEditor() makes a new one.
    if (uiIdle_ && uiIdle_->idle && uiHandle_ && uiIdle_->idle(uiHandle_) != 0) {
      closeEditor();
      return;
    }
    // The other direction, on the same beat: a control that moved for any
    // reason -- automation, a preset, another editor -- has to reach the
    // interface, or it shows numbers that stopped being true. And every
    // OUTPUT control, which is how a meter, a gain reduction or anything
    // else the plugin reports reaches an interface that shares no memory
    // with it: only the inputs were sent, and every meter in an LV2 editor
    // stood still, the SDK's own among them.
    for (const detail::Lv2Port& p : ports_)
      if (p.isControl && (p.isInput || p.isOutput)) sendPortToUi(p.index, false);
    deliverToUi();
  }

  /** Atoms that went no further between the plugin and its interface, each
   *  way: a queue that was full drops what does not fit and counts it here,
   *  rather than make the audio thread or the interface wait. */
  uint64_t droppedUiEvents() const {
    return droppedFromUi_.load(std::memory_order_relaxed) +
           droppedToUi_.load(std::memory_order_relaxed);
  }

  bool editorSize(uint32_t& width, uint32_t& height) const override {
    if (!uiHandle_ || !uiWidget_) return false;
#if defined(_WIN32)
    RECT rect{};
    if (!GetClientRect((HWND) uiWidget_, &rect)) return false;
    width = (uint32_t) (rect.right - rect.left);
    height = (uint32_t) (rect.bottom - rect.top);
    return width > 0 && height > 0;
#else
    // The widget is a GtkWidget* or an NSView* and asking it its size means
    // linking the toolkit it belongs to. What the interface asked for, was
    // given, or said it took instead is the size there is to answer.
    if (uiRequestedWidth_ == 0 || uiRequestedHeight_ == 0) return false;
    width = uiRequestedWidth_;
    height = uiRequestedHeight_;
    return true;
#endif
  }

  /** LV2 has ui:scaleFactor among the options an interface is made with, and
   *  no call for afterwards: said before openEditor(), or false, and it is the
   *  next one's. Whether an interface heeds it cannot be known. */
  bool setEditorScale(double scale) override {
    if (!(scale > 0.0)) return false;
    editorScale_ = scale;
    return hasEditor() && !uiHandle_;
  }

  int numPresets() const override { return (int) presets_.size(); }
  std::string presetName(int index) const override {
    if (index < 0 || index >= numPresets()) return std::string();
    return presets_[(size_t) index].name;
  }
  bool loadPreset(int index) override {
    if (index < 0 || index >= numPresets()) return false;
    // A set of port values, floats this host owns, and for a plugin that keeps
    // more than those a piece of its state. That was not read: a sampler's
    // preset was listed, was said to have loaded, and loaded nothing. One with
    // something in it that has no reading here is refused, whole.
    const BundleState& state = presetState_[(size_t) index];
    if (state.unreadable || (presets_[(size_t) index].values.empty() && state.properties.empty())) return false;
    if (!state.properties.empty()) {
      const LV2_State_Interface* iface = stateInterface();
      if (!iface || !iface->restore) return false;
      applyState(state.properties, /*whole=*/false);
    }
    for (const auto& pv : presets_[(size_t) index].values)
      if (pv.first >= 0 && (size_t) pv.first < controls_.size() && !outputControl_[(size_t) pv.first])
        want((size_t) pv.first, pv.second);
    presetAt_ = index;
    return true;
  }
  int currentPreset() const override { return presetAt_; }

  bool hasBypass() const override { return enabledPort_ >= 0; }
  /** INVERTED. lv2:enabled is not a bypass switch, it is the opposite one, and
   *  a host that copied the value across formats would bypass every plugin it
   *  meant to leave alone. */
  bool isBypassed() const override {
    return enabledPort_ >= 0 && wanted_[(size_t) enabledPort_].load(std::memory_order_relaxed) < 0.5f;
  }
  bool setBypassed(bool bypassed) override {
    if (enabledPort_ < 0) return false;
    // Into the port at the next block, as setParameterValue.
    want((size_t) enabledPort_, bypassed ? 0.0f : 1.0f);
    return true;
  }

private:
  friend std::unique_ptr<HostedPlugin> loadLv2(const PluginDescription&);
  Lv2Plugin() = default;

  /** The interface saying a control moved.
   *
   *  Two things happen, and a host that does only one of them is broken in a
   *  way users describe as "the knob springs back": the value is written to
   *  the PORT, because in LV2 the host owns that float and nobody else will
   *  write it, and it is recorded as an edit so automation can see it. */
  static void uiWrite(void* controller, uint32_t portIndex, uint32_t bufferSize, uint32_t format,
                      const void* buffer) {
    auto* self = static_cast<Lv2Plugin*>(controller);
    if (self && format != 0) {
      self->uiWriteAtom(portIndex, bufferSize, format, buffer);
      return;
    }
    if (!self || bufferSize != sizeof(float) || !buffer) return;
    if (portIndex >= self->controls_.size() || self->outputControl_[portIndex]) return;
    const float value = *static_cast<const float*>(buffer);
    self->want(portIndex, value);
    if (portIndex < self->uiEchoed_.size()) self->uiEchoed_[portIndex] = value;

    const int index = self->paramIndex_.find(portIndex);
    if (index >= 0 && self->edits_.size() < 4096)
      self->edits_.push_back({ParamEdit::Kind::kValue, index, (double) value});
  }

  static uint32_t uiPortIndex(void* handle, const char* symbol) {
    if (symbol)
      for (const detail::Lv2Port& p : static_cast<Lv2Plugin*>(handle)->ports_)
        if (p.symbol == symbol) return (uint32_t) p.index;
    return 0xFFFFFFFFu;
  }
  static void uiTouched(void* handle, uint32_t port, bool grabbed) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    const auto held = std::find(self->uiHeld_.begin(), self->uiHeld_.end(), port);
    if ((held != self->uiHeld_.end()) == grabbed) return;
    const int index = self->paramIndex_.find(port);
    if (index < 0) return;
    if (grabbed) self->uiHeld_.push_back(port);
    else self->uiHeld_.erase(held);
    self->edits_.push_back({grabbed ? ParamEdit::Kind::kGestureBegin : ParamEdit::Kind::kGestureEnd, index, 0.0});
  }

  /** Tell the interface what a port is at, if it does not already know.
   *
   *  `force` is for the moment an editor opens, when it knows nothing. After
   *  that only changes go out: a host that re-sent every value on every idle
   *  would be fighting the mouse that is dragging one. */
  void sendPortToUi(int index, bool force) {
    if (!uiHandle_ || !uiDesc_ || !uiDesc_->port_event) return;
    if (index < 0 || (size_t) index >= controls_.size()) return;
    if ((size_t) index >= uiEchoed_.size()) uiEchoed_.resize(controls_.size(), 0.0f);
    // An output is the audio thread's to write: read as the last block left
    // it, from its copy, not from the port the plugin may be writing now.
    const size_t at = (size_t) index;
    const float value = at < outputControl_.size() && outputControl_[at]
                            ? reported_[at].load(std::memory_order_relaxed)
                            : wanted_[at].load(std::memory_order_relaxed);
    if (!force && uiEchoed_[(size_t) index] == value) return;
    uiEchoed_[(size_t) index] = value;
    uiDesc_->port_event(uiHandle_, (uint32_t) index, sizeof(float), 0, &value);
  }

  std::vector<detail::Lv2Preset> presets_;
  int presetAt_ = -1; // the one loadPreset() gave it: no plugin says
  /** One property from the state: extension.
   *
   *  A control port is a float and nothing else. Everything a plugin knows
   *  beyond its knobs -- which sample a sampler loaded, which impulse a
   *  reverb read -- travels through this extension as typed key/value pairs,
   *  and a host that saved only the ports would restore a session with the
   *  knobs right and the sound wrong. */
  struct StateProperty {
    LV2_URID key = 0;
    LV2_URID type = 0;
    std::vector<uint8_t> value;
  };
  /** A state:state of the bundle's, in the plugin's own types. */
  struct BundleState {
    std::vector<StateProperty> properties;
    bool unreadable = false; // there is something in it this host has no value for
  };
  std::vector<BundleState> presetState_; // one for each preset

  /** [main-thread, at load] The state:state of `subject`: the plugin's own, or
   *  a preset's. Each value as the type its literal has, the way sratom reads
   *  them for every lilv host; and as the one the plugin declared for it where
   *  that is another number, since 0 is a fair way to write a float. */
  BundleState readBundleState(const detail::TripleIndex& index, const std::string& subject) {
    const std::string xsd = "http://www.w3.org/2001/XMLSchema#";
    const std::string folder = bundleFolder();
    BundleState out;
    for (const std::string& node : index.objects(subject, LV2_STATE_PREFIX "state")) {
      for (size_t at : index.about(node)) {
        const turtle::Triple& t = index.at(at);
        StateProperty p;
        p.key = mapUri(this, t.predicate.c_str());
        const char* type = nullptr;
        const auto bytes = [&p](const void* from, size_t size) {
          p.value.assign(static_cast<const uint8_t*>(from), static_cast<const uint8_t*>(from) + size);
        };
        const auto text = [&](const char* kind, const std::string& value) {
          type = kind;
          bytes(value.c_str(), value.size() + 1);
        };
        double number = 0.0;
        const bool numeric = t.objectIsLiteral && !t.object.empty() &&
                             numtext::parse(t.object.c_str(), t.object.size(), &number) == t.object.size() &&
                             std::isfinite(number);
        if (!t.objectIsLiteral) {
          if (t.object.compare(0, folder.size(), folder) == 0) {
            text(LV2_ATOM__Path, detail::bundleFile(desc_.path, t.object)); // <kick.wav>, beside the TTL
          } else if (t.object.compare(0, 2, "_:") != 0 && t.object.compare(0, 5, "file:") != 0) {
            const LV2_URID id = mapUri(this, t.object.c_str());
            type = LV2_ATOM__URID;
            bytes(&id, sizeof(id));
          }
        } else if (t.datatype == LV2_ATOM__Path) {
          text(LV2_ATOM__Path, wholePath(t.object));
        } else if (t.datatype.empty() || t.datatype == xsd + "string" || t.datatype == LV2_ATOM__String) {
          text(LV2_ATOM__String, t.object);
        } else if (t.datatype == xsd + "boolean") {
          const int32_t v = t.object == "true" || t.object == "1";
          type = LV2_ATOM__Bool;
          bytes(&v, sizeof(v));
          number = v;
        } else if (t.datatype == xsd + "base64Binary") {
          if (decodeBase64(t.object, p.value)) type = LV2_ATOM__Chunk;
        } else if (numeric && t.datatype == xsd + "long") {
          const int64_t v = (int64_t) std::strtoll(t.object.c_str(), nullptr, 10);
          type = LV2_ATOM__Long;
          bytes(&v, sizeof(v));
        } else if (numeric && (t.datatype == xsd + "int" || t.datatype == xsd + "integer")) {
          const int32_t v = (int32_t) (std::max)(-2147483647.0, (std::min)(2147483647.0, number));
          type = LV2_ATOM__Int;
          bytes(&v, sizeof(v));
        } else if (numeric && (t.datatype == xsd + "float" || t.datatype == xsd + "decimal")) {
          const float v = (float) number;
          type = LV2_ATOM__Float;
          bytes(&v, sizeof(v));
        } else if (numeric && t.datatype == xsd + "double") {
          type = LV2_ATOM__Double;
          bytes(&number, sizeof(number));
        }
        if (!type) {
          out.unreadable = true;
          continue;
        }
        p.type = mapUri(this, type);
        for (const Property& known : properties_) {
          if (known.key != p.key || known.atomType == p.type) continue;
          HostedPropertyValue v;
          const bool wantsText = known.info.type >= HostedProperty::Type::kText;
          const bool isNumber = p.type == patch_.boolean || p.type == patch_.integer || p.type == patch_.longer ||
                                p.type == patch_.single || p.type == patch_.twice;
          if (wantsText == isNumber || !readAtomBody(p.type, p.value.data(), p.value.size(), v)) continue;
          p.type = known.atomType;
          atomBody(known, v, p.value);
        }
        out.properties.push_back(std::move(p));
      }
    }
    return out;
  }
  std::string bundleFolder() const {
    std::string folder = desc_.path;
    if (folder.empty() || (folder.back() != '/' && folder.back() != '\\')) folder += '/';
    return folder;
  }
  /** A path in a state as one that can be opened: beside the bundle's files,
   *  if it does not say where from. */
  std::string wholePath(const std::string& path) const {
    const bool whole = path.empty() || path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':');
    return whole ? path : bundleFolder() + path;
  }
  static bool decodeBase64(const std::string& text, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t held = 0;
    int bits = 0;
    bool ended = false;
    for (const char c : text) {
      if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
      if (c == '=') {
        ended = true;
        continue;
      }
      const int v = c >= 'A' && c <= 'Z'   ? c - 'A'
                    : c >= 'a' && c <= 'z' ? c - 'a' + 26
                    : c >= '0' && c <= '9' ? c - '0' + 52
                    : c == '+'             ? 62
                    : c == '/'             ? 63
                                           : -1;
      if (v < 0 || ended) return false;
      held = (held << 6) | (uint32_t) v;
      if ((bits += 6) >= 8) {
        bits -= 8;
        out.push_back((uint8_t) (held >> bits));
      }
    }
    return true;
  }
  /** [main-thread] A session's state, which is the whole of it, or a preset's,
   *  which goes over what there is. Into the instance, or kept for the one
   *  prepare() makes. */
  void applyState(std::vector<StateProperty> state, bool whole) {
    // Shown at once, also by a plugin that is not running to be asked.
    hearProperties();
    for (const StateProperty& p : state) noteProperty(p.key, p.type, p.value.size(), p.value.data());
    // What was set before this and not heard yet has been overruled, but for
    // what a preset does not speak of.
    std::vector<size_t> still;
    for (size_t i = 0; i < properties_.size() && !propertyIn_.empty() && !whole; ++i) {
      const auto spoken = [&](const StateProperty& p) { return p.key == properties_[i].key; };
      if (properties_[i].waiting && std::none_of(state.begin(), state.end(), spoken)) still.push_back(i);
    }
    if (handle_) {
      heldState_.clear();
      // With the instance to itself: the audio thread may be running it.
      const LV2_State_Interface* iface = stateInterface();
      if (iface && iface->restore) restoreAlone(iface, &state, /*overSettings=*/true);
    } else {
      // No instance until prepare(), which restores this into the one it makes.
      if (whole) heldState_.clear();
      for (StateProperty& p : state) {
        const auto held = std::find_if(heldState_.begin(), heldState_.end(),
                                       [&](const StateProperty& h) { return h.key == p.key; });
        if (held != heldState_.end()) *held = std::move(p);
        else heldState_.push_back(std::move(p));
      }
      propertyIn_.clear();
    }
    for (size_t i : still) setPropertyValue((int) i, HostedPropertyValue(properties_[i].value));
    if (handle_) askProperties();
  }
  std::vector<ParamEdit> edits_;
  std::string uiUri_, uiBinary_;
  detail::LibHandle uiLib_ = nullptr;
  const detail::HostLv2UiDescriptor* uiDesc_ = nullptr;
  const detail::HostLv2UiIdle* uiIdle_ = nullptr;
  /** ui:resize as a feature: the size the interface last asked for. */
  detail::HostLv2UiResize uiResizeRequest_{};
  detail::HostLv2UiResize uiSizeTaken_{}; ///< Of the same shape, and only heard.
  uint32_t uiRequestedWidth_ = 0, uiRequestedHeight_ = 0;
  detail::HostLv2UiPortMap uiPortMap_{};
  detail::HostLv2UiTouch uiTouch_{};
  std::vector<uint32_t> uiHeld_; ///< The ports the user has hold of in the interface.
  double editorScale_ = 0.0; ///< What setEditorScale() was given, 0 for nothing.
  float uiScale_ = 0.0f;     ///< What the interface was, which reads it here.
  /** A size, with the one it opened at and the scale both are at. */
  struct UiSize {
    uint32_t width = 0, height = 0, openedWidth = 0, openedHeight = 0;
    float scale = 0.0f;
  };
  UiSize uiOpened_, uiClosed_;
  static int uiAsksForSize(void* handle, int width, int height) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    if (!self || width <= 0 || height <= 0) return 1;
    self->uiRequestedWidth_ = (uint32_t) width;
    self->uiRequestedHeight_ = (uint32_t) height;
#if defined(_WIN32)
    if (self->uiWidget_)
      SetWindowPos((HWND) self->uiWidget_, nullptr, 0, 0, width, height,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
    return 0;
  }
  /** The size an interface of this SDK's has taken: its window is that already. */
  static int uiTookSize(void* handle, int width, int height) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    if (!self || width <= 0 || height <= 0) return 1;
    self->uiRequestedWidth_ = (uint32_t) width;
    self->uiRequestedHeight_ = (uint32_t) height;
    return 0;
  }
  void* uiHandle_ = nullptr;
  void* uiWidget_ = nullptr;
  std::vector<float> uiEchoed_;
  /** Which control ports are outputs, and each one's value as the last
   *  block left it -- copied after run() on the audio thread, read by the
   *  interface's main thread. Sized at load, so process() allocates nothing. */
  std::vector<char> outputControl_;
  std::unique_ptr<std::atomic<float>[]> reported_;
  /** [audio-thread] After run(): every output control into its copy. */
  void publishOutputs() {
    for (size_t i = 0; i < outputControl_.size(); ++i)
      if (outputControl_[i]) reported_[i].store(controls_[i], std::memory_order_relaxed);
  }
  /** And the other way: every INPUT control as any thread last set it --
   *  a parameter, the bypass, a preset, the interface -- copied into the
   *  port by the audio thread before run(), when something moved. The ports
   *  are the plugin's to read during run(), and nobody else writes them. */
  std::unique_ptr<std::atomic<float>[]> wanted_;
  std::atomic<bool> wantedMoved_{false};
  /** [any thread] Input control `port` to `value`, from the next block. */
  void want(size_t port, float value) {
    asked_[port] = value;
    wanted_[port].store(value, std::memory_order_relaxed);
    wantedMoved_.store(true, std::memory_order_release);
  }
  /** [main-thread] Is this port's range still the one worked out for a rate
   *  nobody has asked for yet? Then it is held against no value: a session at
   *  96 kHz, restored before prepare(), had its filter cut down to what 48
   *  allows, and it stayed there. */
  bool provisional(size_t port) const {
    return !handle_ && port < ports_.size() && ports_[port].ofRate;
  }
  /** [main-thread, no instance] The ranges that follow the rate, at this one,
   *  and the values inside them. One nobody set is at its default, which may
   *  follow the rate as well. */
  void rangesFor(double rate) {
    if (!(rate > 0.0)) return;
    for (detail::Lv2Port& port : ports_) {
      if (!port.ofRate || !port.isControl) continue;
      if (port.isInput) { // automation moved it since: that is what it was last asked to be
        float& last = asked_[(size_t) port.index];
        const float then = last == last ? (std::max)(port.minValue, (std::min)(port.maxValue, last))
                                        : port.defaultValue;
        const float now = wanted_[(size_t) port.index].load(std::memory_order_relaxed);
        if (now != then) last = now;
      }
      port.resolveRange(rate);
      const int at = paramIndex_.find((uint32_t) port.index);
      if (at >= 0) {
        HostedParam& p = params_[(size_t) at];
        infoChanged_ = infoChanged_ || p.minValue != port.minValue || p.maxValue != port.maxValue;
        p.minValue = port.minValue;
        p.maxValue = port.maxValue;
        p.defaultValue = port.defaultValue;
      }
      if (!port.isInput) continue;
      const float asked = asked_[(size_t) port.index];
      const float value = asked == asked ? (std::max)(port.minValue, (std::min)(port.maxValue, asked))
                                         : port.defaultValue;
      controls_[(size_t) port.index] = value;
      wanted_[(size_t) port.index].store(value, std::memory_order_relaxed);
    }
  }
  /** What each port was last asked to be, before any rate cut it down, or NaN
   *  for one left at its default. [main-thread] */
  std::vector<float> asked_;
  bool infoChanged_ = false;

  /** [audio-thread, or main-thread with audio stopped] What want() set, into
   *  the ports. */
  void takeWanted() {
    if (!wantedMoved_.exchange(false, std::memory_order_acquire)) return;
    for (size_t i = 0; i < outputControl_.size(); ++i)
      if (!outputControl_[i]) controls_[i] = wanted_[i].load(std::memory_order_relaxed);
  }

  // ── Atoms between the plugin and its interface ──────────────────────────
  //
  // An interface that talks in atoms writes them through write_function as
  // atom:eventTransfer -- one atom, which the host delivers to the plugin as
  // one event on the atom input it names -- and hears the plugin's atom
  // outputs through port_event the same way, an atom per event. It is the
  // only channel there is for anything that is not one float: which file a
  // sampler holds, a plugin's state, which keys are down. This host dropped
  // the writes and forwarded nothing, so every such interface sat blank --
  // the SDK's own LV2 editor among them. Each direction is a bounded ring,
  // the audio thread's end lock-free and allocation-free.

  /** [ui-thread] An atom the interface wrote, queued for the next block.
   *  eventTransfer only, to an atom input, and only whole: an atom claiming
   *  more than the buffer that carries it is refused. */
  void uiWriteAtom(uint32_t port, uint32_t bufferSize, uint32_t format, const void* buffer) {
    if (!buffer || uridEventTransfer_ == 0 || format != uridEventTransfer_) return;
    if (bufferSize < sizeof(LV2_Atom)) return;
    const auto* atom = static_cast<const LV2_Atom*>(buffer);
    if (atom->size > bufferSize - sizeof(LV2_Atom)) return;
    bool atomInput = false;
    for (const detail::Lv2Port& p : ports_)
      if (p.index == (int) port && p.isAtom && p.isInput) atomInput = true;
    if (!atomInput) return;
    hearPatch(atom); // a file chosen in the plugin's own window
    if (!fromUi_.push(port, buffer, (uint32_t) (sizeof(LV2_Atom) + atom->size)))
      droppedFromUi_.fetch_add(1, std::memory_order_relaxed);
  }

  /** [audio-thread] What the interface wrote since the last block, each as
   *  an event at the block's first frame on the atom input it named, ahead
   *  of any MIDI, so every sequence stays in time order. One that does not
   *  fit in this block's buffer waits for the next, and everything after it
   *  with it, so nothing overtakes; one no buffer could hold is dropped and
   *  counted. */
  void deliverFromUi() {
    if (uiRings_.load(std::memory_order_acquire)) deliverAtoms(fromUi_); // an interface was opened
    if (!properties_.empty()) deliverAtoms(propertyIn_);
  }
  void deliverAtoms(detail::AtomRing& from) {
    uint32_t port = 0, size = 0;
    while (from.peek(port, size)) {
      uint8_t* buffer = nullptr;
      for (const AtomSlot& slot : atomSlots_)
        if (slot.input && slot.port == (int) port) buffer = atomStorage_.data() + slot.offset;
      // The frame number, then the atom as written, padded to 8.
      const uint64_t need = sizeof(int64_t) + (((uint64_t) size + 7u) & ~(uint64_t) 7u);
      const size_t room = buffer ? atomRoom(buffer) : 0;
      if (sizeof(LV2_Atom_Sequence) + need > room) {
        from.skip();
        droppedFromUi_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(buffer);
      if (sizeof(LV2_Atom) + seq->atom.size + need > room) break;
      auto* ev = reinterpret_cast<LV2_Atom_Event*>(reinterpret_cast<uint8_t*>(&seq->body) +
                                                   seq->atom.size);
      ev->time.frames = 0;
      from.take(&ev->body);
      seq->atom.size += (uint32_t) need;
    }
  }

  /** [audio-thread] Every event the plugin wrote to one atom output, as far
   *  as it wrote and no further. The sequence is the PLUGIN's: an output it
   *  left alone is still the atom:Chunk primeAtomPorts() put there, its
   *  bytes a block gone by, which were read again as new; and a size or an
   *  event running past the buffer the host gave was walked as given, off
   *  the end of it. Counted in 64 bits, so no event size can wrap the walk
   *  back to its start. */
  template <typename Fn>
  void forEachOutputEvent(const uint8_t* buffer, Fn&& fn) const {
    const auto* seq = reinterpret_cast<const LV2_Atom_Sequence*>(buffer);
    const uint64_t capacity = atomRoom(buffer) - sizeof(LV2_Atom);
    if (seq->atom.type != uridSequence_ || seq->atom.size > capacity) return;
    const uint64_t size = seq->atom.size;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(&seq->body);
    uint64_t offset = sizeof(LV2_Atom_Sequence_Body);
    while (offset + sizeof(LV2_Atom_Event) <= size) {
      const auto* ev = reinterpret_cast<const LV2_Atom_Event*>(base + offset);
      const uint64_t body = ev->body.size;
      if (offset + sizeof(LV2_Atom_Event) + body > size) break;
      fn(ev);
      offset += sizeof(LV2_Atom_Event) + ((body + 7u) & ~(uint64_t) 7u);
    }
  }

  /** [audio-thread] After run(): a state:StateChanged on any of the atom
   *  outputs, which is where LV2 has a plugin say so. */
  void hearStateChanged() {
    for (const AtomSlot& slot : atomSlots_) {
      if (slot.input) continue;
      forEachOutputEvent(atomStorage_.data() + slot.offset, [&](const LV2_Atom_Event* ev) {
        LV2_Atom_Object_Body object;
        if (ev->body.type != time_.object || ev->body.size < sizeof(object)) return;
        std::memcpy(&object, reinterpret_cast<const uint8_t*>(ev) + sizeof(LV2_Atom_Event), sizeof(object));
        if (object.otype == uridStateChanged_) stateDirty_.store(true, std::memory_order_release);
      });
    }
  }

  // ── The settings that are no port (HostedProperty) ─────────────────────

  struct Property {
    HostedProperty info;
    LV2_URID key = 0, atomType = 0;
    HostedPropertyValue value;
    bool waiting = false; // set, and maybe not heard yet
    bool changed = false; // for drainPropertyChanges()
  };
  /** The URIDs of the messages, mapped at load. */
  struct PatchUrids {
    LV2_URID object = 0, get = 0, put = 0, set = 0, property = 0, value = 0, body = 0;
    LV2_URID urid = 0, uri = 0, path = 0, string = 0;
    LV2_URID boolean = 0, integer = 0, longer = 0, single = 0, twice = 0;
  };
  std::vector<Property> properties_; // the list is made at load, the values are the main thread's
  PatchUrids patch_;
  int patchPort_ = -1;
  /** Messages to the plugin and from it, each with one end on the audio
   *  thread. Made at load, for a plugin that has settings. */
  detail::AtomRing propertyIn_, propertyOut_;
  /** An answer found no room: they are all asked for again. */
  std::atomic<bool> propertyMissed_{false};
  std::vector<uint64_t> propertyScratch_; // of whole words: an atom is aligned to 8

  /** [main-thread, at load] What the bundle says of its settings. */
  void readProperties(const detail::TripleIndex& index) {
    const std::string lv2 = "http://lv2plug.in/ns/lv2core#", patch = "http://lv2plug.in/ns/ext/patch#";
    const std::string rdfs = "http://www.w3.org/2000/01/rdf-schema#", atom = LV2_ATOM_PREFIX;
    // The port they travel by: one that says it takes them, the plugin's
    // control port before another; else that port, if it says nothing.
    int control = -1, any = -1;
    for (const detail::Lv2Port& p : ports_) {
      if (!p.isAtom || !p.isInput || (p.declaresSupport && !p.supportsPatch)) continue;
      if (p.designation == lv2 + "control" && (control < 0 || p.supportsPatch)) control = p.index;
      if (p.supportsPatch && any < 0) any = p.index;
    }
    patchPort_ = control >= 0 ? control : any;
    if (patchPort_ < 0) return;
    using Type = HostedProperty::Type;
    const struct {
      const char* range;
      Type type;
    } kinds[] = {{"Bool", Type::kBool},     {"Int", Type::kInt},     {"Long", Type::kLong},
                 {"Float", Type::kFloat},   {"Double", Type::kDouble}, {"String", Type::kText},
                 {"Path", Type::kPath},     {"URI", Type::kUri},     {"URID", Type::kUri}};
    std::set<std::string> seen;
    for (const bool writable : {true, false}) {
      for (const std::string& uri : index.objects(desc_.id, patch + (writable ? "writable" : "readable"))) {
        if (!seen.insert(uri).second) continue; // writable first: one in both lists can be set
        Property p;
        std::string kind;
        for (const std::string& range : index.objects(uri, rdfs + "range"))
          for (const auto& k : kinds)
            if (kind.empty() && range == atom + k.range) {
              kind = range;
              p.info.type = k.type;
            }
        if (kind.empty()) {
          // LV2's own list of parameters is not in the bundle, and is of
          // floats but for a few. Any other type is one nobody here can write.
          if (uri.rfind("http://lv2plug.in/ns/ext/parameters#", 0) != 0) continue;
          kind = LV2_ATOM__Float;
        }
        p.info.uri = uri;
        p.info.name = index.object(uri, rdfs + "label");
        if (p.info.name.empty()) p.info.name = index.object(uri, lv2 + "name");
        if (p.info.name.empty()) p.info.name = uri.substr(uri.find_last_of("#/:") + 1);
        p.info.description = index.object(uri, rdfs + "comment");
        p.info.readOnly = !writable;
        const std::string low = index.object(uri, lv2 + "minimum"), high = index.object(uri, lv2 + "maximum");
        const auto bound = [](const std::string& text, double* to) {
          return !text.empty() && numtext::parse(text.c_str(), text.size(), to) == text.size() && std::isfinite(*to);
        };
        p.info.hasMin = bound(low, &p.info.minValue);
        p.info.hasMax = bound(high, &p.info.maxValue);
        if (p.info.hasMin && p.info.hasMax && p.info.minValue > p.info.maxValue)
          p.info.hasMin = p.info.hasMax = false;
        p.key = mapUri(this, uri.c_str());
        p.atomType = mapUri(this, kind.c_str());
        properties_.push_back(std::move(p));
      }
    }
    if (properties_.empty()) return;
    patch_.object = mapUri(this, LV2_ATOM__Object);
    patch_.get = mapUri(this, (patch + "Get").c_str());
    patch_.put = mapUri(this, (patch + "Put").c_str());
    patch_.set = mapUri(this, (patch + "Set").c_str());
    patch_.property = mapUri(this, (patch + "property").c_str());
    patch_.value = mapUri(this, (patch + "value").c_str());
    patch_.body = mapUri(this, (patch + "body").c_str());
    patch_.urid = mapUri(this, LV2_ATOM__URID);
    patch_.uri = mapUri(this, LV2_ATOM__URI);
    patch_.path = mapUri(this, LV2_ATOM__Path);
    patch_.string = mapUri(this, LV2_ATOM__String);
    patch_.boolean = mapUri(this, LV2_ATOM__Bool);
    patch_.integer = mapUri(this, LV2_ATOM__Int);
    patch_.longer = mapUri(this, LV2_ATOM__Long);
    patch_.single = mapUri(this, LV2_ATOM__Float);
    patch_.twice = mapUri(this, LV2_ATOM__Double);
    propertyIn_.allocate((size_t) 1 << 16);
    propertyOut_.allocate((size_t) 1 << 16);
  }

  /** A value as the body of the atom the plugin declared, and back. */
  void atomBody(const Property& p, const HostedPropertyValue& v, std::vector<uint8_t>& out) {
    const auto put = [&out](const auto& x) {
      const auto* at = reinterpret_cast<const uint8_t*>(&x);
      out.assign(at, at + sizeof(x));
    };
    const auto whole = [&v](double limit) { return (std::max)(-limit, (std::min)(limit, std::nearbyint(v.number))); };
    switch (p.info.type) {
      case HostedProperty::Type::kBool: put((int32_t) (v.number != 0.0)); break;
      case HostedProperty::Type::kInt: put((int32_t) whole(2147483647.0)); break;
      case HostedProperty::Type::kLong: put((int64_t) whole(9007199254740992.0)); break;
      case HostedProperty::Type::kFloat: put((float) v.number); break;
      case HostedProperty::Type::kDouble: put(v.number); break;
      default:
        if (p.atomType == patch_.urid) {
          put(mapUri(this, v.text.c_str()));
        } else {
          out.assign(v.text.begin(), v.text.end());
          out.push_back(0); // its size counts the end of the string
        }
    }
  }
  bool readAtomBody(LV2_URID type, const void* data, size_t size, HostedPropertyValue& v) const {
    HostedPropertyValue read;
    const auto number = [&](auto x) {
      if (size < sizeof(x)) return false;
      std::memcpy(&x, data, sizeof(x));
      read.number = (double) x;
      return read.number == read.number;
    };
    bool ok = false;
    if (type == patch_.boolean || type == patch_.integer) ok = number(int32_t());
    else if (type == patch_.longer) ok = number(int64_t());
    else if (type == patch_.single) ok = number(float());
    else if (type == patch_.twice) ok = number(double());
    else if (type == patch_.urid) {
      uint32_t id = 0;
      if (size >= sizeof(id)) {
        std::memcpy(&id, data, sizeof(id));
        read.text = uriFor(id);
        ok = !read.text.empty();
      }
    } else if (type == patch_.string || type == patch_.path || type == patch_.uri) {
      const char* text = static_cast<const char*>(data);
      size_t length = 0;
      while (length < size && text[length] != '\0') ++length;
      if (length > 0) read.text.assign(text, length);
      ok = true;
    }
    if (ok) v = std::move(read);
    return ok;
  }

  /** [main-thread] A patch:Set of `key`, or with no key a patch:Get of all
   *  there is, into the queue for the next block. */
  bool tellProperty(LV2_URID kind, LV2_URID key, LV2_URID type, const std::vector<uint8_t>& value) {
    const auto words = [](size_t bytes) { return (bytes + 7u) / 8u; };
    LV2_Atom_Object message{};
    LV2_Atom_Property_Body which{}, what{};
    message.atom.type = patch_.object;
    message.body.otype = kind;
    which.key = patch_.property;
    which.value.size = sizeof(LV2_URID);
    which.value.type = patch_.urid;
    what.key = patch_.value;
    what.value.size = (uint32_t) value.size();
    what.value.type = type;
    size_t total = sizeof(message);
    if (key) total += sizeof(which) + 8 + sizeof(what) + words(value.size()) * 8;
    std::vector<uint64_t> bytes(words(total), 0);
    message.atom.size = (uint32_t) (total - sizeof(LV2_Atom));
    auto* at = reinterpret_cast<uint8_t*>(bytes.data());
    std::memcpy(at, &message, sizeof(message));
    if (key) {
      at += sizeof(message);
      std::memcpy(at, &which, sizeof(which));
      std::memcpy(at + sizeof(which), &key, sizeof(key));
      at += sizeof(which) + 8;
      std::memcpy(at, &what, sizeof(what));
      if (!value.empty()) std::memcpy(at + sizeof(what), value.data(), value.size());
    }
    return propertyIn_.push((uint32_t) patchPort_, bytes.data(), (uint32_t) total);
  }
  void askProperties() {
    if (!properties_.empty()) tellProperty(patch_.get, 0, 0, {});
  }

  /** [main-thread] The plugin's word, or its window's, on one of them. */
  void noteProperty(LV2_URID key, LV2_URID type, size_t size, const void* data) {
    for (Property& p : properties_) {
      if (p.key != key) continue;
      HostedPropertyValue v;
      if (!readAtomBody(type, data, size, v)) return;
      const bool isText = p.info.type >= HostedProperty::Type::kText;
      if (isText ? v.text == p.value.text : v.number == p.value.number) return;
      p.value = std::move(v);
      p.changed = true;
      return;
    }
  }
  /** [main-thread] A patch:Set or a patch:Put, whole and aligned to 8. */
  void hearPatch(const LV2_Atom* atom) {
    if (properties_.empty() || atom->type != patch_.object || atom->size < sizeof(LV2_Atom_Object_Body)) return;
    const LV2_URID kind = reinterpret_cast<const LV2_Atom_Object*>(atom)->body.otype;
    if (kind == patch_.set) {
      LV2_URID key = 0;
      const LV2_Atom* value = nullptr;
      ::sonore::lv2::forEachAtomProperty(atom, [&](const LV2_Atom_Property_Body* p) {
        if (p->key == patch_.property && p->value.type == patch_.urid && p->value.size >= sizeof(key))
          std::memcpy(&key, p + 1, sizeof(key));
        if (p->key == patch_.value) value = &p->value;
      });
      if (key && value) noteProperty(key, value->type, value->size, value + 1);
    } else if (kind == patch_.put) {
      ::sonore::lv2::forEachAtomProperty(atom, [&](const LV2_Atom_Property_Body* p) {
        if (p->key != patch_.body || p->value.type != patch_.object) return;
        ::sonore::lv2::forEachAtomProperty(&p->value, [&](const LV2_Atom_Property_Body* q) {
          noteProperty(q->key, q->value.type, q->value.size, q + 1);
        });
      });
    }
  }
  /** [main-thread] All the plugin has said by now. */
  void hearProperties() {
    if (properties_.empty()) return;
    uint32_t port = 0, size = 0;
    while (propertyOut_.peek(port, size)) {
      propertyScratch_.resize((std::max)(propertyScratch_.size(), ((size_t) size + 7u) / 8u));
      propertyOut_.take(propertyScratch_.data());
      if (size >= sizeof(LV2_Atom)) hearPatch(reinterpret_cast<const LV2_Atom*>(propertyScratch_.data()));
    }
    if (propertyMissed_.exchange(false, std::memory_order_acq_rel)) askProperties();
  }
  /** [audio-thread] After run(): what the plugin said of its settings, on any
   *  atom output, kept for the main thread. */
  void keepProperties() {
    if (properties_.empty()) return;
    for (const AtomSlot& slot : atomSlots_) {
      if (slot.input) continue;
      forEachOutputEvent(atomStorage_.data() + slot.offset, [&](const LV2_Atom_Event* ev) {
        LV2_Atom_Object_Body object;
        if (ev->body.type != patch_.object || ev->body.size < sizeof(object)) return;
        std::memcpy(&object, reinterpret_cast<const uint8_t*>(ev) + sizeof(LV2_Atom_Event), sizeof(object));
        if (object.otype != patch_.set && object.otype != patch_.put) return;
        if (!propertyOut_.push((uint32_t) slot.port, &ev->body, (uint32_t) (sizeof(LV2_Atom) + ev->body.size)))
          propertyMissed_.store(true, std::memory_order_release);
      });
    }
  }

  /** [audio-thread] After run(), while an interface listens: every event
   *  on every atom output, copied out of the block for it -- except the
   *  MIDI on the MIDI output, which is producedMidi()'s. A full queue drops
   *  and counts rather than wait. */
  void forwardToUi() {
    if (!uiListening_.load(std::memory_order_acquire)) return;
    for (const AtomSlot& slot : atomSlots_) {
      if (slot.input) continue;
      const bool midiPort = slot.port == atomOutPort_;
      forEachOutputEvent(atomStorage_.data() + slot.offset, [&](const LV2_Atom_Event* ev) {
        if (midiPort && ev->body.type == uridMidiEvent_) return;
        if (!toUi_.push((uint32_t) slot.port, &ev->body,
                        (uint32_t) (sizeof(LV2_Atom) + ev->body.size)))
          droppedToUi_.fetch_add(1, std::memory_order_relaxed);
      });
    }
  }

  /** [main-thread] What the plugin sent since the last tick, to the open
   *  interface's port_event, an atom per event as eventTransfer has it. */
  void deliverToUi() {
    uint32_t port = 0, size = 0;
    while (toUi_.peek(port, size)) {
      if (uiScratch_.size() < size) uiScratch_.resize(size);
      toUi_.take(uiScratch_.data());
      if (uiHandle_ && uiDesc_ && uiDesc_->port_event)
        uiDesc_->port_event(uiHandle_, port, size, uridEventTransfer_, uiScratch_.data());
    }
  }

  detail::AtomRing fromUi_, toUi_;
  /** The two above are made: raised once, by the first openEditor(), and
   *  never lowered. */
  std::atomic<bool> uiRings_{false};
  /** True while an interface is open: the audio thread copies for it. */
  std::atomic<bool> uiListening_{false};
  std::atomic<uint64_t> droppedFromUi_{0}, droppedToUi_{0};
  /** Where one atom on its way to the interface is put together. */
  std::vector<uint8_t> uiScratch_;
  LV2_URID uridEventTransfer_ = 0;
  LV2_URID uridStateChanged_ = 0;
  /** state:StateChanged since takeStateDirty() last asked. */
  std::atomic<bool> stateDirty_{false};
  LV2_URID_Unmap unmap_{};

  void unload() {
    release();
    // The interface reads the ports this object owns, so it goes first.
    closeEditor();
    stopWorker(); // it calls into the instance
    if (handle_ && descriptor_ && descriptor_->cleanup) descriptor_->cleanup(handle_);
    handle_ = nullptr;
    descriptor_ = nullptr;
    if (lib_) detail::closeLib(lib_);
    lib_ = nullptr;
  }

  /** The URI behind a URID, so a saved blob survives being reopened.
   *
   *  URIDs are only required to be stable within ONE host's lifetime, so
   *  writing the numbers into a file would produce state that restores as
   *  something else next time. The URI strings go in the blob and are mapped
   *  again on the way back. */
  std::string uriFor(LV2_URID id) const {
    std::lock_guard<std::mutex> lock(uridLock_);
    for (const auto& entry : urids_)
      if (entry.second == id) return entry.first;
    return std::string();
  }

  static LV2_State_Status storeProperty(LV2_State_Handle handle, uint32_t key, const void* value,
                                        size_t size, uint32_t type, uint32_t flags) {
    auto* properties = static_cast<std::vector<StateProperty>*>(handle);
    if (!properties || !value || size == 0) return LV2_STATE_ERR_UNKNOWN;
    // POD only. A plugin may ask to store something that is only valid while
    // it is running; taking a copy of that and writing it to a file would
    // restore a pointer into a process that no longer exists.
    if ((flags & LV2_STATE_IS_POD) == 0) return LV2_STATE_ERR_BAD_FLAGS;
    StateProperty p;
    p.key = key;
    p.type = type;
    const auto* bytes = static_cast<const uint8_t*>(value);
    p.value.assign(bytes, bytes + size);
    properties->push_back(std::move(p));
    return LV2_STATE_SUCCESS;
  }

  static const void* retrieveProperty(LV2_State_Handle handle, uint32_t key, size_t* size,
                                      uint32_t* type, uint32_t* flags) {
    auto* properties = static_cast<std::vector<StateProperty>*>(handle);
    if (!properties) return nullptr;
    for (const StateProperty& p : *properties) {
      if (p.key != key) continue;
      if (size) *size = p.value.size();
      if (type) *type = p.type;
      if (flags) *flags = LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE;
      return p.value.data();
    }
    return nullptr;
  }

  /** state:mapPath. A plugin "MUST map all paths stored in its state" through
   *  it, and one with a file in there -- a sampler, a convolver -- saves
   *  nothing in a host that has none: LV2's own example sampler answers
   *  LV2_STATE_ERR_NO_FEATURE, to save() and to restore(). The state of this
   *  host stays on the machine, as those of the other formats, so what a file
   *  is called in it is where it is. From malloc(): a plugin from before
   *  state:freePath calls free(). */
  static char* copyOfPath(const std::string& path) {
    auto* copy = static_cast<char*>(std::malloc(path.size() + 1));
    if (copy) std::memcpy(copy, path.c_str(), path.size() + 1);
    return copy;
  }
  static char* abstractPath(LV2_State_Map_Path_Handle, const char* path) {
    return path ? copyOfPath(path) : nullptr;
  }
  static char* absolutePath(LV2_State_Map_Path_Handle handle, const char* path) {
    return path ? copyOfPath(static_cast<Lv2Plugin*>(handle)->wholePath(path)) : nullptr;
  }
  static void freePath(LV2_State_Free_Path_Handle, char* path) { std::free(path); }

  const LV2_State_Interface* stateInterface() const {
    if (!descriptor_ || !descriptor_->extension_data) return nullptr;
    return static_cast<const LV2_State_Interface*>(
        descriptor_->extension_data(LV2_STATE__interface));
  }

  /** The URID map every LV2 plugin asks for. A plain string table: ids are
   *  only required to be stable within one host's lifetime. */
  static LV2_URID mapUri(LV2_URID_Map_Handle handle, const char* uri) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    if (!uri) return 0;
    // Locked: a plugin may map from its worker or its UI while another
    // thread maps too, as jalv allows for. Four threads mapping at once
    // got over a thousand inconsistent ids from the bare map, and sometimes
    // a crash. Not real-time safe, which the spec says it need not be:
    // plugins cache the ids they need on the audio thread.
    std::lock_guard<std::mutex> lock(self->uridLock_);
    auto found = self->urids_.find(uri);
    if (found != self->urids_.end()) return found->second;
    const LV2_URID id = (LV2_URID) (self->urids_.size() + 1);
    self->urids_[uri] = id;
    return id;
  }
  /** The other way, for an interface that asks for urid:unmap. The string
   *  is the map's own key, which stays where it is for the object's life. */
  static const char* unmapUri(LV2_URID_Unmap_Handle handle, LV2_URID id) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    std::lock_guard<std::mutex> lock(self->uridLock_);
    for (const auto& entry : self->urids_)
      if (entry.second == id) return entry.first.c_str();
    return nullptr;
  }

  detail::LibHandle lib_ = nullptr;
  const LV2_Descriptor* descriptor_ = nullptr;
  LV2_Handle handle_ = nullptr;
  PluginDescription desc_;
  std::vector<HostedParam> params_;
  size_t settable_ = 0; // of params_, the first so many: the rest are meters
  bool settableSymbols(std::vector<std::string>* out) const;
  static constexpr char kStateSymbols[] = "SYMB"; // ahead of the names in a saved state
  static constexpr char kStateBypass[] = "BYPS";  // and of the bypass, after them
  static constexpr char kStateIds[] = "URID";     // and of what the ids in the values are of
  detail::ParamIdIndex paramIndex_;
  std::vector<detail::Lv2Port> ports_;
  std::map<std::string, LV2_URID> urids_;
  mutable std::mutex uridLock_;

  std::vector<float> controls_;
  std::vector<int> audioIn_, audioOut_;
  size_t mainOuts_ = 0; // how many of the outputs are the caller's
  /** Audio ports beyond the main channels, which this host does not route. */
  std::vector<float> spareIn_, spareOut_;
  std::vector<float> cvIn_, cvOut_, unknownPort_;
  int latencyPort_ = -1, atomInPort_ = -1, atomOutPort_ = -1, enabledPort_ = -1;
  int freewheelPort_ = -1;

  std::vector<float> storage_;
  std::vector<float*> inPtrs_, outPtrs_;
  /** A buffer for EVERY atom port, each its own, side by side in
   *  atomStorage_. They all shared one buffer each way, so a plugin with a
   *  MIDI output and a UI notification output -- every LV2 plugin this SDK
   *  builds that makes MIDI -- wrote both into one place: the notification
   *  port, claimed after the MIDI was written, reset the sequence, and the
   *  host read back no MIDI at all. Atom inputs other than the MIDI one get
   *  an empty sequence rather than the MIDI meant for it. */
  struct AtomSlot {
    int port;
    bool input;
    size_t offset, bytes;
  };
  /** How long the buffer at `buffer` is: one of the slots'. */
  size_t atomRoom(const uint8_t* buffer) const {
    for (const AtomSlot& slot : atomSlots_)
      if (atomStorage_.data() + slot.offset == buffer) return slot.bytes;
    return 0;
  }
  std::vector<AtomSlot> atomSlots_;
  std::vector<uint8_t> atomStorage_;
  size_t atomBytes_ = 0;
  /** The MIDI input's and output's buffers inside atomStorage_, or null. */
  uint8_t* midiIn_ = nullptr;
  uint8_t* midiOut_ = nullptr;
  /** The port that takes time:Position, or -1, and its buffer. It may be the
   *  MIDI input's. */
  int timePort_ = -1;
  uint8_t* timeIn_ = nullptr;
  /** What the plugin was last told of the song, carried on as it carries it
   *  on itself. LV2 says to send a position when it CHANGES, and to some
   *  plugins one means that the song has jumped. */
  TransportInfo told_;
  bool toldKnown_ = false;
  double sampleRate_ = 48000.0;
  struct TimeUrids {
    LV2_URID object = 0, position = 0, atomLong = 0, atomInt = 0, atomFloat = 0, atomDouble = 0;
    LV2_URID frame = 0, speed = 0, bar = 0, barBeat = 0, beat = 0, beatUnit = 0, beatsPerBar = 0,
             beatsPerMinute = 0;
  } time_;
  void sendTransport(const TransportInfo& t);
  void connectAudio(uint32_t from);
  void runPart(uint32_t from, uint32_t to, bool lastPart, const TransportInfo* song, const MidiBuffer* midi,
               const MidiBuffer::Entry*& note, const MidiBuffer::SysexEntry*& sysex);
  /** LV2 has ports and not buses. The main bus is the first `widest` ports
   *  that are not marked as something else, in callers' order. The rest go by the port group they
   *  are in; those in none are one bus together if they are a sidechain, and
   *  each a bus of its own if not. */
  void layOut(uint32_t widest) {
    for (const bool input : {true, false}) {
      std::vector<HostedBus>& all = portBuses_[input ? 0 : 1];
      all.clear();
      std::vector<std::string> groups;
      std::vector<detail::Lv2Port*> ports, mains;
      for (detail::Lv2Port& p : ports_) {
        if (!p.isAudio || p.isInput != input) continue;
        ports.push_back(&p);
        if (!p.isSidechain) mains.push_back(&p);
      }
      // The main ones as callers have them, if each says which loudspeaker it
      // is: LV2's own 5.1 is left, centre, right, and its centre was handed
      // the right, and the only two a stereo caller heard were left and centre.
      uint8_t speakers[8] = {};
      uint32_t at[8] = {};
      const uint32_t n = mains.size() <= 8 ? (uint32_t) mains.size() : 0;
      for (uint32_t c = 0; c < n; ++c) speakers[c] = detail::lv2Speaker(mains[c]->designation);
      if (n > 1 && detail::speakerPlaces(speakers, n, at)) {
        std::vector<detail::Lv2Port*> placed(n);
        for (uint32_t c = 0; c < n; ++c) placed[at[c]] = mains[c];
        size_t next = 0;
        for (detail::Lv2Port*& p : ports)
          if (!p->isSidechain) p = placed[next++];
      }
      for (detail::Lv2Port* const port : ports) {
        detail::Lv2Port& p = *port;
        if (all.empty()) {
          all.resize(1);
          all[0].name = "Main";
          groups.resize(1);
        }
        size_t bus = 0;
        if (p.isSidechain || all[0].channels >= widest) {
          const std::string group =
              !p.group.empty() ? p.group : (p.isSidechain && input ? "sidechain" : "");
          bus = all.size();
          for (size_t b = 1; b < all.size() && !group.empty(); ++b)
            if (groups[b] == group) bus = b;
          if (bus == all.size()) {
            all.emplace_back();
            all.back().name = !p.groupName.empty()   ? p.groupName
                              : group == "sidechain" ? std::string("Sidechain")
                              : p.name.empty()       ? p.symbol
                                                     : p.name;
            groups.push_back(group);
          }
        }
        p.bus = (uint32_t) bus;
        p.channel = all[bus].channels++;
      }
    }
  }
  std::vector<HostedBus> portBuses_[2]; // inputs, outputs
  /** [audio-thread] Every atom input an empty sequence, and every output an
   *  atom:Chunk as long as its buffer, as LV2 has a host leave them before
   *  run(): the plugin writes its own atom over the chunk, and one still
   *  there afterwards is an output it did not write. */
  void primeAtomPorts() {
    for (const AtomSlot& slot : atomSlots_) {
      auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(atomStorage_.data() + slot.offset);
      seq->atom.type = slot.input ? uridSequence_ : uridChunk_;
      seq->atom.size = slot.input ? (uint32_t) sizeof(LV2_Atom_Sequence_Body)
                                  : (uint32_t) (slot.bytes - sizeof(LV2_Atom));
      seq->body.unit = 0;
      seq->body.pad = 0;
    }
  }
  MidiBuffer produced_;
  /** The URIDs process() needs, looked up ONCE.
   *
   *  Calling mapUri() per block cost four allocations a block: the map is
   *  keyed by std::string and a const char* lookup builds a temporary, and
   *  these URIs are far too long for the small-string optimisation. The
   *  allocation audit reported 800 across 200 blocks, which is exactly that. */
  LV2_URID uridSequence_ = 0, uridMidiEvent_ = 0, uridChunk_ = 0;
  /** State properties with no instance to hold them: what loadState() was
   *  given before the first prepare(). An instance is made only there, and
   *  the restore into nothing was dropped. */
  std::vector<StateProperty> heldState_;
  LV2_URID_Map map_{};
  LV2_Feature mapFeature_{};
  LV2_Feature unmapFeature_{}, optionsFeature_{}, boundedFeature_{};
  /** What options:options states -- the rate, the block lengths process()
   *  keeps to, the atom buffers' size -- and the values it points at. Set by
   *  prepare() before each instance, and kept for its life. */
  detail::HostLv2Option options_[5]{};
  detail::HostLv2Option uiOptions_[6]{}; ///< Those, and what only an interface is told.
  float optionRate_ = 0.0f;
  int32_t optionMaxBlock_ = 0, optionMinBlock_ = 1, optionSequenceSize_ = 0;
  std::vector<const LV2_Feature*> features_;

  /** The worker (see HostLv2WorkerSchedule): a thread doing what run()
   *  scheduled, the rings between it and the audio thread, and the audio
   *  thread's copy of an answer. The thread exists only for an instance
   *  with a worker interface, and stops before that instance goes. */
  detail::HostLv2WorkerSchedule workSchedule_{};
  LV2_Feature workFeature_{};
  LV2_Feature logFeature_{};
  detail::HostLv2Log log_{};
  LV2_Feature defaultStateFeature_{};
  LV2_State_Map_Path mapPath_{};
  LV2_State_Free_Path freePath_{};
  LV2_Feature mapPathFeature_{}, freePathFeature_{};
  const LV2_Feature* stateFeatures_[3] = {}; ///< For save() and restore(), from prepare() on.
  bool defaultState_ = false; // the bundle's own state is what a new plugin starts from
  LV2_URID logTypes_[3] = {}; // log:Error, log:Warning, log:Trace
  const detail::HostLv2WorkerInterface* workIface_ = nullptr;
  detail::HostLv2WorkRing workRequests_, workResponses_;
  /** Where the audio thread reads an answer, and the worker a job: both
   *  sized by startWorker(), on the thread that prepares. */
  std::vector<uint8_t> workScratch_, workJob_;
  std::thread workThread_;
  std::mutex workMutex_;
  std::condition_variable workWake_;
  bool workStop_ = false;
  /** Raised by stopWorker(): the jobs still queued are dropped, not done. */
  std::atomic<bool> workDropping_{false};
  static constexpr size_t kWorkRingBytes = 65536;

  /** What a plugin may require of this host: the features in prepare(), and two
   *  that ask for nothing but a promise it keeps already. */
  static bool offers(const std::string& feature) {
    for (const char* mine :
         {LV2_URID__map, LV2_URID__unmap, SONORE_HOST_LV2_OPTIONS__options,
          SONORE_HOST_LV2_BUF_SIZE__boundedBlockLength, SONORE_HOST_LV2_WORKER__schedule,
          SONORE_HOST_LV2_LOG_URI "log", LV2_STATE__mapPath, LV2_STATE__freePath,
          "http://lv2plug.in/ns/lv2core#inPlaceBroken",
          "http://lv2plug.in/ns/lv2core#hardRTCapable"})
      if (feature == mine) return true;
    return false;
  }
  /** [any thread] The plugin's log: to setPluginLog()'s, or to stderr as other
   *  hosts have it -- but for a trace, the one kind a plugin may write from
   *  run(), which waits for nobody's terminal. */
  static int logPrint(void* handle, LV2_URID type, const char* format, va_list args) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    if (!self || !format) return 0;
    char text[1024];
    const int length = std::vsnprintf(text, sizeof(text), format, args);
    if (length <= 0) return length;
    size_t end = (std::min)((size_t) length, sizeof(text) - 1);
    while (end > 0 && (text[end - 1] == '\n' || text[end - 1] == '\r')) text[--end] = '\0'; // a message, not a line
    if (const detail::PluginLogTarget* to = detail::pluginLogTarget().load(std::memory_order_acquire)) {
      const PluginLogLevel level = type == self->logTypes_[0]   ? PluginLogLevel::kError
                                   : type == self->logTypes_[1] ? PluginLogLevel::kWarning
                                   : type == self->logTypes_[2] ? PluginLogLevel::kDebug
                                                                : PluginLogLevel::kInfo;
      to->handler(to->context, self->desc_.id.c_str(), level, text);
    } else if (type != self->logTypes_[2]) {
      std::fprintf(stderr, "%s: %s\n", self->desc_.id.c_str(), text);
    }
    return length;
  }
  static int logPrintf(void* handle, LV2_URID type, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int length = logPrint(handle, type, format, args);
    va_end(args);
    return length;
  }
  /** The same for an interface: what openEditor() gives it, and some that only
   *  want to be known. */
  static bool offersUi(const std::string& feature) {
    for (const char* mine :
         {SONORE_HOST_LV2_UI__parent, SONORE_HOST_LV2_UI__resize, SONORE_HOST_LV2_UI__idleInterface,
          SONORE_HOST_LV2_UI__portMap, SONORE_HOST_LV2_UI__touch,
          LV2_URID__map, LV2_URID__unmap, SONORE_HOST_LV2_OPTIONS__options,
          SONORE_HOST_LV2_UI_URI "#makeResident", SONORE_HOST_LV2_UI_URI "#fixedSize",
          SONORE_HOST_LV2_UI_URI "#noUserResize"})
      if (feature == mine) return true;
    return false;
  }
  /** [audio thread] The plugin's schedule_work(): queued for the worker. */
  static uint32_t scheduleWork(void* handle, uint32_t size, const void* data) {
    auto* self = static_cast<Lv2Plugin*>(handle);
    if (!self->workRequests_.write(size, data)) return 2; // LV2_WORKER_ERR_NO_SPACE
    // Not under the mutex: this is the audio thread. The worker also looks
    // every few milliseconds, so a wake-up lost between its look and its
    // wait costs that and no more.
    self->workWake_.notify_one();
    return 0;
  }
  /** [worker thread] work()'s answer, queued for the audio thread. */
  static uint32_t respondWork(void* handle, uint32_t size, const void* data) {
    return static_cast<Lv2Plugin*>(handle)->workResponses_.write(size, data) ? 0 : 2;
  }
  void startWorker() {
    workIface_ = descriptor_->extension_data
                     ? static_cast<const detail::HostLv2WorkerInterface*>(
                           descriptor_->extension_data(SONORE_HOST_LV2_WORKER__interface))
                     : nullptr;
    if (!workIface_ || !workIface_->work) {
      workIface_ = nullptr;
      return;
    }
    workScratch_.assign(workResponses_.capacity(), 0);
    // Here, not on the worker as it starts: a thread that allocates at some
    // moment after prepare() returns allocates while the audio already runs,
    // which is how host_test's count of allocations inside process() came
    // out at 1 instead of 0 on one run in four.
    workJob_.assign(workRequests_.capacity(), 0);
    workStop_ = false;
    workDropping_.store(false, std::memory_order_relaxed);
    workThread_ = std::thread([this] { workLoop(); });
  }
  void workLoop() {
    std::unique_lock<std::mutex> lock(workMutex_);
    while (!workStop_) {
      lock.unlock();
      uint32_t size = 0;
      // Until stopWorker() says to drop the rest. It said so, and the loop
      // went on through every job still queued -- thousands, for a plugin
      // scheduling one a block -- so an unload or a prepare waited for all
      // of them: two minutes in lv2_ports_test.
      while (!workDropping_.load(std::memory_order_acquire) &&
             workRequests_.read(workJob_.data(), &size)) {
        // Never beside a restore(), which takes this (see restoreAlone) --
        // and one waiting goes first: the lock is not fair, and a worker
        // taking it straight back after every job held a restore off for
        // as long as jobs kept coming.
        while (restoreWanted_.load(std::memory_order_acquire))
          std::this_thread::sleep_for(std::chrono::microseconds(200));
        std::lock_guard<std::mutex> alone(workRunning_);
        workIface_->work(handle_, respondWork, this, size, workJob_.data());
      }
      lock.lock();
      if (!workStop_) workWake_.wait_for(lock, std::chrono::milliseconds(5));
    }
  }
  /** Before the instance it works for goes: what is still queued is dropped
   *  with it. */
  void stopWorker() {
    if (workThread_.joinable()) {
      workDropping_.store(true, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(workMutex_);
        workStop_ = true;
      }
      workWake_.notify_one();
      workThread_.join();
    }
    workIface_ = nullptr;
  }
  /**
   * [main-thread] The state extension's restore(), with the instance to
   * itself.
   *
   * restore() "MUST NOT be called concurrently with any other function on
   * the same plugin instance" -- LV2 is not CLAP or VST3 here, whose state
   * load a plugin must take beside its process() -- and loadState() called it
   * straight into a plugin the audio thread was running and its worker was
   * working: a sampler swapping its sample in restore() swapped it under its
   * own run(). The worker is held off by workRunning_, and the audio thread
   * by the gate: a block that starts while a restore holds the instance is
   * not processed -- left as it came in, as HostedPlugin has it for a block
   * the plugin cannot take -- rather than waiting on the audio thread for
   * however long a plugin's restore() takes. This waits for at most the
   * block or the job under way.
   */
  void restoreAlone(const LV2_State_Interface* state, std::vector<StateProperty>* properties,
                    bool overSettings = false) {
    // Announced first, so neither the worker nor the audio thread takes
    // its turn again: each had only to come straight back to win every
    // race, and an audio thread that never pauses -- an offline render --
    // with a worker always busy kept a restore waiting for seconds a time.
    restoreWanted_.store(true, std::memory_order_seq_cst);
    std::lock_guard<std::mutex> alone(workRunning_);
    int expected = kGateFree;
    while (!gate_.compare_exchange_weak(expected, kGateRestoring, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
      expected = kGateFree;
      std::this_thread::yield();
    }
    if (overSettings) propertyIn_.clear(); // set before the session was: it has the last word
    state->restore(handle_, retrieveProperty, properties, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE,
                   stateFeatures_);
    gate_.store(kGateFree, std::memory_order_release);
    restoreWanted_.store(false, std::memory_order_release);
  }
  /** Who has the instance: nobody, run() on the audio thread, or a
   *  restore() on the main one. */
  static constexpr int kGateFree = 0, kGateRunning = 1, kGateRestoring = 2;
  std::atomic<int> gate_{kGateFree};
  /** reset() was asked for: the next block that has the instance, with no
   *  work() or save() under way, deactivates and activates it first. */
  std::atomic<bool> resetPending_{false};
  /** A restore is waiting for the instance, or has it. */
  std::atomic<bool> restoreWanted_{false};
  /** Held by the worker around each work(), and by a restore(). */
  std::mutex workRunning_;
  /** Held around the state extension's save(). */
  mutable std::mutex saving_;

  /** [audio thread] After each run(): the answers that are ready, in the
   *  order they were given, then end_run(). */
  void deliverWorkResponses() {
    if (!workIface_) return;
    uint32_t size = 0;
    while (workResponses_.read(workScratch_.data(), &size))
      if (workIface_->work_response) workIface_->work_response(handle_, size, workScratch_.data());
    if (workIface_->end_run) workIface_->end_run(handle_);
  }

  uint32_t maxBlock_ = 0, channels_ = 2;
  bool active_ = false;
};

inline bool Lv2Plugin::prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels) {
  if (!descriptor_) return false;
  // What the new instance must start from: the old one's state, taken before
  // it goes, or what loadState() held for an instance that did not exist yet.
  // Every prepare makes a new instance in this format, and both were lost: a
  // session's restore-then-prepare dropped a sampler's file while returning
  // true, and any later prepare -- a block-size change -- wiped it again.
  std::vector<StateProperty> carried;
  const LV2_State_Interface* state = stateInterface();
  if (handle_) {
    if (state && state->save) {
      state->save(handle_, storeProperty, &carried, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE, stateFeatures_);
    }
    release();
    stopWorker();
    if (descriptor_->cleanup) descriptor_->cleanup(handle_);
    handle_ = nullptr;
  } else {
    carried.swap(heldState_);
  }
  maxBlock_ = maxBlockSize > 0 ? maxBlockSize : 1;
  channels_ = numChannels > 0 ? (numChannels > 8 ? 8 : numChannels) : 1;
  rangesFor(sampleRate);
  if (freewheelPort_ >= 0) {
    controls_[(size_t) freewheelPort_] = offline_ ? 1.0f : 0.0f;
    wanted_[(size_t) freewheelPort_].store(offline_ ? 1.0f : 0.0f, std::memory_order_relaxed);
  }

  // The rate is fixed at INSTANTIATE in this format, so re-preparing means a
  // whole new instance. Nothing else here works that way.
  map_.handle = this;
  map_.map = mapUri;
  mapFeature_.URI = LV2_URID__map;
  mapFeature_.data = &map_;
  // A full MidiBuffer's worth of events each way: 24 bytes each (the event
  // header and a three-byte message padded to eight). 8 KB held 341 and the
  // rest of a dense block was dropped without a word, note-offs included.
  // Sized here, before the instance: options:options states it.
  const size_t atomBytes = sizeof(LV2_Atom_Sequence) +
                           (size_t) MidiBuffer::kMaxEvents * (sizeof(LV2_Atom_Event) + 8);
  atomBytes_ = (std::max)(atomBytes, (size_t) 8192); // a multiple of 8: each slot stays aligned

  // The rest of what a plugin may need before it exists. A plugin built with
  // the DPF framework refused to instantiate without options:options, and
  // urid:unmap was given only to the interface. The block lengths are the
  // ones process() keeps to -- it refuses an empty or oversized block -- so
  // boundedBlockLength is a promise kept, and the minimum is one frame.
  unmap_.handle = this;
  unmap_.unmap = unmapUri;
  unmapFeature_.URI = LV2_URID__unmap;
  unmapFeature_.data = &unmap_;
  optionRate_ = (float) sampleRate;
  optionMaxBlock_ = (int32_t) maxBlock_;
  optionMinBlock_ = 1;
  optionSequenceSize_ = (int32_t) atomBytes_;
  const LV2_URID atomInt = mapUri(this, LV2_ATOM__Int), atomFloat = mapUri(this, LV2_ATOM__Float);
  options_[0] = {0, 0, mapUri(this, SONORE_HOST_LV2_PARAMETERS__sampleRate), (uint32_t) sizeof(float),
                 atomFloat, &optionRate_};
  options_[1] = {0, 0, mapUri(this, SONORE_HOST_LV2_BUF_SIZE__maxBlockLength), (uint32_t) sizeof(int32_t),
                 atomInt, &optionMaxBlock_};
  options_[2] = {0, 0, mapUri(this, SONORE_HOST_LV2_BUF_SIZE__minBlockLength), (uint32_t) sizeof(int32_t),
                 atomInt, &optionMinBlock_};
  options_[3] = {0, 0, mapUri(this, SONORE_HOST_LV2_BUF_SIZE__sequenceSize), (uint32_t) sizeof(int32_t),
                 atomInt, &optionSequenceSize_};
  options_[4] = detail::HostLv2Option{};
  optionsFeature_.URI = SONORE_HOST_LV2_OPTIONS__options;
  optionsFeature_.data = options_;
  boundedFeature_.URI = SONORE_HOST_LV2_BUF_SIZE__boundedBlockLength;
  boundedFeature_.data = nullptr;
  features_.clear();
  features_.push_back(&mapFeature_);
  features_.push_back(&unmapFeature_);
  features_.push_back(&optionsFeature_);
  features_.push_back(&boundedFeature_);
  // And the worker, for a plugin whose slow work cannot happen in run().
  // The rings exist before the instance, which may schedule from activate().
  workRequests_.allocate(kWorkRingBytes);
  workResponses_.allocate(kWorkRingBytes);
  workSchedule_.handle = this;
  workSchedule_.schedule_work = scheduleWork;
  workFeature_.URI = SONORE_HOST_LV2_WORKER__schedule;
  workFeature_.data = &workSchedule_;
  features_.push_back(&workFeature_);
  logTypes_[0] = mapUri(this, SONORE_HOST_LV2_LOG_URI "Error");
  logTypes_[1] = mapUri(this, SONORE_HOST_LV2_LOG_URI "Warning");
  logTypes_[2] = mapUri(this, SONORE_HOST_LV2_LOG_URI "Trace");
  log_ = detail::HostLv2Log{this, logPrintf, logPrint};
  logFeature_.URI = SONORE_HOST_LV2_LOG_URI "log";
  logFeature_.data = &log_;
  features_.push_back(&logFeature_);
  mapPath_ = LV2_State_Map_Path{this, abstractPath, absolutePath};
  freePath_ = LV2_State_Free_Path{this, freePath};
  mapPathFeature_.URI = LV2_STATE__mapPath;
  mapPathFeature_.data = &mapPath_;
  freePathFeature_.URI = LV2_STATE__freePath;
  freePathFeature_.data = &freePath_;
  stateFeatures_[0] = &mapPathFeature_;
  stateFeatures_[1] = &freePathFeature_;
  for (const LV2_Feature* feature : {&mapPathFeature_, &freePathFeature_}) features_.push_back(feature);
  defaultStateFeature_.URI = LV2_STATE__loadDefaultState;
  if (defaultState_) features_.push_back(&defaultStateFeature_);
  features_.push_back(nullptr);

  // "It MUST include the trailing directory separator so that simply
  // appending a filename will yield the path to that file in the bundle."
  // It was passed bare, so a plugin appending "presets.ttl" to it looked for
  // "Foo.lv2presets.ttl" next to the bundle. The UI was already given one.
  std::string bundle = desc_.path;
  if (!bundle.empty() && bundle.back() != '/' && bundle.back() != '\\') bundle += '/';
  handle_ = descriptor_->instantiate(descriptor_, sampleRate, bundle.c_str(), features_.data());
  if (!handle_) {
    // Held again for the next prepare(), as loadState() holds it: the old
    // instance is gone, and this local was the only copy of what it had.
    heldState_.swap(carried);
    return false;
  }
  startWorker();

  // Resolved here, where allocating is what prepare() is for.
  uridSequence_ = mapUri(this, LV2_ATOM__Sequence);
  uridChunk_ = mapUri(this, LV2_ATOM__Chunk);
  uridMidiEvent_ = mapUri(this, LV2_MIDI__MidiEvent);
  uridStateChanged_ = mapUri(this, LV2_STATE__StateChanged);
  sampleRate_ = sampleRate;
  time_.object = mapUri(this, LV2_ATOM__Object);
  time_.position = mapUri(this, SONORE_HOST_LV2_TIME "Position");
  time_.atomLong = mapUri(this, LV2_ATOM__Long);
  time_.atomInt = mapUri(this, LV2_ATOM__Int);
  time_.atomFloat = mapUri(this, LV2_ATOM__Float);
  time_.atomDouble = mapUri(this, LV2_ATOM__Double);
  time_.frame = mapUri(this, SONORE_HOST_LV2_TIME "frame");
  time_.speed = mapUri(this, SONORE_HOST_LV2_TIME "speed");
  time_.bar = mapUri(this, SONORE_HOST_LV2_TIME "bar");
  time_.barBeat = mapUri(this, SONORE_HOST_LV2_TIME "barBeat");
  time_.beat = mapUri(this, SONORE_HOST_LV2_TIME "beat");
  time_.beatUnit = mapUri(this, SONORE_HOST_LV2_TIME "beatUnit");
  time_.beatsPerBar = mapUri(this, SONORE_HOST_LV2_TIME "beatsPerBar");
  time_.beatsPerMinute = mapUri(this, SONORE_HOST_LV2_TIME "beatsPerMinute");

  storage_.assign((size_t) channels_ * maxBlock_ * 2, 0.0f);
  inPtrs_.assign(channels_, nullptr);
  outPtrs_.assign(channels_, nullptr);
  for (uint32_t c = 0; c < channels_; ++c) {
    inPtrs_[c] = storage_.data() + (size_t) c * maxBlock_;
    outPtrs_[c] = storage_.data() + (size_t) (channels_ + c) * maxBlock_;
  }
  // atomBytes_ was sized before the instance, for options:options.
  atomSlots_.clear();
  // More for a port that says it needs more (rsz:minimumSize), and for that
  // one alone: a notify port asks for 64 KB, and the notes go by another.
  size_t atomsEnd = 0;
  for (const detail::Lv2Port& p : ports_) {
    if (!p.isAtom || !(p.isInput || p.isOutput)) continue;
    const size_t bytes = (std::max)(atomBytes_, p.atomBytes);
    atomSlots_.push_back({p.index, p.isInput, atomsEnd, bytes});
    atomsEnd += bytes;
  }
  atomStorage_.assign(atomsEnd, 0);
  auto atomBuffer = [&](int port) -> uint8_t* {
    for (const AtomSlot& slot : atomSlots_)
      if (slot.port == port) return atomStorage_.data() + slot.offset;
    return nullptr;
  };
  midiIn_ = atomInPort_ >= 0 ? atomBuffer(atomInPort_) : nullptr;
  midiOut_ = atomOutPort_ >= 0 ? atomBuffer(atomOutPort_) : nullptr;
  timeIn_ = timePort_ >= 0 ? atomBuffer(timePort_) : nullptr;
  toldKnown_ = false; // a new instance has been told nothing
  // Audio ports past the main channels -- a splitter's aux outputs, a
  // ducker's key input -- each get a buffer of their own: what feedBus() gave
  // or silence in, and what busOutput() reads out. They were all connected to the FIRST main
  // channel, so every aux output wrote over the main left channel and a key
  // input heard the signal it was meant to duck.
  int extraIns = 0, extraOuts = 0;
  layOut(channels_ > 2 ? channels_ : 2);
  const auto isMain = [this](const detail::Lv2Port& p) { return p.bus == 0 && p.channel < channels_; };
  for (const detail::Lv2Port& p : ports_)
    if (p.isAudio && !isMain(p)) ++(p.isInput ? extraIns : extraOuts);
  spareIn_.assign((size_t) extraIns * maxBlock_, 0.0f);
  spareOut_.assign((size_t) extraOuts * maxBlock_, 0.0f);
  for (const bool input : {true, false}) {
    const std::vector<HostedBus>& all = portBuses_[input ? 0 : 1];
    laySideBuses(input, all.size(), maxBlock_);
    for (size_t b = 1; b < all.size(); ++b)
      side_[input ? 0 : 1][b].channels.assign(all[b].channels, nullptr);
  }
  // CV ports are audio-rate control signals: a block of floats each, silent
  // going in. They, and any port of a class this host does not know, were
  // left unconnected -- null, which the spec forbids for any port not
  // declared lv2:connectionOptional and which a plugin dereferences.
  int cvIns = 0, cvOuts = 0;
  for (const detail::Lv2Port& p : ports_)
    if (p.isCv) (p.isOutput ? cvOuts : cvIns)++;
  cvIn_.assign((size_t) cvIns * maxBlock_, 0.0f);
  cvOut_.assign((size_t) cvOuts * maxBlock_, 0.0f);
  unknownPort_.assign((size_t) maxBlock_ < 2048 ? 2048 : (size_t) maxBlock_, 0.0f);

  // Every port gets a pointer, including the ones this host does not use. A
  // plugin is entitled to dereference anything it declared, and connecting
  // only what we care about is how a host crashes a plugin that did nothing
  // wrong. Also the ones that say they may go without: LV2 lets a host leave
  // those null, to say that nothing is connected, and a plugin that declares
  // it and reads the port all the same takes the host with it.
  int spareInSeen = 0, spareOutSeen = 0, cvInSeen = 0, cvOutSeen = 0;
  for (detail::Lv2Port& p : ports_) {
    if (p.isControl) {
      descriptor_->connect_port(handle_, (uint32_t) p.index, &controls_[(size_t) p.index]);
    } else if (p.isAudio) {
      float* block = nullptr;
      if (isMain(p)) block = (p.isInput ? inPtrs_ : outPtrs_)[(size_t) p.channel];
      else if (p.isInput) block = spareIn_.data() + (size_t) spareInSeen++ * maxBlock_;
      else block = spareOut_.data() + (size_t) spareOutSeen++ * maxBlock_;
      if (p.bus > 0) side_[p.isInput ? 0 : 1][p.bus].channels[p.channel] = block;
      p.block = block;
      descriptor_->connect_port(handle_, (uint32_t) p.index, block);
    } else if (p.isAtom && (p.isInput || p.isOutput)) {
      descriptor_->connect_port(handle_, (uint32_t) p.index, atomBuffer(p.index));
    } else if (p.isCv) {
      float* block = p.isOutput ? cvOut_.data() + (size_t) cvOutSeen++ * maxBlock_
                                : cvIn_.data() + (size_t) cvInSeen++ * maxBlock_;
      descriptor_->connect_port(handle_, (uint32_t) p.index, block);
    } else {
      // A class this host does not speak: silence it can read, room it can
      // write, rather than a null pointer.
      descriptor_->connect_port(handle_, (uint32_t) p.index, unknownPort_.data());
    }
  }

  // Restored before activate(): restore() is in the instantiation class, and
  // a plugin may size what it activates from what it holds.
  if (!carried.empty() && state && state->restore) restoreAlone(state, &carried);
  askProperties(); // after what was set before this, which it still has to hear

  // The controls as they were set, before anything reads them: the ports still
  // had what the last block left, and the latency below was that of a lookahead
  // the session had moved, until a block had run.
  takeWanted();
  if (descriptor_->activate) descriptor_->activate(handle_);
  active_ = true;

  // One silent sample, so the plugin publishes its latency.
  //
  // lv2:latency is an OUTPUT control port, which means the plugin writes it
  // during run() and not before. A host asking latencySamples() straight
  // after prepare -- which is exactly when a host needs it, to lay the track
  // out -- would read the zero the port was initialised to. Every other
  // format answers immediately, and a caller should not have to know which
  // one it is holding.
  //
  // A single sample rather than a whole block: it costs nothing and any
  // plugin that reports latency at all reports it on its first run.
  if (latencyPort_ >= 0) {
    for (uint32_t c = 0; c < channels_; ++c) {
      inPtrs_[c][0] = 0.0f;
      outPtrs_[c][0] = 0.0f;
    }
    primeAtomPorts();
    descriptor_->run(handle_, 1);
    deliverWorkResponses();
    publishOutputs();
    // A block like any other for what it sends an open interface: a plugin
    // that tells its interface its state on the first run after activate()
    // counts it told.
    forwardToUi();
    // And started over, because that was a sample of a song nobody has
    // played: with every filter and every smoother one along, the first time
    // through a project was not the second.
    std::lock_guard<std::mutex> alone(workRunning_);
    if (descriptor_->deactivate) descriptor_->deactivate(handle_);
    if (descriptor_->activate) descriptor_->activate(handle_);
  }
  layAutomation();
  return true;
}

/** [audio-thread] The song's position on the port that takes it, if what the
 *  plugin works out for itself is no longer so. */
inline void Lv2Plugin::sendTransport(const TransportInfo& t) {
  if (!timeIn_) return;
  if (toldKnown_) {
    // Bar and beat together: at a barline, one of the two may have rounded
    // into the next bar and the other not.
    const double beats = ((double) told_.barNumber - (double) t.barNumber) * t.beatsPerBar() +
                         (told_.positionBeats - told_.barStartBeats) -
                         (t.positionBeats - t.barStartBeats);
    if (told_.isPlaying == t.isPlaying && told_.hasTempo == t.hasTempo &&
        std::fabs(told_.tempo - t.tempo) < 1e-3 && told_.hasBeats == t.hasBeats &&
        told_.timeSigNumerator == t.timeSigNumerator &&
        told_.timeSigDenominator == t.timeSigDenominator &&
        (!t.hasBeats || (std::fabs(beats) < 1e-3 &&
                         std::fabs(told_.positionBeats - t.positionBeats) < 1e-3)) &&
        told_.hasSeconds == t.hasSeconds &&
        (!t.hasSeconds || std::fabs(told_.positionSeconds - t.positionSeconds) < 1e-3))
      return;
  }

  // An atom:Object of time:Position. LV2 counts in the signature's own beat,
  // an eighth in 6/8 and so many of those a minute; TransportInfo in quarters.
  const double perQuarter = (double) t.timeSigDenominator / 4.0;
  alignas(8) uint8_t object[256];
  uint32_t size = 0;
  const auto put = [&](const void* from, uint32_t bytes) {
    std::memcpy(object + size, from, bytes);
    size += bytes;
  };
  const auto property = [&](LV2_URID key, LV2_URID type, const auto& value) {
    const uint32_t head[4] = {key, 0, (uint32_t) sizeof(value), type}; // context 0
    put(head, sizeof(head));
    put(&value, sizeof(value));
    const uint8_t pad[8] = {};
    if (size % 8) put(pad, 8 - size % 8);
  };
  const uint32_t body[2] = {0, time_.position}; // no id
  put(body, sizeof(body));
  property(time_.speed, time_.atomFloat, t.isPlaying ? 1.0f : 0.0f);
  const float bpm = (float) (t.tempo * perQuarter);
  if (t.hasSeconds) {
    const double frame = std::floor(t.positionSeconds * sampleRate_ + 0.5);
    if (frame > -9.0e18 && frame < 9.0e18) property(time_.frame, time_.atomLong, (int64_t) frame);
  }
  if (t.hasBeats) {
    property(time_.bar, time_.atomLong, (int64_t) t.barNumber);
    property(time_.barBeat, time_.atomFloat,
             (float) ((t.positionBeats - t.barStartBeats) * perQuarter));
    property(time_.beat, time_.atomDouble, t.positionBeats * perQuarter);
  }
  property(time_.beatUnit, time_.atomInt, (int32_t) t.timeSigDenominator);
  property(time_.beatsPerBar, time_.atomFloat, (float) t.timeSigNumerator);
  if (t.hasTempo) property(time_.beatsPerMinute, time_.atomFloat, bpm);

  auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(timeIn_);
  const uint32_t need = (uint32_t) sizeof(LV2_Atom_Event) + size;
  if (sizeof(LV2_Atom) + seq->atom.size + need > atomRoom(timeIn_)) return;
  auto* ev = reinterpret_cast<LV2_Atom_Event*>(reinterpret_cast<uint8_t*>(&seq->body) +
                                               seq->atom.size);
  ev->time.frames = 0;
  ev->body.size = size;
  ev->body.type = time_.object;
  std::memcpy(reinterpret_cast<uint8_t*>(ev) + sizeof(LV2_Atom_Event), object, size);
  seq->atom.size += need;
  told_ = t;
  if (t.hasTempo) told_.tempo = (double) bpm / perQuarter; // as the plugin has it, a float
  toldKnown_ = true;
}

namespace detail {
/** [audio-thread] forEachInOrder() from `e` and `x` on, for as long as
 *  `due(position)`, and the two left at what comes next. */
template <typename Due, typename OnShort, typename OnSysex>
inline void forEachInOrderWhile(const MidiBuffer& midi, const MidiBuffer::Entry*& e,
                                const MidiBuffer::SysexEntry*& x, Due&& due, OnShort&& onShort,
                                OnSysex&& onSysex) {
  for (; e != midi.end() && due(e->samplePosition); ++e) {
    for (; x != midi.sysexEnd() && x->samplePosition < e->samplePosition; ++x) onSysex(*x);
    onShort(*e);
  }
  for (; x != midi.sysexEnd() && due(x->samplePosition); ++x) onSysex(*x);
}
} // namespace detail

inline void Lv2Plugin::process(AudioBlock<float>& io, const MidiBuffer* midi) {
  const MovesOver over{moves_};
  produced_.clear(); // this block's emissions only, whether or not it is processed
  const TransportInfo* song = takeTransport((uint32_t) io.getNumSamples(), sampleRate_);
  beginSideBuses((uint32_t) io.getNumSamples());
  if (!handle_ || !descriptor_ || !active_) return;
  const uint32_t frames = (uint32_t) io.getNumSamples();
  if (frames == 0 || frames > maxBlock_) return;
  // Not while a state restore has the instance, or waits for it
  // (restoreAlone): this block is left as it came in, and the plugin's own
  // queues wait for the next.
  int expected = kGateFree;
  if (restoreWanted_.load(std::memory_order_acquire) ||
      !gate_.compare_exchange_strong(expected, kGateRunning, std::memory_order_acquire,
                                     std::memory_order_relaxed))
    return;
  // A reset asked for (reset()), now that the block has the instance: with
  // the worker and a save() held off too, or at the next block if one is
  // under way. Tried, never waited for, on this thread.
  if (resetPending_.load(std::memory_order_acquire)) {
    std::unique_lock<std::mutex> alone(workRunning_, std::try_to_lock);
    std::unique_lock<std::mutex> unsaved(saving_, std::try_to_lock);
    if (alone.owns_lock() && unsaved.owns_lock()) {
      resetPending_.store(false, std::memory_order_relaxed);
      if (descriptor_->deactivate) descriptor_->deactivate(handle_);
      if (descriptor_->activate) descriptor_->activate(handle_);
      toldKnown_ = false; // it may have forgotten: told again
    }
  }

  const uint32_t chans = (uint32_t) io.getNumChannels();
  for (uint32_t c = 0; c < channels_; ++c) {
    // A mono caller is heard on every channel, as in the other formats.
    const uint32_t from = chans == 1 ? 0 : c;
    const float* src = from < chans ? io.getChannelPointer(from) : nullptr;
    if (src) std::memcpy(inPtrs_[c], src, frames * sizeof(float));
    else std::memset(inPtrs_[c], 0, frames * sizeof(float));
    std::memset(outPtrs_[c], 0, frames * sizeof(float));
  }
  // And on the main inputs past the channels this was prepared for: a stereo
  // plugin on a mono track had silence in its right one.
  for (const detail::Lv2Port& p : ports_) {
    if (!p.isAudio || !p.isInput || p.bus != 0 || p.channel < channels_) continue;
    const uint32_t from = chans == 1 ? 0 : p.channel;
    if (from < chans) std::memcpy(p.block, io.getChannelPointer(from), frames * sizeof(float));
    else std::memset(p.block, 0, frames * sizeof(float));
  }

  // Once, or in parts, each from where a parameter moves to where the next
  // does: a control port has one value for a run.
  auto note = midi ? midi->begin() : nullptr;
  auto sysex = midi ? midi->sysexBegin() : nullptr;
  size_t moved = 0;
  for (uint32_t from = 0, to = 0; from < frames; from = to) {
    to = partFrom(from, frames, moved, [&](const Move& m) {
      const Span& span = spans_[(size_t) m.index];
      wanted_[(size_t) span.id].store((float) span.plain(m.value), std::memory_order_relaxed);
      wantedMoved_.store(true, std::memory_order_release);
    });
    takeWanted();
    if (from > 0) connectAudio(from);
    runPart(from, to, to == frames, song, midi, note, sysex);
  }
  if (moved > 0) connectAudio(0);
  endSideBuses(frames);

  // Back from the plugin's outputs, and a channel past its last one repeats
  // that one -- a MONO effect on a stereo track is heard on both sides, as
  // the CLAP, VST3 and LADSPA sides have it. Only the outputs it declared are
  // connected, so the right channel of a mono plugin read a buffer nothing
  // wrote, and came back silent. A plugin with no audio output leaves
  // silence, as before.
  const size_t outs = (std::min)(mainOuts_, (size_t) channels_);
  const size_t last = outs > 0 ? outs - 1 : 0;
  for (uint32_t c = 0; c < chans; ++c)
    std::memcpy(io.getChannelPointer(c), outPtrs_[c < last ? c : last], frames * sizeof(float));
  gate_.store(kGateFree, std::memory_order_release);
}

/** [audio-thread] Every audio port `from` samples into its buffer. LV2 lets a
 *  host connect a port again between two runs, on the audio thread. */
inline void Lv2Plugin::connectAudio(uint32_t from) {
  for (const detail::Lv2Port& p : ports_)
    if (p.isAudio) descriptor_->connect_port(handle_, (uint32_t) p.index, p.block + from);
}

/** [audio-thread] One run(), of the samples from `from` to `to` of the block,
 *  and all that goes with it: the song's place, the MIDI due in it from `note`
 *  and `sysex` on, and what the plugin sends. */
inline void Lv2Plugin::runPart(uint32_t from, uint32_t to, bool lastPart, const TransportInfo* song,
                               const MidiBuffer* midi, const MidiBuffer::Entry*& note,
                               const MidiBuffer::SysexEntry*& sysex) {
  const uint32_t frames = to - from;
  // MIDI in, as an atom sequence. Built by hand because the atom-forge header
  // is not vendored and the layout is small -- a header, then one aligned
  // event per message, as long as the message is. What the
  // interface wrote goes first, at frame 0, so the sequence stays in order.
  primeAtomPorts();
  if (song) { // first, being about the start of the part
    TransportInfo here = *song;
    if (from > 0) transportdetail::advance(here, (double) from / sampleRate_);
    sendTransport(here);
  }
  deliverFromUi();
  if (midiIn_) {
    auto* seq = reinterpret_cast<LV2_Atom_Sequence*>(midiIn_);
    if (midi) {
      const size_t room = atomRoom(midiIn_);
      const LV2_URID midiEvent = uridMidiEvent_;
      uint8_t* base = reinterpret_cast<uint8_t*>(&seq->body);
      // Inside the frames run() is given, as the CLAP side keeps them: a
      // caller's MidiBuffer can hold a position at or past the end. Sorted
      // before, so still in time order after, as a sequence must be.
      int at = 0; // and never back: a list of events is in time order
      constexpr size_t kShortEvent = sizeof(LV2_Atom_Event) + 8u;
      // The block's last part has what is past its end as well.
      const auto due = [&](int position) { return lastPart || position < (int) to; };
      size_t shortsLeft = 0;
      for (auto e = note; e != midi->end() && due(e->samplePosition); ++e) ++shortsLeft;
      const auto put = [&](int position, const uint8_t* message, uint32_t size, size_t keep) {
        const size_t need = sizeof(LV2_Atom_Event) + (((size_t) size + 7u) & ~(size_t) 7u);
        // Summed on the left, so an atom buffer shorter than a header can
        // never underflow the subtraction into a bound that admits anything.
        if (sizeof(LV2_Atom) + seq->atom.size + need + keep > room) return;
        at = (std::max)(at, (std::min)(position, (int) to - 1) - (int) from);
        auto* ev = reinterpret_cast<LV2_Atom_Event*>(base + seq->atom.size);
        ev->time.frames = at;
        ev->body.size = size;
        ev->body.type = midiEvent;
        std::memcpy(reinterpret_cast<uint8_t*>(ev) + sizeof(LV2_Atom_Event), message, size);
        seq->atom.size += (uint32_t) need;
      };
      detail::forEachInOrderWhile(
          *midi, note, sysex, due,
          [&](const MidiBuffer::Entry& entry) {
            --shortsLeft;
            const MidiMessage& m = entry.getMessage();
            const uint8_t bytes[3] = {(uint8_t) m.getRawStatus(), (uint8_t) m.getRawData1(),
                                      (uint8_t) m.getRawData2()};
            // Its own length: a program change is two bytes, and with a third
            // it is no MIDI message to a plugin that looks.
            const int size = shortMessageLength(bytes[0]);
            if (size > 0) put(entry.samplePosition, bytes, (uint32_t) size, 0);
          },
          // Never in the room of the notes still to come: one that does not
          // fit is dropped, and the note-offs after it are not.
          [&](const MidiBuffer::SysexEntry& entry) {
            put(entry.samplePosition, midi->sysexData(entry), entry.length, shortsLeft * kShortEvent);
          });
    }
  }

  descriptor_->run(handle_, frames);
  if (toldKnown_) transportdetail::advance(told_, (double) frames / sampleRate_);
  deliverWorkResponses();
  publishOutputs();

  // What the plugin wrote this block, and nothing else (forEachOutputEvent).
  if (midiOut_) {
    const LV2_URID midiEvent = uridMidiEvent_;
    forEachOutputEvent(midiOut_, [&](const LV2_Atom_Event* ev) {
      if (ev->body.type != midiEvent || ev->body.size < 1) return;
      const uint8_t* bytes = reinterpret_cast<const uint8_t*>(ev) + sizeof(LV2_Atom_Event);
      const int frame = (int) from + (int) ev->time.frames;
      if (isSysexStart(bytes[0])) {
        produced_.addSysex(bytes, ev->body.size, frame);
        return;
      }
      // Two bytes are a whole program change or channel pressure. Anything
      // under three was thrown away.
      const uint32_t size = ev->body.size;
      if (bytes[0] >= 0x80 && bytes[0] < 0xf0 && (int) size >= shortMessageLength(bytes[0]))
        produced_.addEvent(MidiMessage(bytes[0], size > 1 ? bytes[1] : 0, size > 2 ? bytes[2] : 0), frame);
    });
  }
  hearStateChanged();
  keepProperties();
  forwardToUi();
}

namespace detail {

inline void appendU32(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back((uint8_t) ((v >> (8 * i)) & 0xff));
}
inline bool readU32(const uint8_t* data, size_t size, size_t* pos, uint32_t* out) {
  if (*pos + 4 > size) return false;
  *out = (uint32_t) data[*pos] | ((uint32_t) data[*pos + 1] << 8) |
         ((uint32_t) data[*pos + 2] << 16) | ((uint32_t) data[*pos + 3] << 24);
  *pos += 4;
  return true;
}

/** The atom types with URIDs in their bodies, by their place here. */
enum : int { kIdsNone = -1, kIdsUrid, kIdsVector, kIdsTuple, kIdsObject, kIdsBlank, kIdsResource, kIdsSequence,
             kIdsLiteral, kIdsProperty };
inline int idsInAtom(const std::string& uri) {
  static const char* const kTypes[] = {LV2_ATOM__URID,     LV2_ATOM__Vector,   LV2_ATOM__Tuple,
                                       LV2_ATOM__Object,   LV2_ATOM__Blank,    LV2_ATOM__Resource,
                                       LV2_ATOM__Sequence, LV2_ATOM__Literal,  LV2_ATOM__Property};
  for (int i = 0; i <= kIdsProperty; ++i)
    if (uri == kTypes[i]) return i;
  return kIdsNone;
}

/** Every URID in the body of an atom: `onId(uint32_t& id)` may change it, and
 *  answers what the id is as a type, one of the above. None is 0, which says
 *  there is no URI there. A body that ends early is walked as far as it goes:
 *  it is a plugin's, or a session file's. */
template <typename OnId>
inline void forEachIdInAtom(int type, uint8_t* body, size_t size, const OnId& onId, int depth = 0) {
  if (type == kIdsNone || depth > 32) return; // no plugin nests them so deep, and a bad file could end the stack
  const auto idAt = [&](size_t at) {
    uint32_t id = 0;
    std::memcpy(&id, body + at, sizeof(id));
    if (id == 0) return (int) kIdsNone;
    const int is = onId(id);
    std::memcpy(body + at, &id, sizeof(id));
    return is;
  };
  // A whole atom with its header. Returns where the next one is.
  const auto atomAt = [&](size_t at) {
    uint32_t length = 0;
    std::memcpy(&length, body + at, sizeof(length));
    const int is = idAt(at + 4);
    at += sizeof(LV2_Atom);
    if (length > size - at) return size;
    forEachIdInAtom(is, body + at, length, onId, depth + 1);
    const size_t padded = ((size_t) length + 7u) & ~(size_t) 7u;
    return padded < size - at ? at + padded : size;
  };
  size_t at = 0;
  if (type == kIdsUrid) {
    if (size >= sizeof(uint32_t)) idAt(0);
  } else if (type == kIdsTuple) {
    while (size - at >= sizeof(LV2_Atom)) at = atomAt(at);
  } else if (type == kIdsProperty) {
    if (size < sizeof(LV2_Atom_Property_Body)) return;
    idAt(0);
    idAt(4);
    atomAt(8);
  } else if (size >= 8) {
    at = 8; // two words first, in each of the others
    if (type == kIdsVector) {
      uint32_t each = 0;
      std::memcpy(&each, body, sizeof(each));
      const int is = idAt(4);
      if (is == kIdsNone || each == 0) return;
      for (; size - at >= each; at += each) forEachIdInAtom(is, body + at, each, onId, depth + 1);
    } else if (type == kIdsSequence) {
      idAt(0); // the unit, then the padding
      while (size - at >= sizeof(LV2_Atom_Event)) at = atomAt(at + 8);
    } else if (type == kIdsLiteral) {
      idAt(0);
      idAt(4);
    } else {
      if (type != kIdsBlank) idAt(0); // the number of a blank node is nobody's URI
      idAt(4);
      while (size - at >= sizeof(LV2_Atom_Property_Body)) {
        idAt(at);
        idAt(at + 4);
        at = atomAt(at + 8);
      }
    }
  }
}

/** One file's triples added to a bundle-wide document, its blank nodes
 *  renamed apart from every other file's.
 *
 *  A blank node belongs to the file it is written in, and the parser names
 *  every file's _:sonore1, _:sonore2 and on. Merged as they were, the
 *  second port of plugin.ttl and the second blank node of a MOD modgui.ttl
 *  -- which describes the ports again, an lv2:index and lv2:symbol each --
 *  were one node with two indices. Listed first, the GUI's file decided
 *  which: a port was taken for another, and the one it really was never
 *  connected. */
inline void appendScoped(turtle::Document& into, const turtle::Document& from, int scope) {
  const std::string tag = "_:f" + std::to_string(scope) + ".";
  auto scoped = [&](const std::string& node) {
    return node.compare(0, 2, "_:") == 0 ? tag + node.substr(2) : node;
  };
  for (turtle::Triple t : from.triples) {
    t.subject = scoped(t.subject);
    if (!t.objectIsLiteral) t.object = scoped(t.object);
    into.triples.push_back(std::move(t));
  }
}

} // namespace detail

/** The symbol of each control that can be set, in the order of params_. False
 *  when a bundle gives two the same or one none, which the spec does not allow
 *  and which leaves nothing to tell them apart by. */
inline bool Lv2Plugin::settableSymbols(std::vector<std::string>* out) const {
  out->clear();
  std::set<std::string> seen;
  for (size_t i = 0; i < settable_; ++i) {
    const std::string& symbol = params_[i].symbol;
    if (symbol.empty() || !seen.insert(symbol).second) return false;
    out->push_back(symbol);
  }
  return true;
}

inline bool Lv2Plugin::saveState(std::vector<uint8_t>& out) const {
  out.clear();
  // Ports first, then the extension's properties. Length-prefixed rather than
  // terminated, because a stored value is arbitrary bytes and any terminator
  // would eventually appear inside one.
  detail::appendU32(out, (uint32_t) settable_); // a meter is not state
  for (size_t i = 0; i < settable_; ++i) {
    const HostedParam& p = params_[i];
    const float v = wanted_[(size_t) p.id].load(std::memory_order_relaxed);
    const auto* bytes = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), bytes, bytes + sizeof(float));
  }

  std::vector<StateProperty> properties;
  const LV2_State_Interface* state = stateInterface();
  if (state && state->save && handle_) {
    // The extension lets it run beside a run() or a work(), but not beside
    // the instantiation class, which a reset's activate() is in.
    std::lock_guard<std::mutex> alone(saving_);
    state->save(handle_, storeProperty, &properties, LV2_STATE_IS_POD | LV2_STATE_IS_PORTABLE,
                stateFeatures_);
  } else if (!handle_) {
    properties = heldState_; // loaded, not yet given to an instance
  }
  // A setting on its way to the plugin, which knows only the one before. LV2
  // has a plugin keep each under the name it is set by.
  if (!propertyIn_.empty()) {
    for (const Property& p : properties_) {
      if (!p.waiting) continue;
      StateProperty now;
      now.key = p.key;
      now.type = p.atomType;
      const_cast<Lv2Plugin*>(this)->atomBody(p, p.value, now.value);
      const auto kept = std::find_if(properties.begin(), properties.end(),
                                     [&](const StateProperty& s) { return s.key == p.key; });
      if (kept != properties.end()) *kept = std::move(now);
      else if (!handle_) properties.push_back(std::move(now));
    }
  }

  detail::appendU32(out, (uint32_t) properties.size());
  for (const StateProperty& p : properties) {
    // The URI, not the URID. Ids are only stable within one host's lifetime,
    // and a file full of them restores as something else the next time.
    const std::string keyUri = uriFor(p.key);
    const std::string typeUri = uriFor(p.type);
    detail::appendU32(out, (uint32_t) keyUri.size());
    out.insert(out.end(), keyUri.begin(), keyUri.end());
    detail::appendU32(out, (uint32_t) typeUri.size());
    out.insert(out.end(), typeUri.begin(), typeUri.end());
    detail::appendU32(out, (uint32_t) p.value.size());
    out.insert(out.end(), p.value.begin(), p.value.end());
  }

  // Which control each value above is of. The spec lets an update of a plugin
  // add ports and move them about, and says a save file must name a port by its
  // symbol. By place alone, an update with one more control refused every
  // session saved before it. Last, where a build that knows only places does
  // not look.
  std::vector<std::string> symbols;
  if (settableSymbols(&symbols)) {
    out.insert(out.end(), kStateSymbols, kStateSymbols + 4);
    detail::appendU32(out, (uint32_t) symbols.size());
    for (const std::string& symbol : symbols) {
      detail::appendU32(out, (uint32_t) symbol.size());
      out.insert(out.end(), symbol.begin(), symbol.end());
    }
  }
  // lv2:enabled is no parameter here, and a session that left it out came back
  // with the plugin switched on.
  if (hasBypass()) {
    out.insert(out.end(), kStateBypass, kStateBypass + 4);
    detail::appendU32(out, isBypassed() ? 1u : 0u);
  }
  // A choice kept as an atom:URID is a number too, and so is the type of each
  // element of an atom:Vector. The values stay as the plugin gave them, for a
  // build that knows no more; what the numbers in them stand for goes here.
  std::map<uint32_t, std::pair<std::string, int>> ids;
  for (StateProperty& p : properties)
    detail::forEachIdInAtom(detail::idsInAtom(uriFor(p.type)), p.value.data(), p.value.size(), [&](uint32_t& id) {
      const auto added = ids.insert({id, {std::string(), (int) detail::kIdsNone}});
      if (added.second) {
        added.first->second.first = uriFor(id);
        added.first->second.second = detail::idsInAtom(added.first->second.first);
      }
      return added.first->second.second;
    });
  for (auto it = ids.begin(); it != ids.end();) it = it->second.first.empty() ? ids.erase(it) : std::next(it);
  if (!ids.empty()) {
    out.insert(out.end(), kStateIds, kStateIds + 4);
    detail::appendU32(out, (uint32_t) ids.size());
    for (const auto& id : ids) {
      const std::string& uri = id.second.first;
      detail::appendU32(out, id.first);
      detail::appendU32(out, (uint32_t) uri.size());
      out.insert(out.end(), uri.begin(), uri.end());
    }
  }
  return true;
}

inline bool Lv2Plugin::loadState(const uint8_t* data, size_t size) {
  if (!data && size > 0) return false;
  // Read whole, and only then applied. A session file is not this host's
  // to trust: each value went into its port as it was read, so a NaN or
  // 1e30 reached the plugin as a control value -- setParameterValue()
  // clamps, this did not -- and a blob found broken further on returned
  // false with its controls already changed, half a restore reported as
  // none. A NaN is not a value and refuses the blob, as LADSPA's does; a
  // number outside a port's range is held to it, as a host write is.
  size_t pos = 0;
  uint32_t count = 0;
  if (!detail::readU32(data, size, &pos, &count)) return false;
  if (count > (size - pos) / sizeof(float)) return false;
  std::vector<float> values(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (pos + sizeof(float) > size) return false;
    std::memcpy(&values[i], data + pos, sizeof(float));
    pos += sizeof(float);
    if (!(values[i] == values[i])) return false;
  }

  struct Property {
    std::string key, type;
    size_t at, length;
  };
  std::vector<Property> read;
  uint32_t properties = 0;
  // A blob written before this host understood the state extension simply
  // ends after the controls, and that is a restore rather than a failure.
  const bool hasProperties = detail::readU32(data, size, &pos, &properties);
  for (uint32_t i = 0; hasProperties && i < properties; ++i) {
    uint32_t keyLength = 0, typeLength = 0, valueLength = 0;
    if (!detail::readU32(data, size, &pos, &keyLength)) return false;
    if (keyLength > size - pos) return false;
    Property p;
    p.key.assign((const char*) data + pos, keyLength);
    pos += keyLength;
    if (!detail::readU32(data, size, &pos, &typeLength)) return false;
    if (typeLength > size - pos) return false;
    p.type.assign((const char*) data + pos, typeLength);
    pos += typeLength;
    if (!detail::readU32(data, size, &pos, &valueLength)) return false;
    if (valueLength > size - pos) return false;
    p.at = pos;
    p.length = valueLength;
    pos += valueLength;
    read.push_back(std::move(p));
  }

  std::vector<std::string> symbols;
  if (hasProperties && size - pos >= 4 && std::memcmp(data + pos, kStateSymbols, 4) == 0 &&
      settableSymbols(&symbols)) {
    pos += 4;
    uint32_t named = 0;
    if (!detail::readU32(data, size, &pos, &named) || named != count) return false;
    std::map<std::string, float> saved;
    for (uint32_t i = 0; i < named; ++i) {
      uint32_t length = 0;
      if (!detail::readU32(data, size, &pos, &length) || length > size - pos) return false;
      saved.emplace(std::string((const char*) data + pos, length), values[i]);
      pos += length;
    }
    // A control the session does not know goes to its default, as in the
    // other formats, and a value for one that is gone goes nowhere.
    values.clear();
    size_t known = 0;
    for (size_t i = 0; i < symbols.size(); ++i) {
      const auto found = saved.find(symbols[i]);
      if (found != saved.end()) ++known;
      values.push_back(found != saved.end() ? found->second : (float) params_[i].defaultValue);
    }
    if (known == 0 && count > 0 && settable_ > 0) return false; // a blob for a different plugin
  } else if (count != settable_) {
    return false; // a blob for a different plugin, or for another version of it
  }
  // Not in a session from before it was saved, which leaves it as it is.
  uint32_t bypassed = 0;
  bool knowsBypass = false;
  if (hasProperties && size - pos >= 4 && std::memcmp(data + pos, kStateBypass, 4) == 0) {
    pos += 4;
    if (!detail::readU32(data, size, &pos, &bypassed) || bypassed > 1) return false;
    knowsBypass = true;
  }
  // The ids in the values, each with the URI it was of. A session from before
  // they were saved has none, and its values are left as they are.
  struct SavedId {
    std::string uri;
    int type;
    LV2_URID now;
  };
  std::map<uint32_t, SavedId> ids;
  if (hasProperties && size - pos >= 4 && std::memcmp(data + pos, kStateIds, 4) == 0) {
    pos += 4;
    uint32_t named = 0;
    if (!detail::readU32(data, size, &pos, &named)) return false;
    for (uint32_t i = 0; i < named; ++i) {
      uint32_t id = 0, length = 0;
      if (!detail::readU32(data, size, &pos, &id) || !detail::readU32(data, size, &pos, &length) ||
          length > size - pos)
        return false;
      std::string uri((const char*) data + pos, length);
      pos += length;
      const int type = detail::idsInAtom(uri);
      if (!uri.empty()) ids.insert({id, SavedId{std::move(uri), type, 0}});
    }
  }

  presetAt_ = -1;
  detail::dropValues(edits_); // what the plugin said of them until now
  if (knowsBypass) setBypassed(bypassed != 0);
  for (size_t i = 0; i < settable_; ++i) {
    const HostedParam& p = params_[i];
    const double v = values[i];
    const double held = provisional((size_t) p.id)
                            ? v
                            : (v < p.minValue ? p.minValue : (v > p.maxValue ? p.maxValue : v));
    // Into the port at the next block, as every other writer: a block may
    // be running now, and the port is the plugin's to read while it does.
    want((size_t) p.id, (float) held);
    // As the session has it, for a rate that has room for it; and one it does
    // not know follows its default.
    asked_[(size_t) p.id] = v == p.defaultValue ? std::numeric_limits<float>::quiet_NaN() : (float) v;
  }
  if (!hasProperties) return true;

  std::vector<StateProperty> restored;
  for (const Property& p : read) {
    StateProperty sp;
    sp.key = mapUri(this, p.key.c_str());
    sp.type = p.type.empty() ? 0 : mapUri(this, p.type.c_str());
    sp.value.assign(data + p.at, data + p.at + p.length);
    // Mapped when one is met, not all that the file names.
    if (!ids.empty())
      detail::forEachIdInAtom(detail::idsInAtom(p.type), sp.value.data(), sp.value.size(), [&](uint32_t& id) {
        const auto saved = ids.find(id);
        if (saved == ids.end()) return (int) detail::kIdsNone;
        if (saved->second.now == 0) saved->second.now = mapUri(this, saved->second.uri.c_str());
        id = saved->second.now;
        return saved->second.type;
      });
    restored.push_back(std::move(sp));
  }
  applyState(std::move(restored), /*whole=*/true);
  return true;
}

namespace detail {

/** A plugin's author the way lilv finds it: the foaf:name of a doap:maintainer
 *  on the plugin, else of one on the plugin's lv2:project. Empty when the
 *  bundle names nobody. */
inline std::string lv2MaintainerName(const detail::TripleIndex& doc, const std::string& plugin) {
  const std::string doap = "http://usefulinc.com/ns/doap#";
  std::string who = doc.object(plugin, doap + "maintainer");
  if (who.empty()) {
    const std::string project = doc.object(plugin, "http://lv2plug.in/ns/lv2core#project");
    if (!project.empty()) who = doc.object(project, doap + "maintainer");
  }
  return who.empty() ? std::string() : doc.object(who, "http://xmlns.com/foaf/0.1/name");
}

/** Read a bundle's Turtle and describe what is in it, without loading code. */
inline void describeLv2Bundle(const std::string& bundlePath,
                              std::vector<PluginDescription>* found) {
  const std::string manifestPath = bundlePath + "/manifest.ttl";
  std::FILE* file = ::sonore::pathio::open(manifestPath.c_str(), "rb");
  if (!file) return;
  std::string text;
  char buffer[8192];
  size_t got = 0;
  while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, got);
  std::fclose(file);

  turtle::Document manifest;
  // A manifest that will not parse is a bundle a host skips, which is exactly
  // what every other LV2 host does with one.
  if (!turtle::parse(text, bundlePath, &manifest)) return;

  const std::string lv2 = "http://lv2plug.in/ns/lv2core#";
  const std::string rdfs = "http://www.w3.org/2000/01/rdf-schema#";
  const std::string doap = "http://usefulinc.com/ns/doap#";
  const detail::TripleIndex manifestIndex(manifest);
  const std::vector<std::string> subjects = manifest.subjectsOfType(lv2 + "Plugin");

  // A file several plugins share is read once and kept. Read again for each,
  // and searched from its start each time, a bundle of 300 plugins described
  // in one file took seven seconds to scan. One plugin's own file is let go
  // of as soon as it is read, so a bundle is never in memory whole for that.
  struct Read {
    turtle::Document doc;
    std::unique_ptr<detail::TripleIndex> index; // null: missing, or not Turtle
  };
  std::map<std::string, int> uses;
  for (const std::string& subject : subjects)
    for (const std::string& also : manifestIndex.objects(subject, rdfs + "seeAlso")) ++uses[also];
  std::map<std::string, std::unique_ptr<Read>> shared;
  const auto readFile = [&](const std::string& also) {
    std::unique_ptr<Read> read(new Read);
    std::FILE* extra = ::sonore::pathio::open(bundleFile(bundlePath, also).c_str(), "rb");
    if (!extra) return read;
    std::string more;
    while ((got = std::fread(buffer, 1, sizeof(buffer), extra)) > 0) more.append(buffer, got);
    std::fclose(extra);
    if (turtle::parse(more, bundlePath, &read->doc)) read->index.reset(new detail::TripleIndex(read->doc));
    return read;
  };

  for (const std::string& subject : subjects) {
    PluginDescription d;
    d.path = bundlePath;
    d.format = "LV2";
    d.id = subject; // the plugin URI, which is what identifies it everywhere
    d.name = manifestIndex.object(subject, doap + "name");
    d.vendor = lv2MaintainerName(manifestIndex, subject);
    // The categories are lv2core's classes; a doap:Project, which a plugin
    // often is as well, says nothing about what it does. Either file may name
    // them.
    const auto readKind = [&](const detail::TripleIndex& doc) {
      for (const std::string& type :
           doc.objects(subject, "http://www.w3.org/1999/02/22-rdf-syntax-ns#type")) {
        if (type == lv2 + "Plugin" || type.compare(0, lv2.size(), lv2) != 0) continue;
        if ((";" + d.features + ";").find(";" + type + ";") != std::string::npos) continue;
        if (!d.features.empty()) d.features += ";";
        d.features += type;
        if (type.find("Instrument") != std::string::npos) d.isInstrument = true;
      }
    };
    readKind(manifestIndex);

    // The real description usually lives in a second file. Read it for the
    // name, the author and the category, because a manifest is deliberately
    // thin.
    for (const std::string& also : manifestIndex.objects(subject, rdfs + "seeAlso")) {
      std::unique_ptr<Read> own;
      const Read* read = nullptr;
      if (uses[also] > 1) {
        std::unique_ptr<Read>& kept = shared[also];
        if (!kept) kept = readFile(also);
        read = kept.get();
      } else {
        own = readFile(also);
        read = own.get();
      }
      if (!read->index) continue;
      const detail::TripleIndex& doc = *read->index;
      if (d.name.empty()) d.name = doc.object(subject, doap + "name");
      if (d.vendor.empty()) d.vendor = lv2MaintainerName(doc, subject);
      readKind(doc);
    }
    if (d.name.empty()) d.name = subject;
    found->push_back(d);
  }
}

} // namespace detail

/** [main-thread] Load the LV2 plugin a scan described: `description.path`
 *  is the bundle folder and `description.id` the plugin's URI. Reads its
 *  Turtle for ports, presets and interface, and opens its binary; the
 *  instance itself is made in prepare(), at the host's rate. Null when the
 *  bundle cannot be read or declares its ports wrongly, or its binary does
 *  not load or has no plugin by that URI. loadPlugin() calls this for a
 *  format of "LV2". */
inline std::unique_ptr<HostedPlugin> loadLv2(const PluginDescription& description) {
  std::unique_ptr<Lv2Plugin> hosted(new Lv2Plugin());
  hosted->desc_ = description;

  const std::string manifestPath = description.path + "/manifest.ttl";
  std::FILE* file = ::sonore::pathio::open(manifestPath.c_str(), "rb");
  if (!file) return nullptr;
  std::string text;
  char buffer[8192];
  size_t got = 0;
  while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, got);
  std::fclose(file);

  turtle::Document manifest;
  if (!turtle::parse(text, description.path, &manifest)) return nullptr;
  // Every question below goes through an index of its document: asked of
  // the documents themselves, one per triple read, they were 95% of the
  // load (see detail::TripleIndex).
  const detail::TripleIndex manifestIndex(manifest);

  const std::string lv2 = "http://lv2plug.in/ns/lv2core#";
  const std::string rdfs = "http://www.w3.org/2000/01/rdf-schema#";
  const std::string atom = "http://lv2plug.in/ns/ext/atom#";
  const std::string groups = "http://lv2plug.in/ns/ext/port-groups#";

  const std::string binary = manifestIndex.object(description.id, lv2 + "binary");
  if (binary.empty()) return nullptr;

  // Ports come from the seeAlso document; gather every one of them.
  turtle::Document all;
  int files = 0;
  detail::appendScoped(all, manifest, files++);
  // Each file once: read twice, its blank nodes would be two sets of ports.
  std::vector<std::string> merged{manifestPath};
  for (const std::string& also : manifestIndex.objects(description.id, rdfs + "seeAlso")) {
    if (std::find(merged.begin(), merged.end(), also) != merged.end()) continue;
    merged.push_back(also);
    std::FILE* extra =
        ::sonore::pathio::open(detail::bundleFile(description.path, also).c_str(), "rb");
    if (!extra) continue;
    std::string more;
    while ((got = std::fread(buffer, 1, sizeof(buffer), extra)) > 0) more.append(buffer, got);
    std::fclose(extra);
    turtle::Document doc;
    if (!turtle::parse(more, description.path, &doc)) continue;
    detail::appendScoped(all, doc, files++);
  }
  // `all` is whole now, and not added to again.
  const detail::TripleIndex allIndex(all);

  // Every port's lv2:index is a whole number, and together they are 0 to N-1
  // for the N ports the plugin declares, each once -- the core spec's rule,
  // and lilv's. The host sizes its control array by the highest and writes
  // each control at its own: an index of -1, read with atoi, wrote four
  // bytes before that array, in the heap's bookkeeping, and two billion
  // asked for 8 GB. A port with no index, or two ports on one, leaves a port
  // the plugin expects never connected. Such a description is refused, as a
  // missing binary is.
  // A port stated twice -- a port with a URI of its own, listed in two
  // files -- is still one port.
  std::vector<std::string> portNodes;
  // Required is required: one loaded without it may look for it anywhere.
  for (const std::string& feature : allIndex.objects(description.id, lv2 + "requiredFeature"))
    if (!Lv2Plugin::offers(feature) && feature != LV2_STATE__loadDefaultState) return nullptr;

  for (const std::string& node : allIndex.objects(description.id, lv2 + "port"))
    if (std::find(portNodes.begin(), portNodes.end(), node) == portNodes.end())
      portNodes.push_back(node);
  std::vector<char> indexTaken(portNodes.size(), 0);
  int highest = -1;
  for (const std::string& portNode : portNodes) {
    detail::Lv2Port p;
    const std::string index = allIndex.object(portNode, lv2 + "index");
    char* end = nullptr;
    const long number = std::strtol(index.c_str(), &end, 10);
    if (index.empty() || *end != '\0' || number < 0 || number >= (long) portNodes.size() ||
        indexTaken[(size_t) number])
      return nullptr;
    indexTaken[(size_t) number] = 1;
    p.index = (int) number;
    p.symbol = allIndex.object(portNode, lv2 + "symbol");
    p.name = allIndex.object(portNode, lv2 + "name");
    for (size_t at : allIndex.about(portNode)) {
      const turtle::Triple& t = allIndex.at(at);
      if (t.predicate != "http://www.w3.org/1999/02/22-rdf-syntax-ns#type") continue;
      if (t.object == lv2 + "ControlPort") p.isControl = true;
      if (t.object == lv2 + "AudioPort") p.isAudio = true;
      if (t.object == atom + "AtomPort") p.isAtom = true;
      if (t.object == lv2 + "CVPort") p.isCv = true;
      if (t.object == lv2 + "InputPort") p.isInput = true;
      if (t.object == lv2 + "OutputPort") p.isOutput = true;
    }
    const std::string def = allIndex.object(portNode, lv2 + "default");
    const std::string lo = allIndex.object(portNode, lv2 + "minimum");
    const std::string hi = allIndex.object(portNode, lv2 + "maximum");
    if ((p.hasDefault = !def.empty())) p.statedDefault = (float) numtext::parseOr(def, 0.0);
    if ((p.hasMin = !lo.empty())) p.statedMin = (float) numtext::parseOr(lo, 0.0);
    if ((p.hasMax = !hi.empty())) p.statedMax = (float) numtext::parseOr(hi, 0.0);
    bool enumeration = false;
    for (const std::string& property : allIndex.objects(portNode, lv2 + "portProperty")) {
      if (property == lv2 + "integer") p.stepped = true;
      if (property == lv2 + "enumeration") enumeration = true;
      if (property == lv2 + "toggled") p.stepped = p.toggled = true;
      if (property == lv2 + "reportsLatency") p.reportsLatency = true;
      if (property == lv2 + "isSideChain") p.isSidechain = true;
      if (property == lv2 + "sampleRate") p.ofRate = true;
      if (property == "http://lv2plug.in/ns/ext/port-props#notAutomatic") p.notAutomatic = true;
      if (property == "http://lv2plug.in/ns/ext/port-props#notOnGUI") p.notOnGui = true;
    }
    // At a rate to go on with, until prepare() names the real one.
    p.resolveRange(48000.0);
    if (p.isAtom) {
      // Up to 16 MB: past that it is not a size anybody means.
      const double wants = numtext::parseOr(
          allIndex.object(portNode, "http://lv2plug.in/ns/ext/resize-port#minimumSize"), 0.0);
      if (wants > 0.0 && wants <= 16777216.0)
        p.atomBytes = ((size_t) wants + 7) & ~(size_t) 7;
    }
    p.designation = allIndex.object(portNode, lv2 + "designation");
    p.group = allIndex.object(portNode, groups + "group");
    if (!p.group.empty() && !allIndex.object(p.group, groups + "sideChainOf").empty())
      p.isSidechain = true;
    if (!p.group.empty()) {
      p.groupName = allIndex.object(p.group, lv2 + "name");
      if (p.groupName.empty()) p.groupName = allIndex.object(p.group, rdfs + "label");
    }
    bool whole = true;
    for (const std::string& point : allIndex.objects(portNode, lv2 + "scalePoint")) {
      const std::string label = allIndex.object(point, rdfs + "label");
      const std::string value = allIndex.object(point, "http://www.w3.org/1999/02/22-rdf-syntax-ns#value");
      if (value.empty()) continue;
      const float at = (float) numtext::parseOr(value, 0.0);
      if (at != std::floor(at)) whole = false; // with a label or without
      if (!label.empty()) p.scalePoints.emplace_back(at, label);
    }
    // Stepped is whole numbers here, and a choice may be at any: of 0, 0.5 and
    // 1 the middle one was rounded to another.
    if (enumeration && whole) p.stepped = true;
    p.unit = detail::lv2UnitSymbol(allIndex, allIndex.object(portNode, "http://lv2plug.in/ns/extensions/units#unit"));
    for (const std::string& kind : allIndex.objects(portNode, atom + "supports")) {
      p.declaresSupport = true;
      if (kind == LV2_MIDI__MidiEvent) p.supportsMidi = true;
      if (kind == "http://lv2plug.in/ns/ext/patch#Message") p.supportsPatch = true;
      if (kind == SONORE_HOST_LV2_TIME "Position") p.supportsTime = true;
    }
    if (p.index > highest) highest = p.index;
    hosted->ports_.push_back(p);
  }
  if (highest < 0) return nullptr; // a plugin with no ports is not one
  // By number, whatever order the file lists them in: that is which is left.
  std::sort(hosted->ports_.begin(), hosted->ports_.end(),
            [](const detail::Lv2Port& a, const detail::Lv2Port& b) { return a.index < b.index; });
  // A plugin may name its main group. Then the others are not it.
  for (const bool input : {true, false}) {
    const std::string main =
        allIndex.object(description.id, groups + (input ? "mainInput" : "mainOutput"));
    bool named = false;
    for (const detail::Lv2Port& p : hosted->ports_)
      if (p.isAudio && p.isInput == input && !main.empty() && p.group == main) named = true;
    for (detail::Lv2Port& p : hosted->ports_)
      if (named && p.isAudio && p.isInput == input && p.group != main) p.isSidechain = true;
    // And where it names none, a group other than the first port's is not it
    // either: the right channel of a mono plugin was its first extra output.
    const detail::Lv2Port* first = nullptr;
    for (detail::Lv2Port& p : hosted->ports_) {
      if (!p.isAudio || p.isInput != input || p.isSidechain) continue;
      if (!first) first = &p;
      else if (!p.group.empty() && p.group != first->group) p.isSidechain = true;
    }
  }
  hosted->layOut(2);

  hosted->controls_.assign((size_t) highest + 1, 0.0f);
  hosted->asked_.assign((size_t) highest + 1, std::numeric_limits<float>::quiet_NaN());
  hosted->outputControl_.assign(hosted->controls_.size(), 0);
  hosted->reported_.reset(new std::atomic<float>[hosted->controls_.size()]);
  hosted->wanted_.reset(new std::atomic<float>[hosted->controls_.size()]);
  for (size_t i = 0; i < hosted->controls_.size(); ++i) {
    hosted->reported_[i].store(0.0f);
    hosted->wanted_[i].store(0.0f);
  }
  for (const detail::Lv2Port& p : hosted->ports_)
    if (p.isControl && p.isOutput && !p.isInput) hosted->outputControl_[(size_t) p.index] = 1;

  // The ports the host drives rather than the user -- the latency it reads,
  // the switch that is its bypass, freewheeling -- known by what the bundle
  // DESIGNATES them, as the specification and lilv know them, and only then
  // by symbol. A symbol is the bundle's own choice: the DPF framework writes
  // "lv2_latency" and "lv2_enabled", and matched by symbol alone such a
  // plugin reported no latency -- a graph went on summing it uncompensated
  // with its dry branch -- had no bypass, and listed the host's switches
  // among the user's parameters. A bundle that designates nothing is read
  // by symbol, as it always was.
  int latencyPort = -1, enabledPort = -1, freewheelPort = -1;
  for (const detail::Lv2Port& p : hosted->ports_) {
    if (!p.isControl) continue;
    if (p.isOutput && latencyPort < 0 && (p.designation == lv2 + "latency" || p.reportsLatency))
      latencyPort = p.index;
    if (p.isInput && enabledPort < 0 && p.designation == lv2 + "enabled") enabledPort = p.index;
    if (p.isInput && freewheelPort < 0 && p.designation == lv2 + "freeWheeling") freewheelPort = p.index;
  }
  for (const detail::Lv2Port& p : hosted->ports_) {
    if (!p.isControl) continue;
    if (p.isOutput && latencyPort < 0 && p.symbol == "latency") latencyPort = p.index;
    if (p.isInput && enabledPort < 0 && p.symbol == "enabled") enabledPort = p.index;
    if (p.isInput && freewheelPort < 0 && p.symbol == "freewheel") freewheelPort = p.index;
  }
  hosted->latencyPort_ = latencyPort;
  hosted->enabledPort_ = enabledPort;
  hosted->freewheelPort_ = freewheelPort;

  for (const detail::Lv2Port& p : hosted->ports_) {
    if (p.isControl) {
      hosted->controls_[(size_t) p.index] = p.defaultValue;
      hosted->wanted_[(size_t) p.index].store(p.defaultValue);
    }
    if (p.isAudio && p.isInput) hosted->audioIn_.push_back(p.index);
    if (p.isAudio && p.isOutput) hosted->audioOut_.push_back(p.index);
    if (p.isAudio && p.isOutput && !p.isSidechain) ++hosted->mainOuts_;
    // Input control ports are the plugin's PARAMETERS. The host's own --
    // enabled, freewheel -- are its machinery and belong in a user's
    // parameter list no more than a bypass button does.
    if (p.isControl && p.isInput && p.index != enabledPort && p.index != freewheelPort) {
      HostedParam hp;
      hp.id = (uint32_t) p.index;
      hp.name = p.name.empty() ? p.symbol : p.name;
      hp.symbol = p.symbol;
      hp.minValue = p.minValue;
      hp.maxValue = p.maxValue;
      hp.defaultValue = p.defaultValue;
      hp.stepped = p.stepped;
      hp.automatable = !p.notAutomatic;
      hp.hidden = p.notOnGui;
      hosted->params_.push_back(hp);
    }
  }
  hosted->settable_ = hosted->params_.size();
  // Its output controls -- a gain reduction, a tuner -- are parameters too:
  // the read-only kind. After the ones that can be set, whose places a saved
  // state goes by. Not the latency, which latencySamples() answers.
  for (const detail::Lv2Port& p : hosted->ports_) {
    if (!p.isControl || !p.isOutput || p.isInput || p.index == latencyPort) continue;
    HostedParam hp;
    hp.id = (uint32_t) p.index;
    hp.name = p.name.empty() ? p.symbol : p.name;
    hp.symbol = p.symbol;
    hp.minValue = p.minValue;
    hp.maxValue = p.maxValue;
    hp.defaultValue = p.defaultValue;
    hp.stepped = p.stepped;
    hp.readOnly = true;
    hp.automatable = false;
    hp.hidden = p.notOnGui;
    hosted->params_.push_back(hp);
  }
  hosted->paramIndex_.build(hosted->params_);
  hosted->readProperties(allIndex);
  // A plugin with no defaults of its own code's says them here, and starts
  // from nothing if they are not restored: a sampler without its first sample.
  {
    bool required = false, wants = false;
    for (const char* list : {"requiredFeature", "optionalFeature"})
      for (const std::string& feature : allIndex.objects(description.id, lv2 + list))
        if (feature == LV2_STATE__loadDefaultState) {
          wants = true;
          required = required || list[0] == 'r';
        }
    if (wants) {
      Lv2Plugin::BundleState state = hosted->readBundleState(allIndex, description.id);
      hosted->defaultState_ = !state.unreadable && !state.properties.empty();
      if (required && !hosted->defaultState_) return nullptr;
      if (hosted->defaultState_) hosted->applyState(std::move(state.properties), /*whole=*/true);
      for (auto& p : hosted->properties_) p.changed = false; // how it starts is no news
    }
  }

  // Which atom port MIDI goes in and comes out of: the one that says it
  // carries midi:MidiEvent, else the first that says nothing of what it
  // carries. It was simply the LAST atom port each way, which was the MIDI
  // one only because of the order a TTL happened to list them in; a port
  // that names what it supports, and MIDI is not it, is never chosen.
  auto midiPort = [&](bool input) {
    int unspoken = -1;
    for (const detail::Lv2Port& p : hosted->ports_) {
      if (!p.isAtom || (input ? !p.isInput : (!p.isOutput || p.isInput))) continue;
      if (p.supportsMidi) return p.index;
      if (!p.declaresSupport && unspoken < 0) unspoken = p.index;
    }
    return unspoken;
  };
  hosted->atomInPort_ = midiPort(true);
  for (const detail::Lv2Port& p : hosted->ports_)
    if (p.isAtom && p.isInput && p.supportsTime && hosted->timePort_ < 0) hosted->timePort_ = p.index;
  hosted->atomOutPort_ = midiPort(false);

  // ── Factory presets, which LV2 keeps in the RDF rather than in the code ──
  //
  // The manifest announces each pset:Preset that applies to this plugin and
  // says which file defines it; the file holds the port values. That split is
  // deliberate on the plugin's side -- a host scanning a hundred bundles
  // should not read every preset of every one of them -- and it means finding
  // out what a preset DOES costs a second parse, done here once at load.
  {
    const std::string pset = "http://lv2plug.in/ns/ext/presets#";
    const std::string rdfType = "http://www.w3.org/1999/02/22-rdf-syntax-ns#type";

    // Symbol -> port index, because a preset names ports the way a human
    // wrote them and the control vector is indexed by number.
    std::map<std::string, int> bySymbol;
    for (const detail::Lv2Port& p : hosted->ports_)
      if (p.isControl && p.isInput) bySymbol[p.symbol] = p.index;

    for (const auto& t : manifest.triples) {
      if (t.predicate != rdfType || t.object != pset + "Preset") continue;
      // appliesTo is not optional here: one bundle can hold several plugins,
      // and a preset for the other one is not this one's to show.
      bool applies = false;
      for (const std::string& to : manifestIndex.objects(t.subject, lv2 + "appliesTo"))
        if (to == description.id) applies = true;
      if (!applies) continue;

      detail::Lv2Preset preset;
      preset.uri = t.subject;
      preset.name = manifestIndex.object(t.subject, rdfs + "label");
      if (preset.name.empty()) preset.name = t.subject;
      hosted->presets_.push_back(preset);
    }

    // The values, from whichever document actually carries them. A preset
    // defined inline in the manifest needs no second read; the usual case
    // points at presets.ttl through its own seeAlso. Each document parsed is
    // indexed beside it; a map's elements stay where they are, so the index
    // keeps pointing at its document.
    std::map<std::string, turtle::Document> parsed;
    std::map<std::string, detail::TripleIndex> parsedIndex;
    for (detail::Lv2Preset& preset : hosted->presets_) {
      std::vector<const detail::TripleIndex*> sources;
      sources.push_back(&manifestIndex);
      for (const std::string& also : manifestIndex.objects(preset.uri, rdfs + "seeAlso")) {
        auto it = parsedIndex.find(also);
        if (it == parsedIndex.end()) {
          std::FILE* extra =
              ::sonore::pathio::open(detail::bundleFile(description.path, also).c_str(), "rb");
          if (!extra) continue;
          std::string more;
          while ((got = std::fread(buffer, 1, sizeof(buffer), extra)) > 0) more.append(buffer, got);
          std::fclose(extra);
          turtle::Document doc;
          if (!turtle::parse(more, description.path, &doc)) continue;
          const auto stored = parsed.insert(std::make_pair(also, std::move(doc))).first;
          it = parsedIndex.insert(std::make_pair(also, detail::TripleIndex(stored->second))).first;
        }
        sources.push_back(&it->second);
      }

      for (const detail::TripleIndex* doc : sources) {
        for (const std::string& portNode : doc->objects(preset.uri, lv2 + "port")) {
          const std::string symbol = doc->object(portNode, lv2 + "symbol");
          const std::string value = doc->object(portNode, pset + "value");
          if (symbol.empty() || value.empty()) continue;
          auto found = bySymbol.find(symbol);
          if (found == bySymbol.end()) continue; // a port this build does not have
          preset.values.push_back(std::make_pair(found->second, (float) numtext::parseOr(value, 0.0)));
        }
        if (!preset.values.empty()) break;
      }
      hosted->presetState_.emplace_back();
      for (const detail::TripleIndex* doc : sources) {
        Lv2Plugin::BundleState& state = hosted->presetState_.back();
        if (state.properties.empty() && !state.unreadable) state = hosted->readBundleState(*doc, preset.uri);
      }
    }
  }

  // -- The interface the bundle ships, if it ships one this platform can use --
  //
  // ui:ui points at a node; the node says what KIND it is and which binary
  // carries it. The kind matters more than it looks: a bundle built for X11
  // declares ui:X11UI, and embedding that into an HWND would produce a window
  // that never draws. Better to report no editor than a broken one.
  {
    const std::string ui = "http://lv2plug.in/ns/extensions/ui#";
    const std::string rdfType = "http://www.w3.org/1999/02/22-rdf-syntax-ns#type";
    for (const std::string& uiNode : allIndex.objects(description.id, ui + "ui")) {
      bool rightKind = false;
      for (size_t at : allIndex.about(uiNode)) {
        const turtle::Triple& t = allIndex.at(at);
        if (t.predicate == rdfType && t.object == detail::nativeLv2UiType()) rightKind = true;
      }
      if (!rightKind) continue;
      // lv2:binary, as the extension now has it, or its own ui:binary, which it
      // calls deprecated and hosts still have to know. Only that one was, and
      // an interface written since had no editor here.
      std::string uiBinary = allIndex.object(uiNode, lv2 + "binary");
      if (uiBinary.empty()) uiBinary = allIndex.object(uiNode, ui + "binary");
      // It may keep the rest in a file of its own. One that requires what
      // openEditor() does not give it is no more an editor than one for another
      // window system.
      std::vector<std::string> required = allIndex.objects(uiNode, lv2 + "requiredFeature");
      for (const std::string& also : allIndex.objects(uiNode, rdfs + "seeAlso")) {
        std::FILE* extra =
            ::sonore::pathio::open(detail::bundleFile(description.path, also).c_str(), "rb");
        if (!extra) continue;
        std::string more;
        while ((got = std::fread(buffer, 1, sizeof(buffer), extra)) > 0) more.append(buffer, got);
        std::fclose(extra);
        turtle::Document doc;
        if (!turtle::parse(more, description.path, &doc)) continue;
        for (const std::string& wanted : doc.objects(uiNode, lv2 + "requiredFeature"))
          required.push_back(wanted);
        for (const char* named : {"http://lv2plug.in/ns/lv2core#binary", "http://lv2plug.in/ns/extensions/ui#binary"})
          if (uiBinary.empty()) uiBinary = doc.object(uiNode, named);
      }
      if (uiBinary.empty()) continue;
      bool possible = true;
      for (const std::string& wanted : required) possible = possible && Lv2Plugin::offersUi(wanted);
      if (!possible) continue;
      hosted->uiUri_ = uiNode;
      // The same treatment lv2:binary gets: the parser resolved it against
      // the bundle, and the leaf goes back on this side of the separator.
      hosted->uiBinary_ = detail::bundleFile(description.path, uiBinary);
      break;
    }
  }
  // An interface and a plugin with atom ports talk in atoms, through two
  // queues openEditor() makes the first time (see there). Decided here, by
  // mapping the URI they travel under: nonzero means the queues are wanted.
  if (hosted->hasEditor()) {
    bool atoms = false;
    for (const detail::Lv2Port& p : hosted->ports_)
      if (p.isAtom) atoms = true;
    if (atoms)
      hosted->uridEventTransfer_ = Lv2Plugin::mapUri(hosted.get(), LV2_ATOM__eventTransfer);
  }

  hosted->lib_ = detail::openLib(detail::bundleFile(description.path, binary).c_str());
  if (!hosted->lib_) return nullptr;
  auto entry = (const LV2_Descriptor* (*) (uint32_t)) detail::libSymbol(hosted->lib_, "lv2_descriptor");
  if (!entry) return nullptr;
  for (uint32_t i = 0;; ++i) {
    const LV2_Descriptor* d = entry(i);
    if (!d) break;
    if (d->URI && description.id == d->URI) {
      hosted->descriptor_ = d;
      break;
    }
  }
  if (!hosted->descriptor_) return nullptr;
  return std::unique_ptr<HostedPlugin>(hosted.release());
}

#endif // SONORE_HOST_LV2

// ── The LADSPA side ──────────────────────────────────────────────────────────
//
// LV2's predecessor, and still what a good number of Linux effects ship as.
// Always compiled in, unlike VST3 and LV2: its ABI is a few structs and one
// symbol, declared in ladspa_abi.h from the specification, so there is no SDK
// to vendor and nothing to gate on.
//
// What the format cannot say, this host does not invent. LADSPA has no MIDI,
// no state beyond its control ports, no presets, no bypass, no editor and no
// notion of a vendor's version: each of those answers "none" here, which is
// the truth about the plugin rather than a gap in the host.

class LadspaPlugin;
inline std::unique_ptr<HostedPlugin> loadLadspa(const PluginDescription& description);

/** One LADSPA plugin, driven through the same interface as the other three. */
class LadspaPlugin final : public HostedPlugin {
public:
  /** [main-thread, audio stopped] Deactivate and clean up the instance,
   *  then close the library. */
  ~LadspaPlugin() override { unload(); }

  const PluginDescription& description() const override { return desc_; }
  bool isValid() const override { return descriptor_ != nullptr; }

  /**
   * Instantiate at this rate, size every buffer, connect every port, activate.
   *
   * The rate is an argument to instantiate() in LADSPA -- an instance is for
   * one rate for life -- so every prepare makes a new instance, as LV2 does.
   * The control values survive it: they are the host's, held here, and the
   * new instance is connected to the same storage.
   */
  bool prepare(double sampleRate, uint32_t maxBlockSize, uint32_t numChannels = 2) override {
    if (!descriptor_ || !descriptor_->instantiate || !descriptor_->connect_port ||
        !descriptor_->run)
      return false;
    // LADSPA takes the rate as an unsigned long, 32 bits on Windows: a rate
    // past it, or an infinite one, was cast to it, which is undefined. It is
    // refused before the instance there is goes, as nothing can run at it.
    if (sampleRate >= (double) (std::numeric_limits<unsigned long>::max)()) return false;
    const bool first = !handle_;
    for (size_t i = 0; handle_ && i < params_.size(); ++i) { // automation moved it since
      const float now = values_[i].load(std::memory_order_relaxed);
      if (now != (float) clampParam(params_[i], asked_[i])) asked_[i] = now;
    }
    destroyInstance();
    (void) numChannels; // every audio port gets a buffer of its own; see process()
    maxBlock_ = maxBlockSize > 0 ? maxBlockSize : 1;
    const unsigned long rate = sampleRate > 0.0 ? (unsigned long) (sampleRate + 0.5) : 48000ul;
    // Bounds given as fractions of the rate are only numbers once there IS a
    // rate. They were worked out against a provisional one at load so a host
    // could list the parameters before preparing; now they are made true.
    if (rate != rateForBounds_) {
      rateForBounds_ = rate;
      buildParameters();
    } else if (first) {
      settleValues(); // set while the bounds were nobody's yet
    }

    handle_ = descriptor_->instantiate(descriptor_, rate);
    if (!handle_) return false;

    audio_.assign((size_t) (audioIn_.size() + audioOut_.size()) * maxBlock_, 0.0f);
    connectAudio(0);
    // EVERY control port, outputs included. A plugin may write to any port it
    // declared and is entitled to a valid pointer for each; leaving the
    // outputs unconnected is how a host crashes a plugin that did nothing
    // wrong.
    for (unsigned long port = 0; port < descriptor_->portCount; ++port)
      if (descriptor_->portDescriptors[port] & ladspa::kPortControl)
        descriptor_->connect_port(handle_, port, &controls_[(size_t) port]);
    copyControlsIn();

    if (descriptor_->activate) descriptor_->activate(handle_);
    active_ = true;

    // One silent sample, so a plugin that reports latency has reported it by
    // the time a host asks -- which is straight after prepare, to lay the
    // track out. The same reason, and the same cost, as the LV2 side.
    if (latencyPort_ >= 0) {
      std::fill(audio_.begin(), audio_.end(), 0.0f);
      descriptor_->run(handle_, 1);
      publishLatency();
    }
    layAutomation();
    return true;
  }

  /** deactivate() only after activate(), as the specification pairs them. */
  void release() override {
    if (active_ && handle_ && descriptor_ && descriptor_->deactivate)
      descriptor_->deactivate(handle_);
    active_ = false;
  }

  /** LADSPA's reset is the activate pair: "activate ... resets the plugin's
   *  state", and deactivate must come first. */
  void reset() override {
    if (!handle_ || !descriptor_ || !active_) return;
    if (descriptor_->deactivate) descriptor_->deactivate(handle_);
    if (descriptor_->activate) descriptor_->activate(handle_);
  }

  /**
   * [audio-thread] Copy in, run, copy out. Nothing allocates: every buffer was
   * sized in prepare().
   *
   * Channel c feeds audio input port c and silence feeds the rest. Output
   * channel c comes from output port c, and a channel past the last port
   * repeats the last one -- so a MONO effect on a stereo track is heard on
   * both sides rather than leaving the right channel silent, which is what a
   * user means by putting it there. A plugin with no audio output at all (an
   * analyser) leaves the signal as it found it.
   */
  void process(AudioBlock<float>& io, const MidiBuffer* midi = nullptr) override {
    (void) midi; // LADSPA has no event input of any kind
    const MovesOver over{moves_};
    if (!handle_ || !active_) return;
    const size_t frames = io.getNumSamples();
    if (frames == 0 || frames > maxBlock_) return;
    const size_t chans = io.getNumChannels();

    for (size_t k = 0; k < audioIn_.size(); ++k) {
      float* dst = audio_.data() + k * maxBlock_;
      const size_t from = chans == 1 ? 0 : k; // mono is heard on every channel
      if (from < chans) std::memcpy(dst, io.getChannelPointer(from), frames * sizeof(float));
      else std::memset(dst, 0, frames * sizeof(float));
    }
    // Once, or in parts, each from where a control moves to where the next
    // does: a control port has one value for a run.
    size_t moved = 0;
    for (uint32_t from = 0, to = 0; from < (uint32_t) frames; from = to) {
      to = partFrom(from, (uint32_t) frames, moved, [&](const Move& m) {
        values_[(size_t) m.index].store((float) spans_[(size_t) m.index].plain(m.value), std::memory_order_relaxed);
      });
      copyControlsIn();
      if (from > 0) connectAudio(from);
      descriptor_->run(handle_, (unsigned long) (to - from));
    }
    if (moved > 0) connectAudio(0);
    publishLatency();

    if (audioOut_.empty()) return;
    for (size_t c = 0; c < chans; ++c) {
      const size_t k = c < audioOut_.size() ? c : audioOut_.size() - 1;
      std::memcpy(io.getChannelPointer(c), audio_.data() + (audioIn_.size() + k) * maxBlock_,
                  frames * sizeof(float));
    }
  }

  /** [audio-thread, or as it is prepared] Every audio port `from` samples
   *  into its buffer. LADSPA lets a port be connected again between runs. */
  void connectAudio(size_t from) {
    for (size_t k = 0; k < audioIn_.size(); ++k)
      descriptor_->connect_port(handle_, audioIn_[k], audio_.data() + k * maxBlock_ + from);
    for (size_t k = 0; k < audioOut_.size(); ++k)
      descriptor_->connect_port(handle_, audioOut_[k],
                                audio_.data() + (audioIn_.size() + k) * maxBlock_ + from);
  }
  /** The output control port called "latency", by the convention every
   *  Linux host follows: LADSPA itself has no latency field. */
  uint32_t latencySamples() const override {
    const float v = latency_.load(std::memory_order_relaxed);
    return v > 0.0f && v < 1.0e9f ? (uint32_t) (v + 0.5f) : 0u;
  }
  uint32_t tailSamples() const override { return 0; }
  bool acceptsMidi() const override { return false; }
  bool hasAudioInput() const override { return !audioIn_.empty(); }
  bool takeParameterInfoChanged() override {
    const bool changed = infoChanged_;
    infoChanged_ = false;
    return changed;
  }

  int numParameters() const override { return (int) params_.size(); }
  const HostedParam& parameter(int index) const override { return params_[(size_t) index]; }

  double parameterValue(int index) const override {
    if (index < 0 || index >= numParameters()) return 0.0;
    return (double) values_[(size_t) index].load(std::memory_order_relaxed);
  }

  /** [main-thread] Held in an atomic and copied into the port before the next
   *  run(), rather than written into the port itself: the port is a float the
   *  plugin reads during run() on the audio thread, and a store into it from
   *  here is a data race even when it happens to work. */
  bool setParameterValue(int index, double value) override {
    if (index < 0 || index >= numParameters() || !(value == value)) return false;
    const double held = clampParam(params_[(size_t) index], value);
    const bool open = provisional((size_t) index);
    asked_[(size_t) index] = open ? value : held;
    values_[(size_t) index].store((float) asked_[(size_t) index], std::memory_order_relaxed);
    return true;
  }

  std::string parameterText(int index, double value) const override {
    if (index < 0 || index >= numParameters()) return std::string();
    const HintFlags& f = flags_[(size_t) index];
    if (f.toggled) return value > 0.0 ? "On" : "Off";
    char buffer[48];
    if (f.integer) {
      std::snprintf(buffer, sizeof(buffer), "%lld", (long long) std::llround(value));
      return buffer;
    }
    numtext::format(buffer, sizeof(buffer), value, "%.4g");
    return buffer;
  }

  /**
   * The control inputs, keyed by PORT INDEX rather than by position.
   *
   * That is the whole of a LADSPA plugin's state -- there is no other channel
   * for it -- and a port index is the one thing about a control that the
   * specification fixes for good. A plugin that gains a control in an update
   * keeps every old port's index, so a session saved before restores what it
   * had and leaves the new one at its default.
   */
  bool saveState(std::vector<uint8_t>& out) const override {
    out.clear();
    const char magic[4] = {'L', 'D', 'S', 'P'};
    out.insert(out.end(), magic, magic + 4);
    putU32(out, 1); // version
    putU32(out, (uint32_t) params_.size());
    for (size_t i = 0; i < params_.size(); ++i) {
      putU32(out, params_[i].id);
      const float v = values_[i].load(std::memory_order_relaxed);
      uint32_t bits = 0;
      std::memcpy(&bits, &v, sizeof(bits));
      putU32(out, bits);
    }
    return true;
  }

  bool loadState(const uint8_t* data, size_t size) override {
    std::vector<std::pair<uint32_t, float>> decoded;
    if (!decodeState(data, size, &decoded)) return false;
    // Everything not in the blob goes to its default, which is what the
    // other formats do with a session that predates a control.
    for (size_t i = 0; i < params_.size(); ++i) {
      const double def = params_[i].defaultValue;
      double v = def;
      for (const auto& entry : decoded)
        if (entry.first == params_[i].id) v = (double) entry.second;
      // As the session has it, for a rate with room for it; at its default,
      // it goes on following that.
      asked_[i] = v == (double) (float) def ? std::numeric_limits<double>::quiet_NaN() : v;
      values_[i].store((float) (provisional(i) ? v : clampParam(params_[i], v)), std::memory_order_relaxed);
    }
    return true;
  }

  /**
   * Read a saved blob without applying it. Separate, and static, so the
   * parser of something that arrives from a session FILE can be fed every
   * malformed input there is without a plugin binary to hand.
   *
   * False for anything that is not exactly one well-formed blob: a refused
   * restore is reported, where half of one would be applied in silence.
   */
  static bool decodeState(const uint8_t* data, size_t size,
                          std::vector<std::pair<uint32_t, float>>* out) {
    if (!out) return false;
    out->clear();
    if (!data || size < 12 || std::memcmp(data, "LDSP", 4) != 0) return false;
    size_t pos = 4;
    uint32_t version = 0, count = 0;
    if (!getU32(data, size, &pos, &version) || version != 1) return false;
    if (!getU32(data, size, &pos, &count)) return false;
    // Compared against what is LEFT, so a count of four billion is refused
    // before a single entry is reserved for it.
    if (count > (size - pos) / 8) return false;
    out->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t port = 0, bits = 0;
      if (!getU32(data, size, &pos, &port) || !getU32(data, size, &pos, &bits)) return false;
      float v = 0.0f;
      std::memcpy(&v, &bits, sizeof(v));
      // A NaN is not a value; the loader would clamp it into the range and
      // call that a restore.
      if (!(v == v)) return false;
      out->push_back({port, v});
    }
    return pos == size;
  }

  const MidiBuffer& producedMidi() const override { return produced_; }

  // None of these exist in the format. See the section comment.
  bool setBypassed(bool) override { return false; }
  bool isBypassed() const override { return false; }
  bool hasBypass() const override { return false; }
  int numPresets() const override { return 0; }
  std::string presetName(int) const override { return std::string(); }
  bool loadPreset(int) override { return false; }
  size_t drainParameterEdits(std::vector<ParamEdit>&) override { return 0; }
  bool hasEditor() const override { return false; }
  bool openEditor(void*) override { return false; }
  void closeEditor() override {}
  void idleEditor() override {}
  bool editorSize(uint32_t&, uint32_t&) const override { return false; }
  bool setEditorScale(double) override { return false; }

  /** The plugin's own description of itself: its properties, for a host that
   *  wants to honour kPropertyInplaceBroken or check kPropertyHardRtCapable. */
  const ladspa::Descriptor* ladspaDescriptor() const { return descriptor_; }

  /**
   * One control port's range and default, as the specification defines them.
   * Public and static so the rules -- the "low" default is a quarter of the
   * way up, geometrically when the hint says logarithmic; bounds given as a
   * fraction of the sample rate are multiplied by it -- are a test rather than
   * something checked by loading a plugin that happens to use each one.
   */
  static HostedParam describePort(const ladspa::PortRangeHint& hint, double sampleRate) {
    HostedParam p;
    const int h = hint.hintDescriptor;
    const bool toggled = (h & ladspa::kHintToggled) != 0;
    const bool log = (h & ladspa::kHintLogarithmic) != 0;
    const double scale = (h & ladspa::kHintSampleRate) ? sampleRate : 1.0;
    // A bound that is not a usable number is no bound. The struct is read out
    // of somebody else's binary, and a NaN taken as a bound turns every clamp
    // after it into a pass-through. Past a billion is not usable either: no
    // control means it, and at 1e30 the range a one-sided bound is given
    // below, lo + 1, IS lo -- the fuzzer found that empty range.
    auto finite = [](double v) { return v == v && std::fabs(v) < 1.0e9; };
    const bool below = (h & ladspa::kHintBoundedBelow) != 0 && finite((double) hint.lowerBound * scale);
    const bool above = (h & ladspa::kHintBoundedAbove) != 0 && finite((double) hint.upperBound * scale);
    double lo = below ? (double) hint.lowerBound * scale : 0.0;
    double hi = above ? (double) hint.upperBound * scale : 1.0;
    if (toggled) {
      lo = 0.0;
      hi = 1.0;
    } else {
      // A range the plugin did not bound on one side gets one that contains
      // the side it did -- a host has to draw SOMETHING, and a slider whose
      // top is below its bottom is not something.
      if (!below && above) lo = (std::min)(0.0, hi - 1.0);
      if (below && !above) hi = (std::max)(lo + 1.0, 1.0);
      if (!(hi > lo)) hi = lo + 1.0;
    }
    p.minValue = lo;
    p.maxValue = hi;
    p.stepped = toggled || (h & ladspa::kHintInteger) != 0;

    // A geometric mean needs two positive ends. Where the plugin asked for a
    // logarithmic default over a range touching zero, the arithmetic one is
    // the nearest thing that is still a number.
    const bool geometric = log && lo > 0.0 && hi > 0.0;
    auto between = [&](double towardHigh) {
      return geometric ? std::exp(std::log(lo) * (1.0 - towardHigh) + std::log(hi) * towardHigh)
                       : lo * (1.0 - towardHigh) + hi * towardHigh;
    };
    double def = lo;
    switch (h & ladspa::kHintDefaultMask) {
      case ladspa::kHintDefaultMinimum: def = lo; break;
      case ladspa::kHintDefaultLow: def = between(0.25); break;
      case ladspa::kHintDefaultMiddle: def = between(0.5); break;
      case ladspa::kHintDefaultHigh: def = between(0.75); break;
      case ladspa::kHintDefaultMaximum: def = hi; break;
      case ladspa::kHintDefault0: def = 0.0; break;
      case ladspa::kHintDefault1: def = 1.0; break;
      case ladspa::kHintDefault100: def = 100.0; break;
      case ladspa::kHintDefault440: def = 440.0; break;
      default:
        // No default named. The bottom of the range, or zero where zero is
        // inside it -- a gain or a mix control left at its minimum is silence.
        def = (lo <= 0.0 && hi >= 0.0) ? 0.0 : lo;
        break;
    }
    if (p.stepped) def = std::floor(def + 0.5);
    p.defaultValue = def < lo ? lo : (def > hi ? hi : def);
    return p;
  }

private:
  friend std::unique_ptr<HostedPlugin> loadLadspa(const PluginDescription&);

  /** The LADSPA range hints that change how a control is shown: a toggle is
   *  a switch, an integer control steps. */
  struct HintFlags {
    bool toggled = false;
    bool integer = false;
    bool ofRate = false;
  };

  static double clampParam(const HostedParam& p, double v) {
    if (!(v == v)) return p.defaultValue;
    v = v < p.minValue ? p.minValue : (v > p.maxValue ? p.maxValue : v);
    return p.stepped ? std::floor(v + 0.5) : v;
  }

  /** The parameter list: every CONTROL INPUT, in port order. Rebuilt when
   *  the rate changes because a rate-relative bound is a different number at
   *  each rate; values already set are kept, clamped into the new range. */
  void buildParameters() {
    for (const HintFlags& f : flags_) infoChanged_ = infoChanged_ || f.ofRate;
    params_.clear();
    flags_.clear();
    for (unsigned long port = 0; port < descriptor_->portCount; ++port) {
      const int pd = descriptor_->portDescriptors[port];
      if (!(pd & ladspa::kPortControl) || !(pd & ladspa::kPortInput)) continue;
      ladspa::PortRangeHint hint{0, 0.0f, 0.0f};
      if (descriptor_->portRangeHints) hint = descriptor_->portRangeHints[port];
      HostedParam p = describePort(hint, (double) rateForBounds_);
      p.id = (uint32_t) port;
      p.name = descriptor_->portNames && descriptor_->portNames[port] ? descriptor_->portNames[port]
                                                                      : std::string();
      params_.push_back(p);
      HintFlags f;
      f.toggled = (hint.hintDescriptor & ladspa::kHintToggled) != 0;
      f.integer = (hint.hintDescriptor & ladspa::kHintInteger) != 0;
      f.ofRate = (hint.hintDescriptor & ladspa::kHintSampleRate) != 0;
      flags_.push_back(f);
    }
    asked_.resize(params_.size(), std::numeric_limits<double>::quiet_NaN());
    if (!values_) values_.reset(new std::atomic<float>[params_.size() > 0 ? params_.size() : 1]);
    settleValues();
  }
  /** Each value inside its range, by what was asked and not by what the range
   *  of another rate left of it; one nobody set at its default. */
  void settleValues() {
    for (size_t i = 0; i < params_.size(); ++i) // NaN is no value, which clampParam makes the default
      values_[i].store((float) clampParam(params_[i], asked_[i]), std::memory_order_relaxed);
  }
  /** Is this range worked out for a rate nobody has asked for yet? */
  bool provisional(size_t index) const { return !handle_ && flags_[index].ofRate; }

  /** [audio-thread] The host's values into the ports the plugin reads. */
  void copyControlsIn() {
    for (size_t i = 0; i < params_.size(); ++i)
      controls_[(size_t) params_[i].id] = values_[i].load(std::memory_order_relaxed);
  }

  /** [audio-thread] What the plugin wrote to its latency port, for the main
   *  thread to read without racing the next run(). */
  void publishLatency() {
    if (latencyPort_ >= 0)
      latency_.store(controls_[(size_t) latencyPort_], std::memory_order_relaxed);
  }

  void destroyInstance() {
    release();
    if (handle_ && descriptor_ && descriptor_->cleanup) descriptor_->cleanup(handle_);
    handle_ = nullptr;
  }

  void unload() {
    destroyInstance();
    descriptor_ = nullptr;
    if (lib_) detail::closeLib(lib_);
    lib_ = nullptr;
  }

  static void putU32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back((uint8_t) ((v >> (8 * i)) & 0xffu));
  }
  static bool getU32(const uint8_t* data, size_t size, size_t* pos, uint32_t* out) {
    if (*pos > size || size - *pos < 4) return false;
    *out = (uint32_t) data[*pos] | ((uint32_t) data[*pos + 1] << 8) |
           ((uint32_t) data[*pos + 2] << 16) | ((uint32_t) data[*pos + 3] << 24);
    *pos += 4;
    return true;
  }

  PluginDescription desc_;
  detail::LibHandle lib_ = nullptr;
  const ladspa::Descriptor* descriptor_ = nullptr;
  ladspa::Handle handle_ = nullptr;
  bool active_ = false;
  uint32_t maxBlock_ = 0;
  unsigned long rateForBounds_ = 48000ul;

  std::vector<HostedParam> params_;
  std::vector<HintFlags> flags_;
  /** What each was last asked to be, before a rate cut it down; NaN for one
   *  left at its default. [main-thread] */
  std::vector<double> asked_;
  bool infoChanged_ = false;
  std::unique_ptr<std::atomic<float>[]> values_;
  /** One float per PORT, indexed by port: what control ports are connected
   *  to. Outputs land here too. */
  std::vector<float> controls_;
  std::vector<unsigned long> audioIn_, audioOut_;
  std::vector<float> audio_;
  int latencyPort_ = -1;
  std::atomic<float> latency_{0.0f};
  MidiBuffer produced_;
};

/**
 * The format, as the reference arranges it: where its plugins live, which files
 * might be one, what a file holds, and loading one.
 *
 * Static throughout, because there is nothing per-object to keep -- the list
 * of what was found belongs in a PluginCache, and a loaded plugin owns its
 * library.
 */
class LADSPAPluginFormat {
public:
  /** "LADSPA": the PluginDescription::format of what describe() finds. */
  static const char* formatName() { return "LADSPA"; }

  /** By extension alone, which is all a LADSPA library has: a .so on Linux,
   *  a .so or .dylib on macOS, a .dll on Windows. Nothing is opened. */
  static bool fileMightContainThisPluginType(const std::string& path) {
    auto endsWith = [&](const char* suffix) {
      const size_t n = std::strlen(suffix);
      if (path.size() <= n) return false;
      for (size_t i = 0; i < n; ++i) {
        char c = path[path.size() - n + i];
        if (c >= 'A' && c <= 'Z') c = (char) (c - 'A' + 'a');
        if (c != suffix[i]) return false;
      }
      return true;
    };
#if defined(_WIN32)
    return endsWith(".dll");
#elif defined(__APPLE__)
    return endsWith(".so") || endsWith(".dylib");
#else
    return endsWith(".so");
#endif
  }

  /**
   * Where to look: LADSPA_PATH when it is set, which is what every LADSPA
   * host honours, and otherwise the folders the distributions install to.
   *
   * Windows has no convention at all, so there it is LADSPA_PATH or nothing;
   * a host that keeps LADSPA plugins in a folder of its own passes that
   * folder in.
   */
  static std::vector<std::string> defaultLocationsToSearch() {
    std::vector<std::string> out;
    const std::string env = pathio::environment("LADSPA_PATH");
#if defined(_WIN32)
    const char separator = ';';
#else
    const char separator = ':';
#endif
    if (!env.empty()) {
      size_t pos = 0;
      while (pos <= env.size()) {
        size_t end = env.find(separator, pos);
        if (end == std::string::npos) end = env.size();
        if (end > pos) out.push_back(env.substr(pos, end - pos));
        pos = end + 1;
      }
      return out;
    }
#if defined(__APPLE__)
    const std::string home = pathio::environment("HOME");
    if (!home.empty()) out.push_back(home + "/Library/Audio/Plug-Ins/LADSPA");
    out.push_back("/Library/Audio/Plug-Ins/LADSPA");
#elif !defined(_WIN32)
    const std::string home = pathio::environment("HOME");
    if (!home.empty()) out.push_back(home + "/.ladspa");
    out.push_back("/usr/local/lib/ladspa");
    out.push_back("/usr/lib/ladspa");
    out.push_back("/usr/lib64/ladspa");
#endif
    return out;
  }

  /** The candidate files in one folder, sorted, nothing opened. Not
   *  recursive, for the reason pluginFilesIn gives. */
  static std::vector<std::string> filesIn(const std::string& directory) {
    std::vector<std::string> out;
#if defined(_WIN32)
    WIN32_FIND_DATAW fd{};
    const std::string pattern = directory + "\\*";
    HANDLE h = FindFirstFileW(pathio::widenPath(pattern.c_str()).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::string name = pathio::narrow(fd.cFileName);
        if (fileMightContainThisPluginType(name)) out.push_back(directory + "\\" + name);
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
#else
    if (DIR* dir = opendir(directory.c_str())) {
      while (struct dirent* e = readdir(dir)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        if (fileMightContainThisPluginType(name)) out.push_back(directory + "/" + name);
      }
      closedir(dir);
    }
#endif
    std::sort(out.begin(), out.end());
    return out;
  }

  /** Open one library and describe every plugin in it. Runs the library's
   *  code -- its static constructors and the entry point -- which is why a
   *  caller that scans should go through scanFilesCached and its dead man's
   *  switch. Empty for a file that is not a LADSPA library, and for one that
   *  did not load; `started`, if given, is false for one that may load another
   *  time, when what it needs is there. */
  static std::vector<PluginDescription> describe(const std::string& path, bool* started = nullptr) {
    std::vector<PluginDescription> found;
    detail::LibHandle lib = detail::openLib(path.c_str());
    if (started) *started = lib || !detail::mayLoadLater(path.c_str());
    if (!lib) return found;
    auto entry = (ladspa::DescriptorFunction) detail::libSymbol(lib, ladspa::kEntryPointName);
    // A library that exports a thousand plugins exists; one that claims
    // more than this is a corrupt entry point looping for ever.
    for (unsigned long i = 0; entry && i < 4096; ++i) {
      const ladspa::Descriptor* d = entry(i);
      if (!d) break;
      PluginDescription info;
      info.path = path;
      info.format = formatName();
      info.id = std::to_string(d->uniqueId);
      info.name = d->name ? d->name : (d->label ? d->label : "");
      info.vendor = d->maker ? d->maker : "";
      // The label is the plugin's machine name and the only other identity
      // the format has; carried so a caller can tell two plugins apart even
      // where a careless library gave both the same unique id.
      info.features = std::string("ladspa;label=") + (d->label ? d->label : "");
      found.push_back(info);
    }
    detail::closeLib(lib);
    return found;
  }

  /** [main-thread] Instantiate what describe() found; loadLadspa() says how.
   *  Null when the library or the plugin in it has gone. */
  static std::unique_ptr<HostedPlugin> load(const PluginDescription& description) {
    return loadLadspa(description);
  }
};

/** Instantiate a LADSPA plugin a scan described: by unique id, or by label
 *  when the stored id is not a number. Null if the file or the plugin has
 *  gone. The instance itself is made in prepare(), at the host's rate. */
inline std::unique_ptr<HostedPlugin> loadLadspa(const PluginDescription& description) {
  std::unique_ptr<LadspaPlugin> hosted(new LadspaPlugin());
  hosted->desc_ = description;
  hosted->lib_ = detail::openLib(description.path.c_str());
  if (!hosted->lib_) return nullptr;
  auto entry = (ladspa::DescriptorFunction) detail::libSymbol(hosted->lib_, ladspa::kEntryPointName);
  if (!entry) return nullptr;
  for (unsigned long i = 0; i < 4096; ++i) {
    const ladspa::Descriptor* d = entry(i);
    if (!d) break;
    if (std::to_string(d->uniqueId) == description.id || (d->label && description.id == d->label)) {
      hosted->descriptor_ = d;
      break;
    }
  }
  const ladspa::Descriptor* d = hosted->descriptor_;
  if (!d || !d->portDescriptors || d->portCount > 65536) return nullptr;

  hosted->controls_.assign((size_t) d->portCount, 0.0f);
  for (unsigned long port = 0; port < d->portCount; ++port) {
    const int pd = d->portDescriptors[port];
    // Exactly one kind and one direction, as the specification requires. A
    // port that claimed to be audio AND control was filed as audio here and
    // then connected to a single control float by prepare(), and the plugin
    // wrote a whole block into it: past the end of controls_, in the host's
    // heap. One that is neither is never connected at all. There is no
    // connection such a plugin agrees with, so it is not loaded.
    if (((pd & ladspa::kPortAudio) != 0) == ((pd & ladspa::kPortControl) != 0) ||
        ((pd & ladspa::kPortInput) != 0) == ((pd & ladspa::kPortOutput) != 0))
      return nullptr;
    if (pd & ladspa::kPortAudio) {
      if (pd & ladspa::kPortInput) hosted->audioIn_.push_back(port);
      else if (pd & ladspa::kPortOutput) hosted->audioOut_.push_back(port);
    } else if ((pd & ladspa::kPortControl) && (pd & ladspa::kPortOutput) && d->portNames &&
               d->portNames[port]) {
      std::string name = d->portNames[port];
      for (char& c : name)
        if (c >= 'A' && c <= 'Z') c = (char) (c - 'A' + 'a');
      if (name == "latency" || name == "_latency") hosted->latencyPort_ = (int) port;
    }
  }
  hosted->buildParameters();
  return std::unique_ptr<HostedPlugin>(hosted.release());
}
// ── Audio Units, declared here and defined in host_au.h ──────────────────────
//
// The scan and the loader below reach them, and an AU host is a file of its
// own -- included at the bottom of this one, so a caller of host.h gets it
// without asking. Both exist on every platform and off macOS say why there
// is nothing.

/** The units a .component bundle at `path` declares, read from its
 *  Info.plist without running its code. A unit the system registry does not
 *  know is listed with the feature word "unregistered"; loading it opens it
 *  from `path`, for this process alone. Off macOS: empty,
 *  and `error`, when given, says why. */
inline std::vector<PluginDescription> describeAudioUnitBundle(const std::string& path,
                                                              std::string* error = nullptr);
/** [main-thread] Instantiate the Audio Unit `description.id` names
 *  ("type:subtype:manufacturer"), from the system registry -- or, for one the
 *  registry does not have, from the .component its path names, whose code this
 *  runs. Null on failure, with the reason in `error` when it is given; on
 *  success `error` holds anything noted on the way, or is empty. An AUv3 is
 *  created asynchronously, the main run loop running while it waits. Off
 *  macOS always null. loadPlugin() calls this for a format of "AU". */
inline std::unique_ptr<HostedPlugin> loadAudioUnit(const PluginDescription& description,
                                                   std::string* error = nullptr);

// ── Scanning ─────────────────────────────────────────────────────────────────

/** Where a .clap's real binary lives.
 *
 *  On macOS a .clap is a description.path -- a directory whose binary sits at
 *  `Contents/MacOS/<name>` -- exactly like a .vst3. On Windows and Linux the
 *  file IS the binary. dlopen on a directory simply fails, so without this a
 *  macOS scan finds every plugin by NAME and can describe none of them: the
 *  first macOS CI run reported an empty scan and a segfault in the host, both
 *  from this one missing hop.
 *
 *  The .vst3 resolver next to this one has always done it. CLAP never did,
 *  because CLAP was only ever loaded on the two platforms where the path and
 *  the binary are the same thing. */
inline std::string clapBinaryPath(const std::string& given) {
  const std::string path = detail::withoutTrailingSlash(given);
#if defined(__APPLE__)
  struct stat st {};
  if (stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return path;
  const std::string named = detail::MacBundle(path).binary();
  if (!named.empty()) return named;
  const size_t slash = path.find_last_of('/');
  std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
  if (detail::hasExtension(leaf, ".clap"))
    leaf = leaf.substr(0, leaf.size() - 5);
  return path + "/Contents/MacOS/" + leaf;
#else
  return path;
#endif
}

namespace detail {
/** Whether a file or bundle of this name is one pluginFilesIn() offers. */
inline bool isPluginFileName(const std::string& name) {
  if (hasExtension(name, ".clap") || hasExtension(name, ".vst3") || hasExtension(name, ".lv2")) return true;
#if defined(__APPLE__)
  // An Audio Unit bundle, described from its Info.plist (host_au.h).
  if (hasExtension(name, ".component")) return true;
#endif
  return false;
}
} // namespace detail

/** Every file in a folder that MIGHT be a plugin, by name alone.
 *
 *  Nothing is opened here. That separation is what lets a caller decide, per
 *  file, whether to load it -- which is the difference between a scan that
 *  can skip a plugin known to crash and one that cannot. */
inline std::vector<std::string> pluginFilesIn(const std::string& directory) {
  std::vector<std::string> candidates;

#if defined(_WIN32)
  // Wide, then UTF-8: the narrow API returns names in the ANSI code page,
  // which then went on to be opened as if they were UTF-8.
  WIN32_FIND_DATAW fd{};
  const std::string pattern = directory + "\\*";
  HANDLE h = FindFirstFileW(pathio::widenPath(pattern.c_str()).c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      const std::string name = pathio::narrow(fd.cFileName);
      if (name == "." || name == "..") continue;
      if (detail::isPluginFileName(name))
        candidates.push_back(directory + "\\" + name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
#else
  if (DIR* dir = opendir(directory.c_str())) {
    while (struct dirent* e = readdir(dir)) {
      const std::string name = e->d_name;
      if (name == "." || name == "..") continue;
      if (detail::isPluginFileName(name))
        candidates.push_back(directory + "/" + name);
    }
    closedir(dir);
  }
#endif
  // SORTED, because readdir hands them back in whatever order the filesystem
  // finds convenient -- inode order on ext4, which is neither alphabetical nor
  // stable. A host that scans a folder would list a user's plugins in a
  // different order on every machine, and a test that picks "the first one
  // called Synth" would pick a different FORMAT of the same plugin depending
  // on the platform. Windows happened to look sorted because NTFS keeps its
  // directory index that way; Linux does not.
  std::sort(candidates.begin(), candidates.end());
  return candidates;
}

namespace detail {
/** False for a folder already in `seen`, by what it is rather than what it
 *  is called: a link back up the tree has a new path each time round. */
inline bool firstVisit(const std::string& directory, std::set<std::pair<uint64_t, uint64_t>>& seen) {
  uint64_t disk = 0, file = 0;
#if defined(_WIN32)
  const HANDLE h = CreateFileW(pathio::widenPath(directory.c_str()).c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS /* a folder */, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION info{};
  const bool known = GetFileInformationByHandle(h, &info) != 0;
  CloseHandle(h);
  if (!known) return true; // a disk that does not say: the depth limit is left
  disk = info.dwVolumeSerialNumber;
  file = ((uint64_t) info.nFileIndexHigh << 32) | info.nFileIndexLow;
#else
  struct stat info {};
  if (stat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return false;
  disk = (uint64_t) info.st_dev;
  file = (uint64_t) info.st_ino;
#endif
  return seen.insert({disk, file}).second;
}

inline void addPluginFilesBelow(const std::string& directory, int depth,
                                std::set<std::pair<uint64_t, uint64_t>>& seen, std::vector<std::string>& out) {
  if (!firstVisit(directory, seen)) return;
  std::vector<std::string> below;
  for (const FileEntry& e : listDirectory(directory, {}, true, true)) {
    if (isPluginFileName(e.name)) out.push_back(e.path); // a bundle too: what is in it is its own
    else if (e.isDirectory && e.name[0] != '.') below.push_back(e.path);
  }
  if (depth > 0)
    for (const std::string& folder : below) addPluginFilesBelow(folder, depth - 1, seen, out);
}

/** The folders of a PATH-like variable, in order. */
inline std::vector<std::string> foldersIn(const char* variable) {
  std::vector<std::string> out;
#if defined(_WIN32)
  const char separator = ';';
#else
  const char separator = ':';
#endif
  const std::string list = pathio::environment(variable);
  for (size_t at = 0; at < list.size();) {
    size_t end = list.find(separator, at);
    if (end == std::string::npos) end = list.size();
    if (end > at) out.push_back(list.substr(at, end - at));
    at = end + 1;
  }
  return out;
}
} // namespace detail

/**
 * pluginFilesIn() for a folder and the folders inside it, each once however
 * it is linked to, `depth` levels down. Makers install into folders of their
 * own -- `VST3/Maker/Plugin.vst3` -- and CLAP and VST3 both ask a host to
 * look there. For a folder plugins are installed in; the whole of a disk is
 * a long walk that ends in loading code nobody pointed at.
 */
inline std::vector<std::string> pluginFilesBelow(const std::string& directory, int depth = 8) {
  std::vector<std::string> out;
  std::set<std::pair<uint64_t, uint64_t>> seen;
  detail::addPluginFilesBelow(directory, depth, seen, out);
  return out;
}

/**
 * Where plugins of a format are installed on this platform: "CLAP", "VST3",
 * "LV2", "AU" or "LADSPA", or all of them for an empty `format`. The user's
 * own folder comes before the machine's, and no folder is listed twice; one
 * that does not exist is listed all the same, for a settings page to show.
 *
 * As each format's specification has it: CLAP_PATH adds folders for CLAP;
 * LV2_PATH and LADSPA_PATH, when set, are the whole list for theirs.
 */
inline std::vector<std::string> standardPluginFolders(const std::string& format = std::string()) {
  std::vector<std::string> out;
  const auto add = [&out](const std::string& folder) {
    if (std::find(out.begin(), out.end(), folder) == out.end()) out.push_back(folder);
  };
  const auto addAll = [&add](const std::vector<std::string>& folders) {
    for (const std::string& folder : folders) add(folder);
  };
  const auto under = [&add](const char* variable, const char* rest) {
    const std::string base = pathio::environment(variable);
    if (!base.empty()) add(base + rest);
  };
  (void) under;
  const auto wants = [&format](const char* name) { return format.empty() || format == name; };

  if (wants("CLAP")) {
    addAll(detail::foldersIn("CLAP_PATH"));
#if defined(_WIN32)
    under("LOCALAPPDATA", "\\Programs\\Common\\CLAP");
    under("COMMONPROGRAMFILES", "\\CLAP");
#elif defined(__APPLE__)
    under("HOME", "/Library/Audio/Plug-Ins/CLAP");
    add("/Library/Audio/Plug-Ins/CLAP");
#else
    under("HOME", "/.clap");
    addAll({"/usr/local/lib/clap", "/usr/lib/clap", "/usr/lib64/clap"});
#endif
  }
  if (wants("VST3")) {
#if defined(_WIN32)
    under("LOCALAPPDATA", "\\Programs\\Common\\VST3");
    under("COMMONPROGRAMFILES", "\\VST3");
#elif defined(__APPLE__)
    under("HOME", "/Library/Audio/Plug-Ins/VST3");
    add("/Library/Audio/Plug-Ins/VST3");
#else
    under("HOME", "/.vst3");
    addAll({"/usr/local/lib/vst3", "/usr/lib/vst3", "/usr/lib64/vst3"});
#endif
  }
  if (wants("LV2")) {
    const std::vector<std::string> named = detail::foldersIn("LV2_PATH");
    addAll(named);
    if (named.empty()) {
#if defined(_WIN32)
      under("APPDATA", "\\LV2");
      under("COMMONPROGRAMFILES", "\\LV2");
#else
      under("HOME", "/.lv2");
#if defined(__APPLE__)
      under("HOME", "/Library/Audio/Plug-Ins/LV2");
      add("/Library/Audio/Plug-Ins/LV2");
#endif
      addAll({"/usr/local/lib/lv2", "/usr/lib/lv2", "/usr/lib64/lv2"});
#endif
    }
  }
#if defined(__APPLE__)
  if (wants("AU")) {
    under("HOME", "/Library/Audio/Plug-Ins/Components");
    add("/Library/Audio/Plug-Ins/Components");
  }
#endif
  if (wants("LADSPA")) addAll(LADSPAPluginFormat::defaultLocationsToSearch());
  return out;
}

/**
 * The plugin files in standardPluginFolders(format) and the folders inside
 * them, each once. Names only, nothing opened: give them to
 * scanFilesCached() (plugin_cache.h), which opens each and survives one that
 * crashes. An AUv3 is in an app and not in a folder: AudioUnitPluginFormat
 * lists those.
 */
inline std::vector<std::string> installedPluginFiles(const std::string& format = std::string()) {
  std::vector<std::string> out;
  std::set<std::pair<uint64_t, uint64_t>> seen; // /usr/lib64 is /usr/lib on some systems
  if (format != "LADSPA")
    for (const std::string& folder : standardPluginFolders(format)) detail::addPluginFilesBelow(folder, 8, seen, out);
  // A LADSPA library is a .so like any other, so only its own folders are
  // looked in, and not below them.
  if (format.empty() || format == "LADSPA") {
    seen.clear();
    for (const std::string& folder : LADSPAPluginFormat::defaultLocationsToSearch())
      if (detail::firstVisit(folder, seen))
        for (const std::string& file : LADSPAPluginFormat::filesIn(folder)) out.push_back(file);
  }
  return out;
}

namespace detail {
/** describeFile(), and whether the file's code could be asked. `started` is
 *  false for a plugin that did not load, or refused to start, and may another
 *  time without the file having changed: a library it needs is installed, the
 *  user has allowed it. Its empty answer is then not one to keep. */
inline std::vector<PluginDescription> describeFile(const std::string& given, bool& started) {
  const std::string path = detail::withoutTrailingSlash(given);
  std::vector<PluginDescription> found;
  started = true;
  const bool isClap = detail::hasExtension(path, ".clap");
  const bool isVst3 = detail::hasExtension(path, ".vst3");
  const bool isLv2 = detail::hasExtension(path, ".lv2");
  const bool isComponent =
      detail::hasExtension(path, ".component");

  // Read, not run: an AU's bundle declares its units in Info.plist, and the
  // registry, not this file, is what loads one.
  if (isComponent) return describeAudioUnitBundle(path);

  if (isClap) {
    const std::string binary = clapBinaryPath(path);
    detail::LibHandle lib = detail::openLib(binary.c_str());
    if (!lib) {
      started = !detail::mayLoadLater(binary.c_str());
      return found;
    }
    const auto* entry = static_cast<const clap_plugin_entry_t*>(detail::libSymbol(lib, "clap_entry"));
    if (entry) started = detail::clapEntryAcquire(entry, path.c_str());
    if (entry && started) {
      const auto* factory =
          static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
      if (factory) {
        const uint32_t count =
            detail::heldCount(factory->get_plugin_count(factory), detail::kMaxPluginsPerFile);
        for (uint32_t i = 0; i < count; ++i) {
          const clap_plugin_descriptor_t* d = factory->get_plugin_descriptor(factory, i);
          if (!d || !d->id) continue;
          PluginDescription info;
          info.path = path;
          info.format = "CLAP";
          info.id = d->id;
          info.name = d->name ? d->name : "";
          info.vendor = d->vendor ? d->vendor : "";
          info.version = d->version ? d->version : "";
          for (const char* const* f = d->features; f && *f; ++f) {
            if (!info.features.empty()) info.features += ";";
            info.features += *f;
            if (std::strcmp(*f, CLAP_PLUGIN_FEATURE_INSTRUMENT) == 0) info.isInstrument = true;
          }
          found.push_back(info);
        }
      }
      detail::clapEntryRelease(entry);
    }
    detail::closeLib(lib);
    return found;
  }

#if defined(SONORE_HOST_VST3)
  if (isVst3) {
    started = detail::withVst3Factory(path, [&](Steinberg_IPluginFactory* factory, const Steinberg_PClassInfo& info) {
      PluginDescription d;
      d.path = path;
      d.format = "VST3";
      // The class id as text, because that is what identifies a plugin inside
      // a module and it has to survive being written into a session file: the
      // text FUID::toString makes (vst3_uid.h), the same on every platform and
      // the one a .vstpreset another host wrote carries.
      d.id = vst3uid::toText(info.cid);
      d.name = detail::fixedString(info.name);
      // PClassInfo has no vendor or version; the richer PClassInfo2 does, and
      // asking for it is optional. Left empty rather than guessed.
      Steinberg_PFactoryInfo fi{};
      if (factory->lpVtbl->getFactoryInfo(factory, &fi) == Steinberg_kResultOk)
        d.vendor = detail::fixedString(fi.vendor);
      d.isInstrument = false; // decided below, from the subcategories
      Steinberg_IPluginFactory2* f2 = nullptr;
      if (factory->lpVtbl->queryInterface(factory, Steinberg_IPluginFactory2_iid, (void**) &f2) ==
              Steinberg_kResultOk &&
          f2) {
        const Steinberg_int32 n = (Steinberg_int32) detail::heldCount(
            f2->lpVtbl->countClasses(f2), detail::kMaxPluginsPerFile);
        for (Steinberg_int32 i = 0; i < n; ++i) {
          Steinberg_PClassInfo2 info2{};
          if (f2->lpVtbl->getClassInfo2(f2, i, &info2) != Steinberg_kResultOk) continue;
          if (std::memcmp(info2.cid, info.cid, sizeof(Steinberg_TUID)) != 0) continue;
          d.features = detail::fixedString(info2.subCategories);
          d.version = detail::fixedString(info2.version);
          if (d.vendor.empty()) d.vendor = detail::fixedString(info2.vendor);
          d.isInstrument = d.features.find("Instrument") != std::string::npos;
          break;
        }
        f2->lpVtbl->release(f2);
      }
      found.push_back(d);
    });
    return found;
  }
#endif
#if defined(SONORE_HOST_LV2)
  if (isLv2) {
    detail::describeLv2Bundle(path, &found);
    return found;
  }
#endif
  // Last, and by extension: a .dll or .so that is none of the above may be a
  // LADSPA library. pluginFilesIn never offers one -- a plugin folder full of
  // other people's DLLs is not a LADSPA folder -- so this is reached only for
  // a file somebody chose, or one LADSPAPluginFormat::filesIn listed.
  if (LADSPAPluginFormat::fileMightContainThisPluginType(path))
    return LADSPAPluginFormat::describe(path, &started);
  (void) isVst3;
  (void) isLv2;
  return found;
}
} // namespace detail

/** Open ONE file and describe whatever plugins are inside it.
 *
 *  This is the dangerous call: it runs the file's own code. An empty result
 *  means the file is not a plugin this host understands, or did not load,
 *  which is not an error and is not reported -- a scan that surfaces every
 *  unrelated file it walked past is a scan nobody reads. */
inline std::vector<PluginDescription> describeFile(const std::string& path) {
  bool started = true;
  return detail::describeFile(path, started);
}

/** Everything in a folder, loaded and described. One implementation, shared
 *  with the cached scan: the walk and the per-file load are the same code.
 *
 *  Not recursive, and that is on purpose: a scan that walks a whole drive is
 *  how a host ends up loading code it was never pointed at. pluginFilesBelow()
 *  is the walk for a folder plugins are installed in, and
 *  installedPluginFiles() the one for all of those. */
inline std::vector<PluginDescription> scanDirectory(const std::string& directory) {
  std::vector<PluginDescription> found;
  for (const std::string& path : pluginFilesIn(directory)) {
    const std::vector<PluginDescription> inFile = describeFile(path);
    for (const PluginDescription& d : inFile) found.push_back(d);
  }
  return found;
}

// ── Loading ──────────────────────────────────────────────────────────────────

#if defined(SONORE_HOST_VST3)
/** Instantiate a VST3. Separate from the CLAP path because almost nothing
 *  about it is the same: a factory by class id, reference-counted objects, and
 *  an editor that may or may not be a second object. */
inline std::unique_ptr<HostedPlugin> loadVst3(const PluginDescription& description) {
  std::unique_ptr<Vst3Plugin> hosted(new Vst3Plugin());
  hosted->desc_ = description;

  hosted->lib_ = detail::openLib(vst3BinaryPath(description.path).c_str());
  if (!hosted->lib_) return nullptr;
  hosted->moduleEntered_ = detail::vst3ModuleAcquire(hosted->lib_, description.path);
  if (!hosted->moduleEntered_) return nullptr;

  auto getFactory = (Steinberg_IPluginFactory * (*) ()) detail::libSymbol(hosted->lib_,
                                                                  "GetPluginFactory");
  if (!getFactory) return nullptr;
  hosted->factory_ = getFactory();
  if (!hosted->factory_) return nullptr;

  // The description's id is the class id, printed as hex; find the class that
  // matches rather than trusting an index, which changes between versions.
  const Steinberg_int32 count = (Steinberg_int32) detail::heldCount(
      hosted->factory_->lpVtbl->countClasses(hosted->factory_), detail::kMaxPluginsPerFile);
  bool found = false;
  Steinberg_PClassInfo chosen{};
  for (Steinberg_int32 i = 0; i < count; ++i) {
    Steinberg_PClassInfo info{};
    if (hosted->factory_->lpVtbl->getClassInfo(hosted->factory_, i, &info) != Steinberg_kResultOk)
      continue;
    if (std::strcmp(info.category, "Audio Module Class") != 0) continue;
    if (description.id == vst3uid::toText(info.cid)) {
      chosen = info;
      found = true;
      break;
    }
  }
  if (!found) return nullptr;

  if (hosted->factory_->lpVtbl->createInstance(hosted->factory_, chosen.cid,
                                               Steinberg_Vst_IComponent_iid,
                                               (void**) &hosted->component_) !=
          Steinberg_kResultOk ||
      !hosted->component_)
    return nullptr;
  // A context, not null: the host's name, and the factory for the messages
  // its halves talk in. Made here because this is where the plugin's life
  // starts; the name is the one setHostName() last gave.
  hosted->context_ = detail::makeVst3HostContext(hostName());
  auto* context = reinterpret_cast<Steinberg_FUnknown*>(hosted->context_);
  if (hosted->component_->lpVtbl->initialize(hosted->component_, context) != Steinberg_kResultOk)
    return nullptr;
  hosted->componentInitialized_ = true;
  if (hosted->component_->lpVtbl->queryInterface(hosted->component_,
                                                 Steinberg_Vst_IAudioProcessor_iid,
                                                 (void**) &hosted->processor_) !=
          Steinberg_kResultOk ||
      !hosted->processor_)
    return nullptr;

  // The editor may BE the component or may be a class of its own. Both are
  // legal and a host has to handle both, because which one it is decides
  // whether terminate() and release() are owed twice or once.
  if (hosted->component_->lpVtbl->queryInterface(hosted->component_,
                                                 Steinberg_Vst_IEditController_iid,
                                                 (void**) &hosted->controller_) ==
          Steinberg_kResultOk &&
      hosted->controller_) {
    hosted->controllerIsSeparate_ = false;
  } else {
    Steinberg_TUID controllerCid{};
    if (hosted->component_->lpVtbl->getControllerClassId(hosted->component_, controllerCid) ==
            Steinberg_kResultOk &&
        hosted->factory_->lpVtbl->createInstance(hosted->factory_, controllerCid,
                                                 Steinberg_Vst_IEditController_iid,
                                                 (void**) &hosted->controller_) ==
            Steinberg_kResultOk &&
        hosted->controller_) {
      // The same context. Its answer was ignored and a controller that
      // refused went on being used, uninitialised; a plugin whose controller
      // will not start is a plugin that does not load, as Steinberg's own
      // host has it -- released, and not terminated, since it never began.
      if (hosted->controller_->lpVtbl->initialize(hosted->controller_, context) !=
          Steinberg_kResultOk) {
        hosted->controller_->lpVtbl->release(hosted->controller_);
        hosted->controller_ = nullptr;
        return nullptr;
      }
      hosted->controllerIsSeparate_ = true;
      // Joined each to the other: the channel the processor sends meters and
      // the controller sends anything else down. Without it, a plugin built
      // on that channel shows an editor that never moves. Each is connected
      // to a line to the other rather than to the other itself, so nothing
      // it sends from the audio thread arrives (Vst3ConnectionProxy).
      Steinberg_Vst_IConnectionPoint* a = nullptr;
      Steinberg_Vst_IConnectionPoint* b = nullptr;
      hosted->component_->lpVtbl->queryInterface(hosted->component_,
                                                 Steinberg_Vst_IConnectionPoint_iid, (void**) &a);
      hosted->controller_->lpVtbl->queryInterface(hosted->controller_,
                                                  Steinberg_Vst_IConnectionPoint_iid, (void**) &b);
      if (a && b) {
        hosted->toController_ = detail::makeVst3ConnectionProxy(b, &hosted->processThread_);
        hosted->toComponent_ = detail::makeVst3ConnectionProxy(a, &hosted->processThread_);
        hosted->componentPoint_ = a;
        hosted->controllerPoint_ = b;
        a->lpVtbl->connect(
            a, reinterpret_cast<Steinberg_Vst_IConnectionPoint*>(hosted->toController_));
        b->lpVtbl->connect(
            b, reinterpret_cast<Steinberg_Vst_IConnectionPoint*>(hosted->toComponent_));
      } else {
        if (a) a->lpVtbl->release(a);
        if (b) b->lpVtbl->release(b);
      }
      // A separate controller starts blank: it has to be handed the
      // component's state or it will show defaults for a plugin that is not
      // at its defaults.
      std::vector<uint8_t> initial;
      detail::MemoryStream stream(&initial);
      if (hosted->component_->lpVtbl->getState(hosted->component_,
                                               (Steinberg_IBStream*) &stream) ==
          Steinberg_kResultOk) {
        stream.rewind();
        hosted->controller_->lpVtbl->setComponentState(hosted->controller_,
                                                       (Steinberg_IBStream*) &stream);
      }
    }
  }

  if (hosted->controller_)
    hosted->controller_->lpVtbl->queryInterface(hosted->controller_,
                                                Steinberg_Vst_IMidiMapping_iid,
                                                (void**) &hosted->midiMapping_);

  // The handler goes in before anything else is asked of the controller. This
  // host had none at all, which meant a hosted plugin had nowhere to report an
  // edit made on its own face -- and plugins that check for one at
  // initialise time have every right to refuse without it.
  //
  // The pointers are to members, so they outlive every call the plugin can
  // make through them; params_ is still empty here and fills in a moment,
  // which costs nothing because an edit arriving before then simply names a
  // parameter the host has not read yet and is declined.
  if (hosted->controller_) {
    hosted->handler_.lpVtbl = detail::componentHandlerVtbl();
    hosted->handler_.second.lpVtbl = detail::componentHandler2Vtbl();
    hosted->handler_.second.self = &hosted->handler_;
    hosted->handler_.units.lpVtbl = detail::unitHandlerVtbl();
    hosted->handler_.units.self = &hosted->handler_;
    hosted->handler_.edits = &hosted->edits_;
    hosted->handler_.params = &hosted->paramIndex_;
    hosted->handler_.controller = hosted->controller_;
    hosted->handler_.forward = &Vst3Plugin::forwardEdit;
    hosted->handler_.owner = hosted.get();
    hosted->controller_->lpVtbl->setComponentHandler(
        hosted->controller_, (Steinberg_Vst_IComponentHandler*) &hosted->handler_);
  }

  hosted->readCapabilities();
  return std::unique_ptr<HostedPlugin>(hosted.release());
}
#endif

/** Instantiate what a scan described. Returns null if the file moved, the id
 *  is gone, or the plugin refused to initialise, all of which happen to a
 *  real session opened on a different machine. */
inline std::unique_ptr<HostedPlugin> loadPlugin(const PluginDescription& description) {
#if defined(SONORE_HOST_VST3)
  if (description.format == "VST3") return loadVst3(description);
#endif
#if defined(SONORE_HOST_LV2)
  if (description.format == "LV2") return loadLv2(description);
#endif
  if (description.format == LADSPAPluginFormat::formatName()) return loadLadspa(description);
  if (description.format == "AU") return loadAudioUnit(description);
  if (description.format != "CLAP") return nullptr;

  std::unique_ptr<ClapPlugin> hosted(new ClapPlugin());
  hosted->desc_ = description;
  hosted->wireCallbacks();

  hosted->lib_ = detail::openLib(clapBinaryPath(description.path).c_str());
  if (!hosted->lib_) return nullptr;

  hosted->entry_ =
      static_cast<const clap_plugin_entry_t*>(detail::libSymbol(hosted->lib_, "clap_entry"));
  if (!hosted->entry_ || !detail::clapEntryAcquire(hosted->entry_, description.path.c_str())) {
    hosted->entry_ = nullptr; // never release an entry that failed to init
    return nullptr;
  }

  const auto* factory = static_cast<const clap_plugin_factory_t*>(
      hosted->entry_->get_factory(CLAP_PLUGIN_FACTORY_ID));
  if (!factory) return nullptr;

  hosted->plugin_ = factory->create_plugin(factory, &hosted->hostFacade_, description.id.c_str());
  if (!hosted->plugin_) return nullptr;
  if (!hosted->plugin_->init(hosted->plugin_)) {
    // init() failing means the plugin never came up; destroy is still owed.
    hosted->plugin_->destroy(hosted->plugin_);
    hosted->plugin_ = nullptr;
    return nullptr;
  }

  hosted->readCapabilities();
  // Nothing has packed an event yet: a flush asked for from init() is made
  // on the caller's next drain, after this returns.
  hosted->reserveEvents();
  hosted->crawlPresets(description.id.c_str());
  return std::unique_ptr<HostedPlugin>(hosted.release());
}

} // namespace host
} // namespace sonore

// Audio Units: AuPlugin, AudioUnitPluginFormat, and the two functions declared
// above. After everything, because it builds on all of it.
#include "host_au.h"
