// SPDX-License-Identifier: Apache-2.0
//
// An application built on the SDK: the object that owns the process, and the
// main() that runs it.
//
// ── Not for plugins, and not the plugin standalone ─────────────────────────
//
// A plugin has no application: the host owns the process, its loop and its
// lifetime, and a plugin that made an application singleton would be a second
// one inside somebody else's. standalone.h's main() is the PLUGIN standalone
// and stays what it is. This is for programs that are applications in their
// own right -- an editor, a librarian, a tool -- in the reference's shape:
// subclass Application, answer initialise() and shutdown(), and
// SONORE_START_APPLICATION(MyApp) writes main (and WinMain) for you.
//
// ── What run() does, in order ──────────────────────────────────────────────
//
//   1. The command line, as UTF-8 (on Windows from GetCommandLineW, because
//      main's argv is in the ANSI code page and loses every name outside it).
//   2. MessageManager::getInstance() on this thread, which makes it the
//      message thread, and the unhandled-exception hook pointed at the app.
//   3. If moreThanOneInstanceAllowed() is false: the single-instance lock.
//      The second instance hands its command line to the first, whose
//      anotherInstanceStarted() receives it, and exits without initialising.
//   4. The platform's quit requests wired to systemRequestedQuit(): Windows'
//      end-of-session query and console Ctrl+C/close, AppKit's
//      applicationShouldTerminate: (Cmd-Q, the Dock, log-out), and SIGINT /
//      SIGTERM on Linux through a self-pipe the loop polls.
//   5. initialise(), the dispatch loop until quit(), shutdown(), and the
//      return value.
//
// When the SESSION ends -- log-out, restart -- shutdown() runs inside the
// system's own notice of it, on Windows and macOS: once that is answered the
// process may be ended at any moment, and on macOS it is ended by AppKit, with
// the loop never returning. So save in shutdown(), not in the destructor.
//
// ── The single-instance lock and its message ───────────────────────────────
//
// Windows: a named mutex in the session's namespace -- the kernel drops it
// with the last handle, so an instance that crashed cannot leave the lock
// held. macOS and Linux: flock on a file in the temporary directory, which the
// kernel likewise releases with the process. A lock that is held does not mean
// that somebody is listening: the first instance may only just have taken it,
// or may be in shutdown(), saving for some seconds after its loop has ended. So
// the second waits, up to thirty seconds, until EITHER the first has taken the
// command line OR the lock is its own; then it runs as the first, and opens the
// file itself. From the end of its loop on the first takes no more of them.
//
// The command line travels tagged with the application's name, so every other
// Sonore program ignores it. On Windows it is WM_COPYDATA sent to the first
// instance's own session window, whose answer says whether it was taken; on
// macOS MessageManager::broadcastMessage (a distributed notification), which
// the first answers with one of its own; on Linux, where broadcastMessage has
// no transport, an abstract-namespace Unix socket the first instance listens
// on, and closes once it has read the whole line (detail::app::handOver).
//
// ── Unhandled exceptions ───────────────────────────────────────────────────
//
// An exception thrown by a queued callback, by a window procedure in
// document_window.h, by initialise() or shutdown() reaches
// unhandledException() and the program carries on (the loop is re-entered);
// the default prints it to stderr. Nothing unwinds into the OS's loop.
//
// RUN in child processes on all three: the lifecycle, the lock and the
// forwarded command line between two processes, and each system's way of
// asking for the end.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "message_manager.h"
#include "win_class.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#if defined(_MSC_VER)
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#endif
#elif defined(__APPLE__)
#include <cerrno>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/file.h>
#include <unistd.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace sonore {

class Application;

namespace detail {
namespace app {

inline Application*& current() {
  static Application* instance = nullptr;
  return instance;
}

/** The command line as the arguments arrived, written the way Windows'
 *  own argv parser (CommandLineToArgvW) reads it back: quoted where an
 *  argument has a space or a quote in it, each quote escaped, and a run of
 *  backslashes doubled where it ends at a quote or at the closing quote.
 *  Backslashes anywhere else are literal. Doubling only the run before a
 *  quote is what keeps "C:\My Dir\" from reading its closing quote as an
 *  escaped one and swallowing every argument after it. */
inline std::string joinArguments(const std::vector<std::string>& args) {
  std::string out;
  for (size_t i = 0; i < args.size(); ++i) {
    if (i) out += ' ';
    const std::string& a = args[i];
    const bool quote = a.empty() || a.find_first_of(" \t\"") != std::string::npos;
    if (!quote) {
      out += a;
      continue;
    }
    out += '"';
    for (size_t k = 0;; ++k) {
      size_t backslashes = 0;
      while (k < a.size() && a[k] == '\\') {
        ++k;
        ++backslashes;
      }
      if (k == a.size()) {
        out.append(backslashes * 2, '\\');
        break;
      }
      if (a[k] == '"') {
        out.append(backslashes * 2 + 1, '\\');
      } else {
        out.append(backslashes, '\\');
      }
      out += a[k];
    }
    out += '"';
  }
  return out;
}

/** The inverse of joinArguments, by the same rules: spaces separate, double
 *  quotes group, and a run of backslashes is literal unless a quote follows
 *  it -- then each pair is one backslash, and an odd one left over makes
 *  the quote a literal one. */
inline std::vector<std::string> splitArguments(const std::string& line) {
  std::vector<std::string> out;
  std::string current;
  bool inQuotes = false, have = false;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == '\\') {
      size_t backslashes = 0;
      while (i < line.size() && line[i] == '\\') {
        ++i;
        ++backslashes;
      }
      have = true;
      if (i < line.size() && line[i] == '"') {
        current.append(backslashes / 2, '\\');
        if (backslashes % 2) {
          current += '"';
          continue; // the quote was this run's: the loop moves past it
        }
      } else {
        current.append(backslashes, '\\');
      }
      --i; // what follows the run is read on its own
    } else if (c == '"') {
      inQuotes = !inQuotes;
      have = true;
    } else if ((c == ' ' || c == '\t') && !inQuotes) {
      if (have) out.push_back(current);
      current.clear();
      have = false;
    } else {
      current += c;
      have = true;
    }
  }
  if (have) out.push_back(current);
  return out;
}

