// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: one process at a time at a file that several of them write.
//
// Every writer here replaces a file whole, so no reader sees half of one. That
// is not enough for a writer that keeps part of what is there: of two that
// read the file and then replace it, the second puts back what the first had
// just changed. The settings file and the plugin cache are written that way,
// and hold this from the read to the replacement.
#pragma once

#include <chrono>
#include <string>
#include <thread>

#include "path_io.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace sonore {
namespace detail {

/**
 * An OS file lock, held for as long as this object lives.
 *
 * On "<file>.lock", not on the file itself: that is REPLACED by every save (a
 * rename over it), and a lock on the old one would guard nothing. The lock
 * file is never deleted -- deleting a lock file is a race of its own -- and an
 * OS lock vanishes with its process.
 */
class FileLock {
public:
  FileLock(const std::string& path, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
#if defined(_WIN32)
    const std::wstring wide = pathio::widenPath(path.c_str());
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    handle_ = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, share, nullptr, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    // A read-only folder (the machine-wide one, for an ordinary user) cannot
    // have a lock file made in it, but may have one the installer made.
    if (handle_ == INVALID_HANDLE_VALUE)
      handle_ = CreateFileW(wide.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      handle_ = nullptr;
      return;
    }
    for (;;) {
      OVERLAPPED overlapped{};
      if (LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                     &overlapped)) {
        locked_ = true;
        return;
      }
      if (GetLastError() != ERROR_LOCK_VIOLATION) return;
      if (std::chrono::steady_clock::now() >= deadline) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#else
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd_ < 0) fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd_ < 0) return;
    for (;;) {
      if (flock(fd_, LOCK_EX | LOCK_NB) == 0) {
        locked_ = true;
        return;
      }
      if (errno != EWOULDBLOCK && errno != EINTR) return;
      if (std::chrono::steady_clock::now() >= deadline) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#endif
  }

  ~FileLock() {
#if defined(_WIN32)
    if (locked_) {
      OVERLAPPED overlapped{};
      UnlockFileEx(handle_, 0, 1, 0, &overlapped);
    }
    if (handle_) CloseHandle(handle_);
#else
    if (locked_) flock(fd_, LOCK_UN);
    if (fd_ >= 0) ::close(fd_);
#endif
  }

  /** Whether the lock FILE could be opened at all. Not being able to is a
   *  read-only folder with no lock file in it, which a reader may proceed
   *  without; failing to LOCK an open file means somebody else holds it. */
  bool opened() const {
#if defined(_WIN32)
    return handle_ != nullptr;
#else
    return fd_ >= 0;
#endif
  }

  bool isLocked() const { return locked_; }

  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

private:
#if defined(_WIN32)
  HANDLE handle_ = nullptr;
#else
  int fd_ = -1;
#endif
  bool locked_ = false;
};

} // namespace detail
} // namespace sonore
