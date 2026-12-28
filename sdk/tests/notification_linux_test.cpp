// SPDX-License-Identifier: Apache-2.0
// What a local notification hands notify-send on Linux, played by a script
// that this test puts on the PATH: nothing is shown.
#include <sonore/gfx/system_tray.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace sonore::gfx;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static int threads() {
  int n = 0;
  if (DIR* d = opendir("/proc/self/task")) {
    while (const dirent* e = readdir(d))
      if (e->d_name[0] != '.') ++n;
    closedir(d);
  }
  return n;
}

int main(int argc, char**) {
  PushNotifications::Notification n;
  n.identifier = "one";
  n.title = "-Export done";
  n.subtitle = "Caf\xE9";
  n.body = "C:\\new\\take 1.wav\nsecond line";
  if (argc > 1) return PushNotifications::getInstance()->sendLocalNotification(n) ? 0 : 1; // to the real one

  char made[] = "/tmp/sonore_notify_XXXXXX";
  if (!mkdtemp(made)) return 1;
  const std::string dir = made, script = dir + "/notify-send", said = dir + "/said";
  std::ofstream(script) << "#!/bin/sh\nprintf '%s|' \"$@\" > " << said << ".tmp\n/bin/mv " << said << ".tmp " << said
                        << "\nexec /bin/sleep 3\n";
  chmod(script.c_str(), 0755);
  setenv("PATH", dir.c_str(), 1);

  sigset_t all, before;
  sigfillset(&all);
  sigprocmask(SIG_BLOCK, &all, &before);
  const int threadsBefore = threads();
  const auto start = std::chrono::steady_clock::now();
  check(PushNotifications::getInstance()->sendLocalNotification(n), "a notification is sent");
  const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  sigprocmask(SIG_SETMASK, &before, nullptr);
  check(took < 2.0, "without waiting for the program that shows it");
  check(threads() == threadsBefore, "and no thread of ours stays behind for it");
  check(waitpid(-1, nullptr, WNOHANG) == -1, "nor a child");

  std::string got;
  for (int i = 0; i < 300 && got.empty(); ++i) {
    std::ifstream f(said);
    std::stringstream all_;
    all_ << f.rdbuf();
    got = all_.str();
    usleep(10000);
  }
  check(got.find("|--|-Export done - Caf\xEF\xBF\xBD|") != std::string::npos,
        "the title with its subtitle, after the options, as UTF-8");
  check(got.find("|C:\\\\new\\\\take 1.wav\nsecond line|") != std::string::npos,
        "a backslash as notify-send reads one");
  setenv("PATH", "/nowhere", 1);
  check(!PushNotifications::getInstance()->sendLocalNotification(n), "and without the program it says so");
  std::remove(said.c_str());
  std::remove(script.c_str());
  rmdir(dir.c_str());
  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