/** A name every OS accepts in a mutex, a file or a socket, and short enough
 *  for each. One that had to be changed for that gets a hash of the whole:
 *  two names in Japanese were the same row of underscores, and of those two
 *  applications only one could run at a time. */
inline std::string safeName(const std::string& name) {
  constexpr size_t kLongest = 64;
  uint64_t hash = 14695981039346656037ULL; // FNV-1a
  bool changed = name.size() > kLongest;
  std::string out;
  for (char c : name) {
    hash = (hash ^ (uint8_t) c) * 1099511628211ULL;
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.';
    if (!ok) changed = true;
    if (out.size() < kLongest) out += ok ? c : '_';
  }
  if (changed) {
    char suffix[24];
    std::snprintf(suffix, sizeof(suffix), "-%016llx", (unsigned long long) hash);
    out += suffix;
  }
  return out.empty() ? std::string("app") : out;
}

/** The forwarded command line: tag, name, line, separated by 0x1F (a byte no
 *  application name or UTF-8 text contains by accident). */
constexpr const char* kForwardTag = "SonoreApplication";

inline std::string forwardMessage(const std::string& appName, const std::string& line) {
  return std::string(kForwardTag) + '\x1f' + appName + '\x1f' + line;
}

/** The first instance's answer on macOS: it has taken this line. */
inline std::string takenMessage(const std::string& appName, const std::string& line) {
  return "SonoreApplicationTaken\x1f" + appName + '\x1f' + line;
}

/** On macOS, from an instance that now holds the lock: whoever waits has told
 *  a process that is gone. */
inline std::string nowFirstMessage(const std::string& appName) {
  return "SonoreApplicationFirst\x1f" + appName;
}

/** How long a second instance waits for the first to take its command line,
 *  or to be gone. */
constexpr int kForwardWaitMs = 30000;

/** macOS: and how long, once the first is gone, for an answer still on its way. */
constexpr int kLastAnswerMs = 500;

/** The line, if `message` is a forward for `appName`. */
inline bool parseForward(const std::string& message, const std::string& appName,
                         std::string* line) {
  const std::string head = std::string(kForwardTag) + '\x1f' + appName + '\x1f';
  if (message.compare(0, head.size(), head) != 0) return false;
  *line = message.substr(head.size());
  return true;
}

/**
 * The single-instance lock. Held from acquire() until release() or the
 * destructor -- and by the kernel only for as long as the process lives, so
 * a crash cannot leave it taken.
 */
class InstanceLock {
public:
  explicit InstanceLock(const std::string& appName) : name_(safeName(appName)) {}
  ~InstanceLock() { release(); }
  InstanceLock(const InstanceLock&) = delete;
  InstanceLock& operator=(const InstanceLock&) = delete;

  /** True when this process may run: it now holds the lock, or there is
   *  nowhere to keep one. False when another process holds it. */
  bool acquire() {
    if (held_) return true;
#if defined(_WIN32)
    // Local\: one lock per log-in session, as one instance per user means.
    const std::wstring wide = L"Local\\SonoreApplication-" + widen(name_);
    HANDLE m = CreateMutexW(nullptr, FALSE, wide.c_str());
    if (!m) return false;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      // Somebody else's: our handle would keep the mutex alive after they
      // exit, and then nobody would ever get it.
      CloseHandle(m);
      return false;
    }
    mutex_ = m;
#else
    const char* tmp = std::getenv("TMPDIR");
    std::string dir = tmp && *tmp ? tmp : "/tmp";
    if (dir.back() != '/') dir += '/';
    const std::string file = ".sonore-app-" + name_ + "-" + std::to_string((long) getuid()) + ".lock";
    fd_ = open((dir + file).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0) fd_ = open(("/tmp/" + file).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    // Only a lock somebody HOLDS means another instance. With a TMPDIR that is
    // gone or cannot be written to, this said so too, and the application
    // handed its command line to nobody and quit, every time it was started.
    if (fd_ < 0) return true;
    if (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
      const bool taken = errno == EWOULDBLOCK || errno == EINTR;
      close(fd_);
      fd_ = -1;
      return !taken;
    }
#endif
    held_ = true;
    return true;
  }

  void release() {
    if (!held_) return;
    held_ = false;
#if defined(_WIN32)
    CloseHandle(mutex_);
    mutex_ = nullptr;
#else
    flock(fd_, LOCK_UN);
    close(fd_);
    fd_ = -1;
#endif
  }

  bool isHeld() const { return held_; }

private:
#if defined(_WIN32)
  static std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int) utf8.size(), nullptr, 0);
    std::wstring out((size_t) (n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int) utf8.size(), &out[0], n);
    return out;
  }
  HANDLE mutex_ = nullptr;
#else
  int fd_ = -1;
#endif
  std::string name_;
  bool held_ = false;
};

