// SPDX-License-Identifier: Apache-2.0
// Application on macOS, as real processes: Quit, the end of the session, a
// file from the Finder, and a second launch of a single-instance application.
// The requests are the ones the system makes -- Apple events, which the child
// sends itself -- and the application shows nothing.
//
//   application_mac_test                      runs the tests
//   application_mac_test --child <log> <what> [arguments]
#include <sonore/application.h>

#include <csignal>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

std::string g_log, g_what;
void note(const std::string& line) {
  std::ofstream(g_log, std::ios::app) << line << "\n";
}

using sonore::detail::app::objc;
id cls(const char* name) { return (id) objc_getClass(name); }
id text(const char* utf8) { return objc<id>(cls("NSString"), "stringWithUTF8String:", utf8); }

/** The quit event, to this process: with the reason a log-out gives, or as
 *  the Dock sends it. */
void sendQuit(bool sessionEnds) {
  id self = objc<id>(cls("NSAppleEventDescriptor"), "currentProcessDescriptor");
  id event = objc<id>(cls("NSAppleEventDescriptor"),
                      "appleEventWithEventClass:eventID:targetDescriptor:returnID:transactionID:",
                      0x61657674u /* 'aevt' */, 0x71756974u /* 'quit' */, self, (short) -1, (int) 0);
  if (sessionEnds)
    objc<void>(event, "setAttributeDescriptor:forKeyword:",
               objc<id>(cls("NSAppleEventDescriptor"), "descriptorWithEnumCode:", 0x726c676fu /* 'rlgo' */),
               0x7768793fu /* 'why?' */);
  // NSAppleEventSendNoReply | NSAppleEventSendNeverInteract
  id error = nullptr;
  objc<id>(event, "sendEventWithOptions:timeout:error:", (unsigned long) 0x11, 5.0, &error);
  if (error) note("the event was not sent");
}

class ChildApp : public sonore::Application {
public:
  ~ChildApp() override {
    if (began_) note("destroyed"); // not of one that only handed its command line over
  }
  const std::string getApplicationName() override { return "SonoreMacAppTest"; }
  const std::string getApplicationVersion() override { return "1"; }
  // "one": ends when it hears of another. "one-saves": quits, and is long over it.
  bool moreThanOneInstanceAllowed() override { return g_what.compare(0, 3, "one") != 0; }
  void initialise(const std::string& line) override {
    began_ = true;
    setApplicationReturnValue(7);
    id app = objc<id>(cls("NSApplication"), "sharedApplication");
    objc<BOOL>(app, "setActivationPolicy:", (long) 2); // no Dock icon, no menu bar
    if (!moreThanOneInstanceAllowed()) {
      note("init:" + line);
      if (g_what == "one-saves") sonore::MessageManager::callAsync([]() { quit(); });
      return;
    }
    if (g_what == "file") {
      objc<BOOL>(objc<id>(app, "delegate"), "application:openFile:", app, text("/Music/My Song.wav"));
      note("init");
      return;
    }
    note("init");
    if (g_what == "command-q") {
      sonore::MessageManager::callAsync([app]() {
        struct Point {
          double x, y;
        };
        objc<void>(app, "sendEvent:",
                   objc<id>(cls("NSEvent"),
                            "keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:"
                            "charactersIgnoringModifiers:isARepeat:keyCode:",
                            10ul, Point{0.0, 0.0}, 1ul << 20, 0.0, 0l, (id) nullptr, text("q"), text("q"),
                            (BOOL) NO, (unsigned short) 12));
        sonore::MessageManager::callAsync([]() { quit(); }); // whether or not anybody heard
      });
      return;
    }
    const bool sessionEnds = g_what != "quit";
    sonore::MessageManager::callAsync([sessionEnds]() { sendQuit(sessionEnds); });
  }
  void systemRequestedQuit() override {
    note("asked");
    if (g_what == "refuse" && !refused_) {
      refused_ = true;
      sonore::MessageManager::callAsync([]() { sonore::Application::quit(); });
      return;
    }
    quit();
  }
  void anotherInstanceStarted(const std::string& line) override {
    const auto args = sonore::detail::app::splitArguments(line);
    note("file:" + std::to_string(args.size()) + ":" + (args.empty() ? "" : args[0]));
    quit();
  }
  void shutdown() override {
    if (g_what == "one-saves" && getCommandLineParameters() == "first") {
      note("saving");
      usleep(1500000);
    }
    note("shutdown");
  }

private:
  bool began_ = false, refused_ = false;
};

