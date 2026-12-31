// SPDX-License-Identifier: Apache-2.0
// Application on Linux, as real processes: one instance, the second
// one's command line -- also while the first is in a dialog or shutting down --
// the signals that end it, and what happens where the lock file has nowhere
// to go. app_windows_test.cpp does the same on Windows.
//
//   application_linux_test                       runs the tests
//   application_linux_test --child <log> <name> [arguments]
#include <sonore/application.h>

#include <csignal>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

std::string g_log, g_name;
void note(const std::string& line) {
  std::ofstream(g_log, std::ios::app) << line << "\n";
}

class ChildApp : public sonore::Application {
public:
  const std::string getApplicationName() override { return g_name; }
  const std::string getApplicationVersion() override { return "1"; }
  bool moreThanOneInstanceAllowed() override { return false; }
  void initialise(const std::string& line) override {
    note("init:" + line);
    if (line != "dialog") return;
    // Busy starting, with a dialog to come: a message that runs a loop.
    sonore::MessageManager::callAsync([]() {
      sonore::MessageManager::getInstance()->runDispatchLoopUntil(300);
      note("dialog closed");
    });
    usleep(700000);
  }
  void anotherInstanceStarted(const std::string& line) override {
    const auto args = sonore::detail::app::splitArguments(line);
    note("another:" + std::to_string(args.size()) + ":" + (args.empty() ? "" : args[0]));
    if (!args.empty() && args[0] == "quit") {
      setApplicationReturnValue(7);
      quit();
    }
  }
  void shutdown() override {
    if (getCommandLineParameters() == "saves") {
      note("saving");
      usleep(1000000);
    }
    note("shutdown");
  }
};

pid_t launch(const char* self, const std::vector<std::string>& extra, const char* tmpdir = nullptr) {
  std::fflush(stdout);
  const pid_t pid = fork();
  if (pid != 0) return pid;
  if (tmpdir) setenv("TMPDIR", tmpdir, 1);
  std::vector<std::string> args{self, "--child", g_log, g_name};
  args.insert(args.end(), extra.begin(), extra.end());
  std::vector<char*> argv;
  for (std::string& a : args) argv.push_back(&a[0]);
  argv.push_back(nullptr);
  execv(self, argv.data());
  _exit(127);
}

/** The exit code, or -1 when it had to be stopped. */
int finish(pid_t pid) {
  for (int i = 0; i < 400; ++i) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
    usleep(50000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
  return -1;
}

bool waitFor(const std::string& text) {
  for (int i = 0; i < 200; ++i) {
    std::stringstream all;
    all << std::ifstream(g_log).rdbuf();
    if (all.str().find(text) != std::string::npos) return true;
    usleep(50000);
  }
  return false;
}

} // namespace

int main(int argc, char** argv) {
  if (argc >= 4 && std::string(argv[1]) == "--child") {
    g_log = argv[2];
    g_name = argv[3];
    return sonore::Application::run([]() -> sonore::Application* { return new ChildApp; },
                                    std::vector<std::string>(argv + 4, argv + argc));
  }
  std::printf("Application, on Linux\n");
  char folder[] = "/tmp/sonore-app-test-XXXXXX";
  if (!mkdtemp(folder)) return 1;
  g_log = std::string(folder) + "/log";
  g_name = "SonoreAppTest-" + std::to_string((long) getpid());

  {
    sonore::detail::app::InstanceLock a(g_name + "-lock"), b(g_name + "-lock");
    check(a.acquire() && !b.acquire(), "one holder of the single-instance lock at a time");
    a.release();
    check(b.acquire(), "and another once it is released");
    // Two names of two Japanese characters, two that differ in what a file
    // name cannot hold, and two that differ far along.
    const std::string longName(120, 'n');
    const std::pair<std::string, std::string> names[] = {
        {"\xE9\x9F\xB3\xE6\xBA\x90", "\xE5\x8A\xB9\xE6\x9E\x9C"}, {"My App 1", "My App_1"}, {longName + "1", longName + "2"}};
    for (const auto& pair : names) {
      using namespace sonore::detail::app;
      InstanceLock one(pair.first), other(pair.second), same(pair.first);
      sockaddr_un x, y;
      const socklen_t xs = forwardAddress(pair.first, &x), ys = forwardAddress(pair.second, &y);
      const std::string uid = "-" + std::to_string((long) getuid());
      const std::string address(x.sun_path + 1, xs - offsetof(sockaddr_un, sun_path) - 1);
      check(one.acquire() && other.acquire() && !same.acquire() && (xs != ys || std::memcmp(&x, &y, xs) != 0) &&
                address.compare(address.size() - uid.size(), uid.size(), uid) == 0,
            "two applications with names that are only alike have a lock and an address each");
    }
  }

  const pid_t first = launch(argv[0], {"one"});
  check(waitFor("init:one"), "the first instance starts, with its command line");
  check(finish(launch(argv[0], {"My Song.wav", "two"})) == 0, "a second one exits at once with 0");
  check(waitFor("another:2:My Song.wav"), "and the first hears its command line, a path with a space whole");
  finish(launch(argv[0], {"quit"}));
  check(finish(first) == 7 && waitFor("shutdown"), "quit() ends the first through shutdown(), with its return value");

  std::remove(g_log.c_str());
  const pid_t third = launch(argv[0], {"again"});
  check(waitFor("init:again"), "a new one starts once it has gone");
  kill(third, SIGTERM);
  check(finish(third) == 0 && waitFor("shutdown"), "SIGTERM ends it through shutdown() too");

  // The second launch is waiting when the dialog's loop starts, which serves
  // it. The loop outside must not look for it again.
  std::remove(g_log.c_str());
  const pid_t dialog = launch(argv[0], {"dialog"});
  waitFor("init:dialog");
  const pid_t impatient = launch(argv[0], {"song.wav"});
  check(waitFor("dialog closed") && waitFor("another:1:song.wav"),
        "a second launch is heard while the first shows a dialog");
  kill(dialog, SIGTERM);
  check(finish(dialog) == 0, "and the first is still alive after the dialog");
  finish(impatient);

  // A file opened while the first one is saving on its way out.
  std::remove(g_log.c_str());
  const pid_t saving = launch(argv[0], {"saves"});
  waitFor("init:saves");
  kill(saving, SIGTERM);
  waitFor("saving");
  const pid_t late = launch(argv[0], {"late.wav"});
  check(waitFor("shutdown\ninit:late.wav") && finish(saving) == 0,
        "one started during shutdown() waits for that to end, and runs itself");
  kill(late, SIGTERM);
  check(finish(late) == 0, "as the first of its own");

  std::remove(g_log.c_str());
  const pid_t lost = launch(argv[0], {"nowhere"}, "/nonexistent/folder");
  check(waitFor("init:nowhere"), "it starts where TMPDIR is a folder that is not there");
  kill(lost, SIGTERM);
  check(finish(lost) == 0, "and ends as any other");

  std::remove(g_log.c_str());
  rmdir(folder);
  std::printf("%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