inline void forwardException(const std::exception* e);

} // namespace app
} // namespace detail

/**
 * The application: one per process, made by SONORE_START_APPLICATION (or
 * handed to Application::run) and destroyed after shutdown().
 *
 * Everything here runs on the message thread -- the main thread.
 */
class Application {
public:
  /** Made by the Factory given to run(), on the message thread, after the
   *  MessageManager exists. */
  Application() = default;
  /** Runs after shutdown(), on the message thread, while the MessageManager
   *  still exists. */
  virtual ~Application() = default;
  ///@{
  /** Not copyable: there is one per process. */
  Application(const Application&) = delete;
  Application& operator=(const Application&) = delete;
  ///@}

  /** The running application, or null (a plugin, or before run()). */
  static Application* getInstance() noexcept { return detail::app::current(); }

  // ── What a subclass answers ───────────────────────────────────────────────

  /** The name, which is also what a single-instance application is told
   *  apart by (the instance lock, the forwarded command line): keep it the
   *  same from one version to the next. */
  virtual const std::string getApplicationName() = 0;
  /** The version as text, for the application's own use -- an About box, a
   *  log line. Nothing here reads it. */
  virtual const std::string getApplicationVersion() = 0;

  /** False makes the application single-instance: a second launch hands
   *  its command line to this one (anotherInstanceStarted) and exits. True
   *  by default, as in the reference. */
  virtual bool moreThanOneInstanceAllowed() { return true; }

  /** The application starts: make its windows here. The command line is
   *  every argument after the program's name, re-joined by the Windows argv
   *  rules (quoted where an argument has a space or a quote in it), so
   *  CommandLineToArgvW splits it back into the same arguments.
   *  getCommandLineParameterArray() has them already split. */
  virtual void initialise(const std::string& commandLineParameters) = 0;

  /** The end: close windows, save, and release everything here. Called once,
   *  after the loop or, when the user's session is ending, before the system
   *  is told that it may go on -- and then the destructor may not run. */
  virtual void shutdown() = 0;

  /** The OS asked the application to quit -- the session is ending, Cmd-Q,
   *  Ctrl+C, SIGTERM. The default quits. */
  virtual void systemRequestedQuit() { quit(); }

  /** A second launch of a single-instance application, with its command
   *  line -- usually a file somebody opened from the desktop. Not called any
   *  more once this one is quitting: the second then waits for it to be gone
   *  and runs itself. */
  virtual void anotherInstanceStarted(const std::string& commandLine) { (void) commandLine; }

  /** Something threw where nothing caught it -- a queued callback, a window
   *  procedure, initialise or shutdown. `e` is null for something that is not
   *  a std::exception. The program carries on; the default prints it. */
  virtual void unhandledException(const std::exception* e, const std::string& sourceFilename,
                                  int lineNumber) {
    std::fprintf(stderr, "%s: unhandled exception: %s", getApplicationName().c_str(),
                 e ? e->what() : "(not a std::exception)");
    if (!sourceFilename.empty()) std::fprintf(stderr, " (%s:%d)", sourceFilename.c_str(), lineNumber);
    std::fprintf(stderr, "\n");
  }

  ///@{
  /** Mobile life-cycle calls in the reference; a desktop never makes them. */
  virtual void suspended() {}
  virtual void resumed() {}
  virtual void memoryWarningReceived() {}
  ///@}

  // ── What it can ask ──────────────────────────────────────────────────────

  /** End the dispatch loop, after whatever is already queued. Any thread. */
  static void quit() {
    MessageManager::stopDispatchLoop();
  }

  /** What run() -- and so main -- returns. 0 unless set. */
  void setApplicationReturnValue(int value) noexcept { returnValue_ = value; }
  /** What setApplicationReturnValue() set; 0 by default. */
  int getApplicationReturnValue() const noexcept { return returnValue_; }

  /** The command line run() was given (without the program's name). */
  static std::string getCommandLineParameters() {
    return detail::app::joinArguments(arguments());
  }
  /** The same arguments one per string, UTF-8 -- on Windows converted from
   *  the UTF-16 command line, so any file name arrives intact. */
  static std::vector<std::string> getCommandLineParameterArray() { return arguments(); }

  /** True inside initialise(). */
  bool isInitialising() const noexcept { return initialising_; }

  /** True while an Application is running in this process, false in a
   *  plugin -- where getInstance() is null. */
  static bool isStandaloneApp() noexcept { return getInstance() != nullptr; }

  // ── Running one ──────────────────────────────────────────────────────────

  /** Makes the application with `new`: `[]() -> Application* { return new
   *  MyApp; }`. run() owns what it returns; null makes run() return 1. */
  using Factory = Application* (*) ();

  /**
   * The whole life of an application (see the header), from main's
   * arguments. On Windows argv is not used: the command line is read again
   * as UTF-16 and converted, so a file name in any script arrives intact.
   */
  static int main(int argc, char** argv, Factory create) {
    std::vector<std::string> args;
#if defined(_WIN32)
    (void) argc;
    (void) argv;
    int count = 0;
    if (LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &count)) {
      for (int i = 1; i < count; ++i) args.push_back(narrow(wide[i]));
      LocalFree(wide);
    }
    enablePerMonitorDpi();
#else
    for (int i = 1; i < argc; ++i) args.push_back(argv[i] ? argv[i] : "");
#endif
    return run(create, args);
  }

  /** The same, with the arguments given: for a test, or a host program that
   *  parsed its own. */
  static int run(Factory create, const std::vector<std::string>& args);

