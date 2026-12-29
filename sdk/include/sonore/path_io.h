// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: opening files by UTF-8 path, on every platform.
//
// Every path in this SDK is UTF-8: what the file dialog returns, what files.h
// lists, what a plugin saves in its state. On macOS and Linux the C library
// agrees. On Windows it does not -- fopen, remove, rename and _mkdir read their
// argument in the ANSI code page -- so a path through a folder called "José"
// named a different file, and one through "Музыка" or "音楽" named nothing at
// all: a sample that would not load, a recording that could not be written, a
// settings file silently never saved, for exactly the users whose names or
// languages are not English.
//
// These are the C library's own calls, with the path converted at the edge.
// Deliberately free of <windows.h>: wav.h and friends include this, and a
// header that writes a WAV file should not drag the Windows API in to do it.
#pragma once

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#include <process.h>
#include <share.h>
#include <wchar.h>
#else
#include <unistd.h>
#endif

#if defined(_WIN32)
struct _SECURITY_ATTRIBUTES; // windows.h's, for detail::CreateFileW below
#endif

namespace sonore {
namespace pathio {

/** `text` with every malformed sequence replaced by U+FFFD, and unchanged
 *  when it has none. For handing text of any origin -- a tag in a file, a
 *  name from another program -- to a system that refuses what is not UTF-8:
 *  Cocoa makes no string of it at all, and a nil title or message is an
 *  exception that ends the process. */
inline std::string wellFormedUtf8(const std::string& text) {
  std::string out;
  size_t copied = 0; // everything before it is in `out`, or needs no change
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char lead = (unsigned char) text[i];
    size_t length = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 0;
    uint32_t cp = length == 1 ? lead : length ? (uint32_t) (lead & (0x7F >> length)) : 0;
    size_t used = 1;
    while (used < length && i + used < text.size() && ((unsigned char) text[i + used] & 0xC0) == 0x80)
      cp = (cp << 6) | ((unsigned char) text[i + used++] & 0x3F);
    static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
    const bool good =
        length && used == length && cp >= least[length] && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
    if (!good) {
      out.append(text, copied, i - copied);
      out += "\xEF\xBF\xBD";
      copied = i + used;
    }
    i += used;
  }
  if (copied == 0) return text;
  return out.append(text, copied, std::string::npos);
}

#if !defined(_WIN32) && !defined(__APPLE__)
/** What the running program is called: its file's name. In a plugin that is
 *  the host's. What a Linux desktop knows a window or a notification by. */
inline std::string programName() {
  char path[4096];
  const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path));
  std::string name = n > 0 && n < (ssize_t) sizeof(path) ? std::string(path, (size_t) n) : std::string();
  const std::string gone = " (deleted)"; // the kernel's, once it has been updated
  if (name.size() > gone.size() && name.compare(name.size() - gone.size(), gone.size(), gone) == 0)
    name.resize(name.size() - gone.size());
  name.erase(0, name.find_last_of('/') + 1); // npos + 1 is 0
  return name.empty() ? std::string("Sonore") : wellFormedUtf8(name);
}
#endif

#if defined(_WIN32)
/** UTF-8 to UTF-16, by hand so this header needs no Windows API. A malformed
 *  sequence becomes U+FFFD, which names no file -- an open that fails rather
 *  than one that quietly reaches a different file. */
