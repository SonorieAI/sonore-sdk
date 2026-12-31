// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: running zenity or kdialog, for message_box.h and file_dialog.h,
// notify-send for system_tray.h, and xdg-open for user_presets.h. Also what
// keeps the host's descriptors from every program the SDK starts, for
// process.h and lame_encoder.h too.
//
// Apart from process.h because every Linux plugin includes this: ChildProcess
// reads its output on threads, and a plugin is not linked against the threads
// library. A dialog has one pipe to read and nothing else to do meanwhile.
#pragma once

#if !defined(_WIN32)
#include <cstdlib>
#include <spawn.h>
#if !defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
#include <dirent.h>
#include <dlfcn.h>
#endif

namespace sonore {
namespace detail {

/**
 * Leaves a program started with posix_spawn stdin, stdout and stderr, and
 * nothing else this process has open. Close-on-exec does that for what the
 * SDK opened; the host's own files, sockets and locks need not be so marked,
 * and stayed open in the child for as long as it ran.
 *
 * Call it after the file actions for 0, 1 and 2, and add the flag it returns
 * to the attributes'.
 */
inline short keepDescriptorsFromChild(posix_spawn_file_actions_t* actions) {
#if defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
  (void) actions;
  return (short) POSIX_SPAWN_CLOEXEC_DEFAULT;
#else
  // glibc 2.34 and later: closed in the child, whatever is open by then.
  // Looked up, so that a plugin built there still loads on an older one.
  using CloseFrom = int (*)(posix_spawn_file_actions_t*, int);
  static const CloseFrom closeFrom =
      reinterpret_cast<CloseFrom>(dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addclosefrom_np"));
  if (closeFrom && closeFrom(actions, 3) == 0) return 0;
  // Otherwise those open now, one by one. One that another thread opens
  // before the child starts is still inherited.
  if (DIR* listing = opendir("/proc/self/fd")) {
    while (const dirent* entry = readdir(listing)) {
      const int fd = std::atoi(entry->d_name);
      if (fd > 2) posix_spawn_file_actions_addclose(actions, fd);
    }
    closedir(listing);
  }
  return 0;
#endif
}

} // namespace detail
} // namespace sonore
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <spawn.h>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "path_io.h"

namespace sonore {
namespace detail {
namespace dialogprogram {

/** A program on the PATH, or empty. */
inline std::string findOnPath(const char* program) {
  const char* path = std::getenv("PATH");
  if (!path) return std::string();
  std::string all(path);
  size_t start = 0;
  while (start <= all.size()) {
    size_t end = all.find(':', start);
    if (end == std::string::npos) end = all.size();
    std::string dir = all.substr(start, end - start);
    if (!dir.empty()) {
      const std::string candidate = dir + "/" + program;
      if (access(candidate.c_str(), X_OK) == 0) return candidate;
    }
    start = end + 1;
  }
  return std::string();
}

/** For a dialog nothing but the user can close. */
struct NoSession {
  std::mutex mutex;
  pid_t child = -1;
  bool dismissed = false;
};

/** Run a dialog program and wait for it; returns the exit status (or -1) and
 *  what it printed. `session`, when there is one, has a mutex, a `child` that
 *  is given the pid while it may be signalled, and a `dismissed` that is true
 *  if the box was closed before it was up. */
template <typename Session>
int runProcess(const std::vector<std::string>& args, Session* session, std::string* out) {
  std::vector<char*> argv;
  // Both programs refuse to start on an argument that is not UTF-8.
  std::vector<std::string> texts;
  for (const std::string& a : args) texts.push_back(pathio::wellFormedUtf8(a));
  for (const std::string& a : texts) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  int pipeFds[2] = {-1, -1};
  // Close-on-exec: another plugin starting a program of its own meanwhile
  // would hand it our end, and the answer then waits for that to finish too.
  if (pipe2(pipeFds, O_CLOEXEC) != 0) return -1;
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, pipeFds[1], 1);
  const short descriptors = keepDescriptorsFromChild(&actions);
  // A child starts with the signals this thread has blocked or ignored. With
  // SIGTERM among them, close() left the box on the screen.
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  sigset_t none, defaults;
  sigemptyset(&none);
  sigemptyset(&defaults);
  for (int signal : {SIGTERM, SIGPIPE, SIGINT, SIGHUP, SIGCHLD}) sigaddset(&defaults, signal);
  posix_spawnattr_setsigmask(&attributes, &none);
  posix_spawnattr_setsigdefault(&attributes, &defaults);
  posix_spawnattr_setflags(&attributes, (short) (POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | descriptors));
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, args[0].c_str(), &actions, &attributes, argv.data(), environ);
  posix_spawnattr_destroy(&attributes);
  posix_spawn_file_actions_destroy(&actions);
  close(pipeFds[1]);
  if (spawned != 0) {
    close(pipeFds[0]);
    return -1;
  }
  bool dismiss = false;
  if (session) {
    std::lock_guard<std::mutex> lock(session->mutex);
    session->child = pid;
    dismiss = session->dismissed;
  }
  if (dismiss) kill(pid, SIGTERM);
  char buffer[512];
  for (;;) {
    const ssize_t n = read(pipeFds[0], buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue; // a signal of the host's, not the end
    if (n <= 0) break;
    if (out && out->size() < 65536) out->append(buffer, (size_t) n);
  }
  close(pipeFds[0]);
  int status = 0;
  bool reaped = true;
  const auto reap = [&] {
    while (waitpid(pid, &status, 0) < 0) {
      if (errno == EINTR) continue;
      reaped = false; // reaped elsewhere (SIGCHLD ignored): no answer to read
      break;
    }
  };
  if (session) {
    // Waited for first and collected under the lock: until it is collected its
    // pid is nobody else's, so close() can never signal another program.
    siginfo_t ended;
    while (waitid(P_PID, (id_t) pid, &ended, WEXITED | WNOWAIT) < 0 && errno == EINTR) {
    }
    std::lock_guard<std::mutex> lock(session->mutex);
    reap();
    session->child = -1;
  } else {
    reap();
  }
  return reaped && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/** Run a program and not wait for it. By way of a shell that starts it and
 *  ends: it is then nobody's child here, so nothing of ours -- a thread, in a
 *  plugin the host may unload meanwhile -- has to stay until it is done.
 *  `text` makes every argument UTF-8, which the dialog programs insist on; a
 *  path is passed as its bytes are. */
inline bool runAside(const std::vector<std::string>& args, bool text = true) {
  std::vector<std::string> all{"/bin/sh", "-c", "\"$@\" >/dev/null 2>&1 &", "sh"};
  for (const std::string& a : args) all.push_back(text ? pathio::wellFormedUtf8(a) : a);
  std::vector<char*> argv;
  for (std::string& a : all) argv.push_back(&a[0]);
  argv.push_back(nullptr);
  // The program may outlive the host, and would keep its ports and locks.
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  const short descriptors = keepDescriptorsFromChild(&actions);
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  sigset_t none, defaults;
  sigemptyset(&none);
  sigemptyset(&defaults);
  for (int signal : {SIGTERM, SIGPIPE, SIGINT, SIGHUP, SIGCHLD}) sigaddset(&defaults, signal);
  posix_spawnattr_setsigmask(&attributes, &none);
  posix_spawnattr_setsigdefault(&attributes, &defaults);
  posix_spawnattr_setflags(&attributes, (short) (POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | descriptors));
  pid_t pid = -1;
  const int spawned = posix_spawn(&pid, argv[0], &actions, &attributes, argv.data(), environ);
  posix_spawnattr_destroy(&attributes);
  posix_spawn_file_actions_destroy(&actions);
  if (spawned != 0) return false;
  int status = 0;
  while (waitpid(pid, &status, 0) < 0)
    if (errno != EINTR) return true; // reaped elsewhere (SIGCHLD ignored)
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace dialogprogram
} // namespace detail
} // namespace sonore
#endif