private:
  static std::vector<std::string>& arguments() {
    static std::vector<std::string> args;
    return args;
  }

#if defined(_WIN32)
  static std::string narrow(const wchar_t* wide) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string out((size_t) n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, &out[0], n, nullptr, nullptr);
    return out;
  }

  /** Per-monitor DPI awareness (v2) for an application that declared none in
   *  its manifest, as the reference does: without it Windows bitmap-scales
   *  every window on a scaled display. Resolved at run time (Windows 10
   *  1703+); a manifest that said otherwise is left alone. */
  static void enablePerMonitorDpi() {
    typedef BOOL(WINAPI * SetContextFn)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    auto set = (SetContextFn) (void*) GetProcAddress(user32, "SetProcessDpiAwarenessContext");
    if (set) set((HANDLE) (LONG_PTR) -4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
  }
#endif

  int returnValue_ = 0;
  bool initialising_ = false;
};

namespace detail {
namespace app {

/** MessageManager's hook, pointed at the running application. */
inline void forwardException(const std::exception* e) {
  if (Application* a = current()) a->unhandledException(e, std::string(), 0);
}

/** What the end of the session calls: the application's shutdown(), once.
 *  run()'s, while its loop runs. */
inline std::function<void()>& sessionEnd() {
  static std::function<void()> shutDown;
  return shutDown;
}

/** systemRequestedQuit(), from a callback of the system's that no exception
 *  may leave. Whether the application is quitting now. */
inline bool askToQuit() {
  try {
    if (Application* a = current()) a->systemRequestedQuit();
  } catch (const std::exception& e) {
    forwardException(&e);
  } catch (...) {
    forwardException(nullptr);
  }
  MessageManager* mm = MessageManager::getInstanceWithoutCreating();
  return mm && mm->hasStopMessageBeenSent();
}

/** Hears the forwarded command lines (macOS, and Windows from an older
 *  build). */
class ForwardListener : public MessageManager::BroadcastListener {
public:
  explicit ForwardListener(std::string name) : name_(std::move(name)) {}
  void broadcastMessageReceived(const std::string& message) override {
    std::string line;
    if (!parseForward(message, name_, &line)) return;
#if defined(__APPLE__)
    // Quitting already: unanswered, the second instance opens it itself.
    if (MessageManager::hasStopMessageBeenSent()) return;
    MessageManager::broadcastMessage(takenMessage(name_, line));
#endif
    if (Application* a = current()) a->anotherInstanceStarted(line);
  }

private:
  std::string name_;
};

#if defined(_WIN32)

/**
 * A hidden top-level window, because the session's end is told only to
 * top-level windows -- the message manager's window is message-only and never
 * hears it. Its title names the application, which is how a test (or an
 * installer) finds it.
 */
class SessionWindow {
public:
  explicit SessionWindow(const std::string& appName) {
    const wchar_t* cls = windowClass();
    if (!cls) return;
    const std::string title = "SonoreApplication:" + appName;
    const int n = MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, nullptr, 0);
    std::wstring wide((size_t) (n > 0 ? n : 1), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, &wide[0], n);
    hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, cls, wide.c_str(), WS_POPUP, 0, 0, 0, 0, nullptr,
                            nullptr, module(), nullptr);
  }
  ~SessionWindow() {
    if (hwnd_) DestroyWindow(hwnd_);
  }
  SessionWindow(const SessionWindow&) = delete;
  SessionWindow& operator=(const SessionWindow&) = delete;

  /** Whether a second instance's command line is taken. Not once the
   *  application is shutting down, though the window stays: the end of the
   *  session is still told to it. Message thread. */
  static bool& takesCommandLines() {
    static bool takes = true;
    return takes;
  }

private:
  static HMODULE module() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR) &SessionWindow::module, &m);
    return m;
  }

  static const wchar_t* windowClass() {
    static std::wstring name;
    static ATOM atom = 0;
    if (atom) return name.c_str();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &SessionWindow::proc;
    wc.hInstance = module();
    atom = windowdetail::registerOwnClass(wc, L"SonoreAppSession", name);
    return atom ? name.c_str() : nullptr;
  }

  static LRESULT CALLBACK proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_COPYDATA) {
      // A second instance's command line (handOver). Copied and queued, as the
      // message window does with a broadcast: the sender is blocked until this
      // returns. Refused once the loop is to end, which it would do first.
      if (!takesCommandLines() || MessageManager::hasStopMessageBeenSent()) return FALSE;
      const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lp);
      if (data && data->dwData == detail::msgloop::kBroadcastTag) {
        const size_t size = (std::min)((size_t) data->cbData, (size_t) 1 << 20);
        const std::string text(data->lpData ? static_cast<const char*>(data->lpData) : "",
                               data->lpData ? size : 0);
        MessageManager::callAsync([text]() {
          Application* a = current();
          std::string line;
          if (a && parseForward(text, a->getApplicationName(), &line)) a->anotherInstanceStarted(line);
        });
        return TRUE;
      }
    }
    if (message == WM_QUERYENDSESSION) {
      // The reference's answer: ask the application, and agree to end only
      // if it has decided to quit.
      return askToQuit() ? TRUE : FALSE;
    }
    if (message == WM_ENDSESSION) {
      // It is ending. Windows may end the process as soon as every window has
      // answered this, which was before the loop had got to shutdown().
      if (wp && sessionEnd()) sessionEnd()();
      return 0;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
  }

  HWND hwnd_ = nullptr;
};