inline std::wstring widen(const char* utf8) {
  std::wstring out;
  if (!utf8) return out;
  const unsigned char* p = (const unsigned char*) utf8;
  while (*p) {
    uint32_t cp = 0xFFFD;
    int extra = 0;
    uint32_t least = 0; // the smallest code point this length may carry
    if (*p < 0x80) {
      cp = *p++;
    } else if ((*p & 0xE0) == 0xC0) {
      cp = *p++ & 0x1F;
      extra = 1;
      least = 0x80;
    } else if ((*p & 0xF0) == 0xE0) {
      cp = *p++ & 0x0F;
      extra = 2;
      least = 0x800;
    } else if ((*p & 0xF8) == 0xF0) {
      cp = *p++ & 0x07;
      extra = 3;
      least = 0x10000;
    } else {
      ++p; // a stray continuation byte
    }
    bool broken = false;
    for (int i = 0; i < extra; ++i) {
      if ((*p & 0xC0) != 0x80) {
        broken = true;
        break;
      }
      cp = (cp << 6) | (*p++ & 0x3F);
    }
    // OVERLONG forms are malformed too: C0 AE is a '.' spelled in two bytes,
    // and decoding it as one turned an archive entry "C0AE C0AE C0AF evil"
    // -- which a byte-level check rightly saw as no ".." at all -- into
    // "../evil" at the moment the file was opened: a zip slip. C0 80 became
    // a NUL in the middle of a wide name, so "run.bat<C0 80>.wav" passed a
    // .wav filter and created run.bat. Every malformed form is U+FFFD.
    if (broken || cp < least || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back((wchar_t) (0xD800 + (cp >> 10)));
      out.push_back((wchar_t) (0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back((wchar_t) cp);
    }
  }
  return out;
}

/** UTF-16 to UTF-8, for names the wide API hands back. An unpaired
 *  surrogate becomes U+FFFD. */
inline std::string narrow(const wchar_t* wide) {
  std::string out;
  if (!wide) return out;
  for (const wchar_t* p = wide; *p; ++p) {
    uint32_t cp = (uint32_t) (uint16_t) *p;
    if (cp >= 0xD800 && cp <= 0xDBFF && p[1] >= 0xDC00 && p[1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + ((uint32_t) (uint16_t) p[1] - 0xDC00);
      ++p;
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

/** narrow() of a fixed-size field, such as a driver's name in a caps
 *  struct: at most `capacity` units, so a name that fills its field with no
 *  terminator stops at the field's end instead of reading on into the
 *  struct. */
inline std::string narrow(const wchar_t* wide, size_t capacity) {
  if (!wide) return std::string();
  size_t length = 0;
  while (length < capacity && wide[length]) ++length;
  return narrow(std::wstring(wide, length).c_str());
}
#endif

#if defined(_WIN32)
namespace detail {
/** As windows.h has it, which is not included here. */
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableW(const wchar_t*, wchar_t*,
                                                                                 unsigned long);
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentDirectoryW(unsigned long, wchar_t*);
} // namespace detail
#endif

/** An environment variable as UTF-8, or empty when it is not set. On Windows
 *  getenv answers in the ANSI code page, so a profile folder named after its
 *  user -- `C:\Users\Олег` -- came back as question marks, and every settings
 *  file, log and licence under %APPDATA% went to a path that cannot exist.
 *
 *  Asked of Windows and not of the C runtime, for a plugin with the runtime
 *  inside it has a copy of the environment of its own, made as it was loaded. */
inline std::string environment(const char* name) {
  if (!name) return std::string();
#if defined(_WIN32)
  const std::wstring wide = widen(name);
  std::wstring value;
  // Again if another thread made it longer in between; a value is 32,767 at most.
  for (unsigned long size = detail::GetEnvironmentVariableW(wide.c_str(), nullptr, 0); size > value.size();) {
    value.resize(size);
    size = detail::GetEnvironmentVariableW(wide.c_str(), &value[0], (unsigned long) value.size());
    if (size < value.size()) {
      value.resize(size);
      return narrow(value.c_str());
    }
  }
  return std::string();
#else
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
#endif
}

#if defined(_WIN32)
/** A UTF-8 path as the wide API should be handed it: with the long-path
 *  prefix when it is too long for MAX_PATH. A plugin runs inside a DAW that
 *  has no long-path manifest, so even with LongPathsEnabled set every open,
 *  stat and mkdir under a deep folder failed at around 260 characters -- a
 *  sample library a few folders down a long user name is enough. The prefix
 *  turns off the API's normalising, so the path is made absolute and its
 *  separators backslashes first -- by _wfullpath, which takes long input
 *  when it is given the room, and keeps this header free of windows.h.
 *
 *  A relative path counts with the current folder before it, as Windows does:
 *  in a folder of 245 characters not even "a.txt" opened. */
inline std::wstring widenPath(const char* utf8) {
  std::wstring wide = widen(utf8);
  if (wide.empty() || wide.compare(0, 4, L"\\\\?\\") == 0) return wide;
  const auto slash = [&wide](size_t i) { return wide.size() > i && (wide[i] == L'\\' || wide[i] == L'/'); };
  const bool absolute = (slash(0) && slash(1)) || (slash(2) && wide[1] == L':');
  if (wide.size() + (absolute ? 0 : detail::GetCurrentDirectoryW(0, nullptr)) < 240) return wide;
  std::wstring full(32768, L'\0');
  if (!_wfullpath(&full[0], wide.c_str(), full.size())) return wide;
  full.resize(wcslen(full.c_str()));
  if (wide.size() < 240 && full.size() < 240) return wide; // "../a.txt", or a device such as NUL
  if (full.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + full.substr(2); // a share
  if (full.size() >= 3 && full[1] == L':') return L"\\\\?\\" + full;
  return wide;
}
#endif

/** fopen, by UTF-8 path. Shared for reading and writing as fopen is: a log
 *  the user is told to send must stay deletable while the plugin runs. */
inline std::FILE* open(const char* path, const char* mode) {
  if (!path || !mode) return nullptr;
#if defined(_WIN32)
  return _wfsopen(widenPath(path).c_str(), widen(mode).c_str(), _SH_DENYNO);
#else
  return std::fopen(path, mode);
#endif
}

/**
 * `path` open for reading, waited for when it is there and will not open just
 * now. Null, with `exists` true, when it still will not: never to be taken
 * for "there is none", by anything that then writes one.
 *
 * On Windows a scanner, a backup, or a writer of the file between its two
 * steps holds a file for an instant. Up to half a second, in steps of ten
 * milliseconds: steps of one were 0.8 seconds in all on a plain desktop, and
 * a tenth of that in a DAW, which sets the system timer finer.
 */
inline std::FILE* openSettled(const char* path, bool* exists = nullptr) {
  if (exists) *exists = false;
  if (!path) return nullptr;
#if defined(_WIN32)
  int waits = 0;
#endif
  for (;;) {
    errno = 0;
    std::FILE* f = open(path, "rb");
    const int why = errno;
    if (f || why == ENOENT || why == ENOTDIR) {
      if (exists) *exists = f != nullptr;
      return f;
    }
#if defined(_WIN32)
    if (++waits <= 50) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
#endif
    if (exists) *exists = true;
    return nullptr;
  }
}

/**
 * What `work` returns, or false where there is not the memory for it.
 *
 * For work whose size is a file's to say. A long recording is a gigabyte of
 * samples, which a 32-bit host with a session open does not have in one
 * piece, and a std::bad_alloc nobody caught ended the host. In a build
 * without exceptions a failed allocation ends the program, here as anywhere.
 */
template <typename Work>
inline bool ifMemoryAllows(Work&& work) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  try {
    return work();
  } catch (const std::bad_alloc&) {
    return false;
  } catch (const std::length_error&) { // more than a vector can hold
    return false;
  }
#else
  return work();
#endif
}

/** The file at `path`, whole, into `out`. False, with `out` empty, when it
 *  will not open or read, is not of `least` to `most` bytes -- asked before
 *  one is read -- or is more than there is memory for. */
inline bool readWhole(const char* path, std::vector<uint8_t>* out, long least, long most) {
  if (!path || !out) return false;
  out->clear();
  std::FILE* f = open(path, "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  const bool ok = size >= least && size <= most && ifMemoryAllows([&] {
    out->resize((size_t) size);
    return std::fread(out->data(), 1, (size_t) size, f) == (size_t) size;
  });
  std::fclose(f); // whatever happened: on Windows an open file is a locked one
  if (!ok) std::vector<uint8_t>().swap(*out);
  return ok;
}

/** remove, by UTF-8 path. Zero on success, as remove returns. */
inline int remove(const char* path) {
  if (!path) return -1;
#if defined(_WIN32)
  return _wremove(widenPath(path).c_str());
#else
  return std::remove(path);
#endif
}

/** rename, by UTF-8 path. Fails if `to` exists on Windows, as rename does
 *  there; a caller that means to replace removes it first, or uses the
 *  platform's atomic replace. */
inline int rename(const char* from, const char* to) {
  if (!from || !to) return -1;
#if defined(_WIN32)
  return _wrename(widenPath(from).c_str(), widenPath(to).c_str());
#else
  return std::rename(from, to);
#endif
}

/** One directory level, by UTF-8 path. True if it now exists as a directory,
 *  whether this made it or it was there already. */
inline bool makeDirectory(const char* path) {
  if (!path || !path[0]) return false;
#if defined(_WIN32)
  const std::wstring wide = widenPath(path);
  _wmkdir(wide.c_str());
  struct _stat64 st {};
  return _wstat64(wide.c_str(), &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
#else
  ::mkdir(path, 0755);
  struct stat st {};
  return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

/** Is there a directory at this UTF-8 path? */
inline bool isDirectoryAt(const char* path) {
  if (!path || !path[0]) return false;
#if defined(_WIN32)
  struct _stat64 st {};
  return _wstat64(widenPath(path).c_str(), &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
#else
  struct stat st {};
  return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

namespace detail {

#if defined(_WIN32)
/** As windows.h has them, which is not included here. */
extern "C" __declspec(dllimport) int __stdcall MoveFileExW(const wchar_t*, const wchar_t*,
                                                           unsigned long);
extern "C" __declspec(dllimport) unsigned long __stdcall GetFileAttributesW(const wchar_t*);
extern "C" __declspec(dllimport) unsigned long __stdcall GetLastError(void);
extern "C" __declspec(dllimport) void* __stdcall CreateFileW(const wchar_t*, unsigned long, unsigned long,
                                                             ::_SECURITY_ATTRIBUTES*, unsigned long,
                                                             unsigned long, void*);
extern "C" __declspec(dllimport) unsigned long __stdcall GetFinalPathNameByHandleW(void*, wchar_t*,
                                                                                   unsigned long,
                                                                                   unsigned long);
extern "C" __declspec(dllimport) int __stdcall CloseHandle(void*);
#endif

/**
 * The ordinary file that is at `path` now, by its own name and not that of a
 * link to it, or empty: for nothing there, for a device, and for one that has
 * to stay the file it is because it goes by another name as well, or is
 * somebody else's, or is not ours to write.
 */
inline std::string replaceable(const char* path) {
#if defined(_WIN32)
  // Not a folder (0x10), a device (0x40), a link (0x400), or read-only (0x1).
  const unsigned long attributes = GetFileAttributesW(widenPath(path).c_str());
  return attributes == 0xFFFFFFFFul || (attributes & 0x451ul) ? std::string() : std::string(path);
#else
  char* whole = realpath(path, nullptr);
  if (!whole) return std::string();
  const std::string file = whole;
  std::free(whole);
  struct stat info {};
  if (::stat(file.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1 ||
      (uid_t) info.st_uid != geteuid() || access(file.c_str(), W_OK) != 0)
    return std::string();
  return file;
#endif
}

/** Both parts into `f`, which is closed. Whether all of it got there: fwrite
 *  says yes to anything that fits in its buffer, and a disk with no room says
 *  no when that is emptied. */
inline bool writeParts(std::FILE* f, const void* head, size_t headSize, const void* body,
                       size_t bodySize) {
  bool ok = headSize == 0 || std::fwrite(head, 1, headSize, f) == headSize;
  ok = ok && (bodySize == 0 || std::fwrite(body, 1, bodySize, f) == bodySize);
  return std::fflush(f) == 0 && ok;
}

} // namespace detail

/**
 * The file that a save to `path` has to replace: what a symbolic link there
 * leads to, through however many of them, and `path` itself where there is
 * none. A rename over the link replaced that, and whoever keeps the settings in
 * a synced or versioned folder had a plain file instead, and nothing new in the
 * folder.
 *
 * A link to a file that is not there yet gives that file. Empty where the links
 * go round in a circle or end at a folder or a device: nothing can be saved
 * there, and the link is not to be replaced for it.
 */
inline std::string fileBehindLinks(const std::string& path) {
#if defined(_WIN32)
  const std::wstring wide = widenPath(path.c_str());
  const unsigned long attributes = detail::GetFileAttributesW(wide.c_str());
  if (attributes == 0xFFFFFFFFul || !(attributes & 0x400ul)) return path; // not a reparse point
  // Windows follows the links as it opens the file, and tells the name of that.
  // Opened for its attributes alone, which no other program is in the way of.
  void* const none = (void*) (intptr_t) -1;
  const auto opened = [&wide](unsigned long access, unsigned long how, unsigned long flags) {
    return detail::CreateFileW(wide.c_str(), 0x80ul | access, 7ul /* shared for anything */, nullptr, how, flags, nullptr);
  };
  void* file = opened(0, 3 /* that exists */, 0);
  if (file == none && detail::GetLastError() == 2 /* not found */) {
    // Made to have its name, and gone again as it is closed.
    file = opened(0x10000ul /* DELETE */, 1 /* that does not exist */, 0x04000000ul /* delete on close */);
    if (file == none) file = opened(0, 3, 0); // another writer was quicker
  }
  if (file == none) return std::string();
  std::wstring name(32768, L'\0');
  unsigned long size = detail::GetFinalPathNameByHandleW(file, &name[0], (unsigned long) name.size(), 0);
  if (size == 0) // on a volume without a letter: by its id
    size = detail::GetFinalPathNameByHandleW(file, &name[0], (unsigned long) name.size(), 1);
  detail::CloseHandle(file);
  return size < name.size() ? narrow(name.substr(0, size).c_str()) : std::string();
#else
  std::string file = path;
  for (int links = 0; links <= 40; ++links) { // as many as Linux follows
    struct stat info {};
    if (::lstat(file.c_str(), &info) != 0) return file;
    if (!S_ISLNK(info.st_mode)) return links == 0 || S_ISREG(info.st_mode) ? file : std::string();
    char target[4096];
    const ssize_t size = ::readlink(file.c_str(), target, sizeof(target));
    if (size <= 0 || size >= (ssize_t) sizeof(target)) return std::string();
    // A relative one starts from the folder that the link is in.
    const size_t folder = target[0] == '/' ? 0 : file.find_last_of('/') + 1; // npos + 1 is 0
    file = file.substr(0, folder) + std::string(target, (size_t) size);
  }
  return std::string();
#endif
}

/**
 * `head` and then `body` as the whole file at `path`: an export, over the last
 * one. False if not all of it was written.
 *
 * Opened for writing, a file is empty before the first byte of the new one is
 * there, so a disk with no room for that cost the user the old one as well. It
 * is written beside it and takes its place when it is whole. Where that cannot
 * be done -- see replaceable(), a folder nobody may add to, a file another
 * program has open -- it is written the plain way.
 *
 * writeFileAtomically() in user_settings.h never does the second, and makes
 * the folder. This is for what can be exported again.
 */
inline bool writeWhole(const char* path, const void* head, size_t headSize,
                       const void* body = nullptr, size_t bodySize = 0) {
  if (!path || !*path || (!head && headSize > 0) || (!body && bodySize > 0)) return false;
  const std::string old = detail::replaceable(path);
  if (!old.empty()) {
    static std::atomic<uint32_t> count{0};
#if defined(_WIN32)
    const long process = (long) _getpid();
#else
    const long process = (long) getpid();
#endif
    const std::string beside =
        old + "." + std::to_string(process) + "-" + std::to_string(count.fetch_add(1)) + ".tmp";
    if (std::FILE* f = open(beside.c_str(), "wb")) {
      bool ok = detail::writeParts(f, head, headSize, body, bodySize);
#if defined(_WIN32)
      if (ok) _commit(_fileno(f));
#else
      struct stat info {};
      if (::stat(old.c_str(), &info) == 0) (void) !fchmod(fileno(f), info.st_mode & 07777);
      if (ok) (void) !fsync(fileno(f));
#endif
      ok = std::fclose(f) == 0 && ok;
      if (!ok) {
        remove(beside.c_str());
        return false; // and the old one is as it was
      }
#if defined(_WIN32)
      // Windows will not replace a file that anyone has open, even only to
      // read it: another instance loading the same preset or licence.
      // That was the end of it, and the save went on below and wrote in
      // place -- so the reader read the new bytes or half of them, and a
      // crash in the middle left the file torn, the one thing this function
      // is for. A reader has the file for a moment; it is waited out, for up
      // to half a second, before the in-place write is the last resort.
      const std::wstring from = widenPath(beside.c_str()), to = widenPath(old.c_str());
      for (int tries = 0; tries <= 50; ++tries) {
        if (detail::MoveFileExW(from.c_str(), to.c_str(), 1 /* replace it */) != 0) return true;
        const unsigned long error = detail::GetLastError();
        if (error != 5 /* access denied */ && error != 32 /* sharing violation */) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
#else
      if (std::rename(beside.c_str(), old.c_str()) == 0) return true;
#endif
      remove(beside.c_str());
    }
  }
  std::FILE* f = open(path, "wb");
  if (!f) return false;
  const bool ok = detail::writeParts(f, head, headSize, body, bodySize);
  return std::fclose(f) == 0 && ok;
}

} // namespace pathio
} // namespace sonore