/** The child's log on one line, and its exit code: -1 when it had to be
 *  stopped. */
std::string run(const char* self, const char* what, int* code) {
  std::remove(g_log.c_str());
  std::fflush(stdout);
  const pid_t pid = fork();
  if (pid == 0) {
    execl(self, self, "--child", g_log.c_str(), what, (char*) nullptr);
    _exit(127);
  }
  *code = -1;
  for (int i = 0; i < 400 && *code == -1; ++i) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) *code = WIFEXITED(status) ? WEXITSTATUS(status) : -2;
    else usleep(50000);
  }
  if (*code == -1) {
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
  }
  std::stringstream all;
  all << std::ifstream(g_log).rdbuf();
  std::string log = all.str();
  for (char& c : log)
    if (c == '\n') c = ' ';
  std::printf("       %s: %s(exit %d)\n", what, log.c_str(), *code);
  return log;
}

std::string readLog() {
  std::stringstream all;
  all << std::ifstream(g_log).rdbuf();
  return all.str();
}

bool waitFor(const std::string& line) {
  for (int i = 0; i < 200; ++i) {
    if (readLog().find(line + "\n") != std::string::npos) return true;
    usleep(50000);
  }
  return false;
}

pid_t launch(const char* self, const char* what, const char* argument) {
  std::fflush(stdout);
  const pid_t pid = fork();
  if (pid != 0) return pid;
  execl(self, self, "--child", g_log.c_str(), what, argument, (char*) nullptr);
  _exit(127);
}

/** The exit code, or -1 when it had to be stopped, after ten seconds. */
int finish(pid_t pid) {
  for (int i = 0; i < 200; ++i) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
    usleep(50000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
  return -1;
}

} // namespace

int main(int argc, char** argv) {
  if (argc >= 4 && std::string(argv[1]) == "--child") {
    g_log = argv[2];
    g_what = argv[3];
    return sonore::Application::run([]() -> sonore::Application* { return new ChildApp; },
                                    std::vector<std::string>(argv + 4, argv + argc));
  }
  std::printf("Application, on macOS\n");
  char folder[] = "/tmp/sonore-app-test-XXXXXX";
  if (!mkdtemp(folder)) return 1;
  g_log = std::string(folder) + "/log";
  int code = 0;
  std::string log = run(argv[0], "quit", &code);
  check(log == "init asked shutdown destroyed " && code == 7,
        "Quit ends the loop: shutdown(), the destructor and the return value");
  log = run(argv[0], "logout", &code);
  check(log == "init asked shutdown " && code == 0,
        "at the end of the session shutdown() runs once and AppKit is let end the process");
  log = run(argv[0], "refuse", &code);
  check(log == "init asked shutdown destroyed " && code == 7, "an application that does not quit stops it");
  log = run(argv[0], "file", &code);
  check(log == "init file:1:/Music/My Song.wav shutdown destroyed ",
        "a file from the Finder is one argument, and comes after initialise()");
  log = run(argv[0], "command-q", &code);
  check(log == "init asked shutdown destroyed " && code == 7, "Command-Q asks an application that set no menu");

  // The first quits over the line it takes, so its answer and its end reach the
  // second at about the same time, in either order: more than once.
  int alone = 0;
  for (int i = 0; i < 6; ++i) {
    std::remove(g_log.c_str());
    const pid_t first = launch(argv[0], "one", "first");
    waitFor("init:first");
    const pid_t second = launch(argv[0], "one", "song.wav");
    const int secondCode = finish(second), firstCode = finish(first);
    if (secondCode == 0 && firstCode == 7 && readLog() == "init:first\nfile:1:song.wav\nshutdown\ndestroyed\n") ++alone;
  }
  std::printf("       %d of 6\n", alone);
  check(alone == 6, "a second launch hands its command line to the first, is told so, and exits");
  std::remove(g_log.c_str());
  const pid_t saving = launch(argv[0], "one-saves", "first");
  waitFor("saving");
  const pid_t late = launch(argv[0], "one-saves", "late.wav");
  code = finish(late);
  finish(saving);
  const std::string both = readLog();
  check(code == 7 && both.find("file:") == std::string::npos &&
            both.find("init:late.wav") != std::string::npos && both.find("shutdown") < both.find("init:late.wav"),
        "one started during shutdown() waits for that to end, and runs itself");
  std::remove(g_log.c_str());
  rmdir(folder);
  std::printf("%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