/**
 * Hand a second instance's command line to the first one ITSELF, and wait
 * for it to take it. False when it has, or when the wait was too long; true
 * when the first has gone and this process holds the lock.
 *
 * broadcastMessage gives every recipient two seconds and skips one that looks
 * hung -- right for a broadcast, wrong here: the first instance is often still
 * in initialise(), loading the file it was opened with, and does not pump
 * until that is over. Two files opened together from Explorer start two
 * processes at once, and the second file was dropped. So the first
 * instance's session window is found by its title (it appears just after the
 * lock is taken, so a moment's absence is waited out) and sent the line, with
 * no hung-window shortcut, for as long as kForwardWaitMs: a hidden process
 * that has nothing else to do waits rather than lose the file. And one that is
 * shutting down never takes it, so the lock is tried each time as well.
 */
inline bool handOver(InstanceLock& lock, const std::string& appName, const std::string& line) {
  const std::string message = forwardMessage(appName, line);
  const std::string title = "SonoreApplication:" + appName;
  const int n = MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, nullptr, 0);
  std::wstring wide((size_t) (n > 0 ? n : 1), L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, title.c_str(), -1, &wide[0], n);
  COPYDATASTRUCT data{};
  data.dwData = detail::msgloop::kBroadcastTag;
  data.cbData = (DWORD) message.size();
  data.lpData = (void*) message.data();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kForwardWaitMs);
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    if (lock.acquire()) return true;
    if (left <= 0) return false;
    if (HWND first = FindWindowW(nullptr, wide.c_str())) {
      DWORD_PTR taken = 0;
      if (SendMessageTimeoutW(first, WM_COPYDATA, 0, (LPARAM) &data, SMTO_NORMAL, (UINT) left,
                              &taken) != 0 &&
          taken == TRUE)
        return false;
    }
    Sleep(50);
  }
}

/** How long a closed console's handler holds the process open for shutdown.
 *  Windows itself ends it after five seconds; this is only the backstop. */
constexpr int kConsoleCloseGraceMs = 10000;

/** What a closed console's handler waits for: run() past shutdown() and the
 *  application's destruction. Reset by each run(). */
struct ConsoleCloseWait {
  std::mutex mutex;
  std::condition_variable changed;
  bool finished = false;

  void set(bool value) {
    std::lock_guard<std::mutex> lock(mutex);
    finished = value;
    changed.notify_all();
  }
};

inline ConsoleCloseWait& consoleCloseWait() {
  static ConsoleCloseWait wait;
  return wait;
}

/** Ctrl+C, Ctrl+Break and closing the console arrive on a thread of the
 *  system's; the request is queued for the message thread. */
inline BOOL WINAPI consoleHandler(DWORD type) {
  if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT && type != CTRL_CLOSE_EVENT) return FALSE;
  const bool queued = MessageManager::callAsync([]() {
    if (Application* a = current()) a->systemRequestedQuit();
  });
  // A Ctrl+C is over when this returns and the process carries on. A CLOSE
  // is not: Windows ends the process as soon as the handler returns, and
  // returning at once ended it before the loop had even run the request --
  // no shutdown(), no destructors, every unsaved setting lost. So the
  // handler waits for run() to be done with the application. Windows holds
  // a lock while a handler runs that SetConsoleCtrlHandler also takes, so
  // run() raises the flag BEFORE it removes this handler, never after.
  if (queued && type == CTRL_CLOSE_EVENT) {
    ConsoleCloseWait& wait = consoleCloseWait();
    std::unique_lock<std::mutex> lock(wait.mutex);
    wait.changed.wait_for(lock, std::chrono::milliseconds(kConsoleCloseGraceMs),
                          [&wait]() { return wait.finished; });
  }
  return queued ? TRUE : FALSE;
}

#elif defined(__APPLE__)

template <typename Ret, typename... Args>
Ret objc(id target, const char* selector, Args... args) {
  using Fn = Ret (*)(id, SEL, Args...);
  return reinterpret_cast<Fn>(objc_msgSend)(target, sel_registerName(selector), args...);
}

/** Whether AppKit is being asked to quit because the session ends: that
 *  request is an Apple event with a reason, which nothing else's has. */
inline bool sessionIsEnding() {
  id manager = objc<id>((id) objc_getClass("NSAppleEventManager"), "sharedAppleEventManager");
  id event = manager ? objc<id>(manager, "currentAppleEvent") : nullptr;
  const unsigned int kQuitReason = 0x7768793fu; // kAEQuitReason, 'why?'
  return event && objc<id>(event, "attributeDescriptorForKeyword:", kQuitReason);
}

/** applicationShouldTerminate: -- Cmd-Q, the Dock's Quit, log-out. The
 *  application decides (systemRequestedQuit). AppKit is told to cancel
 *  (NSTerminateCancel, 0) and the loop ends through quit() as everywhere
 *  else -- but not when the session is ending: the system took that for a
 *  refusal, and every log-out and restart stopped at this application. Then
 *  it is NSTerminateNow, 1, and AppKit ends the process after
 *  applicationWillTerminate:. */
inline unsigned long appDelegateShouldTerminate(id, SEL, id) {
  return askToQuit() && sessionIsEnding() ? 1ul : 0ul;
}

inline void appDelegateWillTerminate(id, SEL, id) {
  if (sessionEnd()) sessionEnd()();
}

/** application:openFile: -- a document opened from the Finder. As a command
 *  line, quoted where the path has a space in it, like the one a second
 *  instance sends; and queued, as that one is: the file an application is
 *  started with can be announced before initialise() has run. */
