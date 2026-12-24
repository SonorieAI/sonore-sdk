// SPDX-License-Identifier: Apache-2.0
// Application on Linux, as real processes: one instance, the second
// one's command line, the signals that end it, and what happens where the lock
// file has nowhere to go. app_windows_test.cpp does the same on Windows.
//
//   application_linux_test                       runs the tests
//   application_linux_test --child <log> <name> [arguments]
#include <sonore/application.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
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

std::string g_log, g_name;
void note(const std::string& line) {
  std::ofstream(g_log, std::ios::app) << line << "\n";
}

class ChildApp : public sonore::Application {
public:
  const std::string getApplicationName() override { return g_name; }
  const std::string getApplicationVersion() override { return "1"; }
  bool moreThanOneInstanceAllowed() override { return false; }
  void initialise(const std::string& line) override { note("init:" + line); }
  void anotherInstanceStarted(const std::string& line) override {
    const auto args = sonore::detail::app::splitArguments(line);
    note("another:" + std::to_string(args.size()) + ":" + (args.empty() ? "" : args[0]));
    if (!args.empty() && args[0] == "quit") {
      setApplicationReturnValue(7);
      quit();
    }
  }
  void shutdown() override { note("shutdown"); }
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
  for (int i = 0; i < 400; ++i) {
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