inline BOOL appDelegateOpenFile(id, SEL, id, id file) {
  if (!file) return NO;
  const char* utf8 = objc<const char*>(file, "UTF8String");
  if (!utf8) return NO;
  const std::string line = joinArguments({std::string(utf8)});
  MessageManager::callAsync([line]() {
    if (Application* a = current()) a->anotherInstanceStarted(line);
  });
  return YES;
}

/** Command-Q is a menu item, and an application that sets no menu had none:
 *  the key did nothing. One with its own sets it over this. */
inline void giveQuitMenu(id nsApp, const std::string& name) {
  if (objc<id>(nsApp, "mainMenu")) return;
  const auto text = [](const std::string& utf8) {
    return objc<id>((id) objc_getClass("NSString"), "stringWithUTF8String:", utf8.c_str());
  };
  const auto make = [](const char* cls) { return objc<id>(objc<id>((id) objc_getClass(cls), "alloc"), "init"); };
  id bar = make("NSMenu"), menu = make("NSMenu"), item = make("NSMenuItem");
  objc<id>(menu, "addItemWithTitle:action:keyEquivalent:", text("Hide " + name), sel_registerName("hide:"), text("h"));
  objc<id>(menu, "addItemWithTitle:action:keyEquivalent:", text("Quit " + name), sel_registerName("terminate:"),
           text("q"));
  objc<void>(item, "setSubmenu:", menu);
  objc<void>(bar, "addItem:", item);
  objc<void>(nsApp, "setMainMenu:", bar);
  for (id mine : {item, menu, bar}) objc<void>(mine, "release");
}

/**
 * Hand a second instance's command line to the first and wait until it says
 * that it has it. False when it does, or when the wait was too long (a first
 * instance of an older build takes the line and does not answer); true when
 * the first has gone and this process holds the lock.
 *
 * Sent once: a first instance still in initialise() hears it afterwards. Only
 * another first, which was not there to hear it, is sent it again.
 */
inline bool handOver(InstanceLock& lock, const std::string& appName, const std::string& line) {
  struct Answers : MessageManager::BroadcastListener {
    std::string taken, nowFirst;
    bool isTaken = false, sendAgain = true, sent = false;
    void broadcastMessageReceived(const std::string& message) override {
      if (message == taken) isTaken = true;
      if (message == nowFirst) sendAgain = true;
    }
  } answers;
  answers.taken = takenMessage(appName, line);
  answers.nowFirst = nowFirstMessage(appName);
  MessageManager* mm = MessageManager::getInstance();
  mm->registerBroadcastListener(&answers);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kForwardWaitMs);
  bool first = false;
  while (!answers.isTaken && std::chrono::steady_clock::now() < deadline) {
    first = lock.acquire();
    if (first) {
      // One that quits over the very line it took lets the lock go before its
      // answer is here, and both of them opened the file.
      const auto enough = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLastAnswerMs);
      while (answers.sent && !answers.isTaken && std::chrono::steady_clock::now() < enough)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
      if (answers.isTaken) {
        lock.release();
        first = false;
      }
      break;
    }
    if (answers.sendAgain) {
      answers.sendAgain = false;
      if (!MessageManager::broadcastMessage(forwardMessage(appName, line))) break;
      answers.sent = true;
    }
    // The run loop alone, not AppKit's: this process shows nothing.
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
  }
  mm->deregisterBroadcastListener(&answers);
  return first;
}

inline Class appDelegateClass() {
  static Class klass = [] {
    char name[96];
    std::snprintf(name, sizeof(name), "SonoreAppDelegate_%llx",
                  (unsigned long long) (uintptr_t) (void*) &appDelegateShouldTerminate);
    if (Class existing = objc_getClass(name)) return existing;
    Class c = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);
    if (!c) return objc_getClass(name);
    class_addMethod(c, sel_registerName("applicationShouldTerminate:"),
                    (IMP) appDelegateShouldTerminate, "L@:@");
    class_addMethod(c, sel_registerName("applicationWillTerminate:"),
                    (IMP) appDelegateWillTerminate, "v@:@");
    class_addMethod(c, sel_registerName("application:openFile:"), (IMP) appDelegateOpenFile,
                    "c@:@@");
    objc_registerClassPair(c);
    return c;
  }();
  return klass;
}

#else

/** The write end of the self-pipe a signal handler may touch: write() is
 *  async-signal-safe, callAsync is not. */
inline std::atomic<int>& signalPipeWrite() {
  static std::atomic<int> fd{-1};
  return fd;
}

inline void quitSignalHandler(int) {
  const int fd = signalPipeWrite().load();
  if (fd >= 0) {
    const char byte = 1;
    const ssize_t ignored = write(fd, &byte, 1);
    (void) ignored;
  }
}

/** The abstract-namespace address for an application's forwarding socket:
 *  no file to clean up, and gone with the process. */
inline socklen_t forwardAddress(const std::string& appName, sockaddr_un* address) {
  std::memset(address, 0, sizeof(*address));
  address->sun_family = AF_UNIX;
  const std::string name =
      "sonore-app-" + safeName(appName) + "-" + std::to_string((long) getuid());
  const size_t room = sizeof(address->sun_path) - 1; // more than safeName() and a user id take
  const size_t length = name.size() < room ? name.size() : room;
  std::memcpy(address->sun_path + 1, name.data(), length); // sun_path[0] = 0: abstract
  return (socklen_t) (offsetof(sockaddr_un, sun_path) + 1 + length);
}

/** The most of a command line that is handed over. */
constexpr size_t kLongestForward = (size_t) 1 << 20;

/** The first instance's side of handOver(): one line off the listening
 *  socket. False when the sender did not finish it. */
inline bool receiveForward(int listener, std::string* line) {
  const int peer = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
  if (peer < 0) return false;
  timeval wait{1, 0}; // a sender that stalls must not stall us
  setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
  char buffer[4096];
  ssize_t got = 0;
  while (line->size() <= kLongestForward) {
    got = read(peer, buffer, sizeof(buffer));
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) break;
    line->append(buffer, (size_t) got);
  }
  close(peer);
  return got == 0;
}

/**
 * Hand a second instance's command line to the first and wait until it has
 * read it. False when it has, or when the wait was too long; true when the
 * first has gone and this process holds the lock.
 *
 * A connection is not enough: the system accepts it on the first instance's
 * behalf, which may be past its loop and never look again. But the first
 * closes its end once it has read the line to the end, which is a plain end
 * of stream here; and where it went, or closed its listener, without reading
 * it, the system says so with an error. So an older build, which closes too,
 * is understood as well.
 */
inline bool handOver(InstanceLock& lock, const std::string& appName, const std::string& line) {
  sockaddr_un address;
  const socklen_t length = forwardAddress(appName, &address);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kForwardWaitMs);
  for (;;) {
    if (lock.acquire()) return true;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    if (left <= 0) return false;
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    timeval wait{(time_t) (left / 1000), (suseconds_t) (left % 1000 * 1000)};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    bool taken = false;
    if (connect(fd, (const sockaddr*) &address, length) == 0) {
      const size_t size = line.size() < kLongestForward ? line.size() : kLongestForward;
      size_t sent = 0;
      while (sent < size) {
        const ssize_t n = send(fd, line.data() + sent, size - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sent += (size_t) n;
      }
      if (sent == size && shutdown(fd, SHUT_WR) == 0) {
        char none;
        ssize_t end;
        do end = read(fd, &none, 1);
        while (end < 0 && errno == EINTR);
        taken = end == 0;
      }
    }
    close(fd);
    if (taken) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

#endif

} // namespace app
} // namespace detail

inline int Application::run(Factory create, const std::vector<std::string>& args) {
  if (!create) return 1;
  arguments() = args;
  const std::string commandLine = detail::app::joinArguments(args);

  MessageManager* mm = MessageManager::getInstance();
  std::unique_ptr<Application> app(create());
  if (!app) {
    MessageManager::deleteInstance();
    return 1;
  }
  detail::app::current() = app.get();
  MessageManager::setUnhandledExceptionHandler(&detail::app::forwardException);
  const std::string name = app->getApplicationName();

  auto finish = [&app](int code) {
    detail::app::current() = nullptr;
    MessageManager::setUnhandledExceptionHandler(nullptr);
    app.reset();
    MessageManager::deleteInstance();
    return code;
  };

  // ── One instance ──────────────────────────────────────────────────────────
  detail::app::InstanceLock lock(name);
#if defined(_WIN32) || defined(__APPLE__)
  detail::app::ForwardListener listener(name);
#else
  int listenFd = -1;
#endif
  if (!app->moreThanOneInstanceAllowed()) {
#if defined(_WIN32) || defined(__APPLE__)
    // Listening BEFORE the lock is taken. On Windows this is for a second
    // instance of an older build, which broadcasts.
    mm->registerBroadcastListener(&listener);
#endif
    if (!lock.acquire()) {
#if defined(_WIN32) || defined(__APPLE__)
      mm->deregisterBroadcastListener(&listener); // it is not the one to hear them
#endif
      if (!detail::app::handOver(lock, name, commandLine)) return finish(0);
      // The first has gone meanwhile, and this one is the first.
#if defined(_WIN32) || defined(__APPLE__)
      mm->registerBroadcastListener(&listener);
#endif
    }
#if defined(__APPLE__)
    MessageManager::broadcastMessage(detail::app::nowFirstMessage(name));
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
    sockaddr_un address;
    const socklen_t length = detail::app::forwardAddress(name, &address);
    listenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listenFd >= 0 && (bind(listenFd, (const sockaddr*) &address, length) != 0 ||
                          listen(listenFd, 8) != 0)) {
      close(listenFd);
      listenFd = -1;
    }
    if (listenFd >= 0)
      mm->registerFdCallback(listenFd, [mm](int fd) {
        // Quitting already: left where it is, it is refused when the listener
        // closes, and the second instance opens it itself.
        if (MessageManager::hasStopMessageBeenSent()) {
          mm->unregisterFdCallback(fd);
          return;
        }
        std::string line;
        if (!detail::app::receiveForward(fd, &line)) return;
        if (Application* a = detail::app::current()) a->anotherInstanceStarted(line);
      });
#endif
  }

  // ── The OS's quit requests ───────────────────────────────────────────────
#if defined(_WIN32)
  detail::app::SessionWindow::takesCommandLines() = true;
  detail::app::SessionWindow session(name);
  detail::app::consoleCloseWait().set(false);
  SetConsoleCtrlHandler(&detail::app::consoleHandler, TRUE);
#elif defined(__APPLE__)
  id nsApp = detail::app::objc<id>((id) objc_getClass("NSApplication"), "sharedApplication");
  id delegate = nullptr;
  if (nsApp) {
    // NSApplicationActivationPolicyRegular: a Dock icon and a menu bar.
    detail::app::objc<BOOL>(nsApp, "setActivationPolicy:", (long) 0);
    delegate = detail::app::objc<id>(
        detail::app::objc<id>((id) detail::app::appDelegateClass(), "alloc"), "init");
    if (delegate) detail::app::objc<void>(nsApp, "setDelegate:", delegate);
    // The arguments are initialise()'s. AppKit takes each for a document as
    // well, and the file an application was started with was opened twice.
    using detail::app::objc;
    const auto text = [](const char* utf8) {
      return objc<id>((id) objc_getClass("NSString"), "stringWithUTF8String:", utf8);
    };
    id off = objc<id>((id) objc_getClass("NSDictionary"), "dictionaryWithObject:forKey:", text("NO"),
                      text("NSTreatUnknownArgumentsAsOpen"));
    objc<void>(objc<id>((id) objc_getClass("NSUserDefaults"), "standardUserDefaults"), "registerDefaults:", off);
    detail::app::giveQuitMenu(nsApp, name);
    objc<void>(nsApp, "finishLaunching");
  }
#else
  int signalPipe[2] = {-1, -1};
  if (pipe(signalPipe) == 0) {
    for (int fd : signalPipe) fcntl(fd, F_SETFD, FD_CLOEXEC);
    for (int fd : signalPipe) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    detail::app::signalPipeWrite().store(signalPipe[1]);
    const int readEnd = signalPipe[0];
    mm->registerFdCallback(readEnd, [readEnd](int) {
      char drain[16];
      if (read(readEnd, drain, sizeof(drain)) <= 0) return;
      if (Application* a = detail::app::current()) a->systemRequestedQuit();
    });
    std::signal(SIGINT, &detail::app::quitSignalHandler);
    std::signal(SIGTERM, &detail::app::quitSignalHandler);
  }
#endif

  // ── The application ──────────────────────────────────────────────────────
  app->initialising_ = true;
  try {
    app->initialise(commandLine);
  } catch (const std::exception& e) {
    app->unhandledException(&e, __FILE__, __LINE__);
  } catch (...) {
    app->unhandledException(nullptr, __FILE__, __LINE__);
  }
  app->initialising_ = false;

  bool over = false;
  const auto shutDown = [&]() {
    if (over) return;
    over = true;
    // No more command lines: what would run anotherInstanceStarted() is over.
    // The lock is held until shutdown() has saved, and a second instance
    // started from here on waits for that (handOver).
#if defined(_WIN32)
    detail::app::SessionWindow::takesCommandLines() = false;
    mm->deregisterBroadcastListener(&listener);
#elif defined(__APPLE__)
    mm->deregisterBroadcastListener(&listener);
#else
    if (listenFd >= 0) {
      mm->unregisterFdCallback(listenFd);
      close(listenFd);
      listenFd = -1;
    }
#endif
    try {
      app->shutdown();
    } catch (const std::exception& e) {
      app->unhandledException(&e, __FILE__, __LINE__);
    } catch (...) {
      app->unhandledException(nullptr, __FILE__, __LINE__);
    }
  };
  detail::app::sessionEnd() = shutDown;

  // Re-entered after anything that escapes it: the program carries on, as
  // the header promises, until quit().
  for (;;) {
    try {
      mm->runDispatchLoop();
      break;
    } catch (const std::exception& e) {
      app->unhandledException(&e, __FILE__, __LINE__);
    } catch (...) {
      app->unhandledException(nullptr, __FILE__, __LINE__);
    }
  }

  shutDown();
  detail::app::sessionEnd() = nullptr;
  const int code = app->getApplicationReturnValue();

#if defined(__APPLE__)
  if (nsApp && delegate) {
    detail::app::objc<void>(nsApp, "setDelegate:", (id) nullptr);
    detail::app::objc<void>(delegate, "release");
  }
#elif !defined(_WIN32)
  if (signalPipe[0] >= 0) {
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
    detail::app::signalPipeWrite().store(-1);
    mm->unregisterFdCallback(signalPipe[0]);
    close(signalPipe[0]);
    close(signalPipe[1]);
  }
#endif
  lock.release();
#if defined(_WIN32)
  const int result = finish(code);
  // Only now, with the application destroyed, is a closed console's handler
  // let go -- and before it is removed, which would wait for it: see
  // consoleHandler.
  detail::app::consoleCloseWait().set(true);
  SetConsoleCtrlHandler(&detail::app::consoleHandler, FALSE);
  return result;
#else
  return finish(code);
#endif
}

} // namespace sonore

/**
 * main (and, on Windows, WinMain) for an application class:
 *
 *   class MyApp : public sonore::Application { ... };
 *   SONORE_START_APPLICATION(MyApp)
 *
 * Both entry points are defined on Windows; the linker's subsystem picks one
 * (/SUBSYSTEM:WINDOWS for a GUI program with no console, WinMain), and either
 * reads the command line as UTF-16.
 */
#if defined(_WIN32)
#define SONORE_START_APPLICATION(AppClass)                                                       \
  static ::sonore::Application* sonoreCreateApplication() { return new AppClass(); }           \
  int main(int argc, char** argv) {                                                              \
    return ::sonore::Application::main(argc, argv, &sonoreCreateApplication);                   \
  }                                                                                              \
  int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {                                        \
    return ::sonore::Application::main(0, nullptr, &sonoreCreateApplication);                   \
  }
#else
#define SONORE_START_APPLICATION(AppClass)                                                       \
  static ::sonore::Application* sonoreCreateApplication() { return new AppClass(); }           \
  int main(int argc, char** argv) {                                                              \
    return ::sonore::Application::main(argc, argv, &sonoreCreateApplication);                   \
  }
#endif
