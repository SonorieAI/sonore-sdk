// SPDX-License-Identifier: Apache-2.0
// What NativeMessageBox hands the desktop, on macOS and Linux, with nothing
// shown: the NSAlert as it is made, and the arguments and answers of zenity
// and kdialog, played by scripts that this test puts on the PATH.
#include <sonore/gfx/message_box.h>
#include <sonore/path_io.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace sonore;
using namespace sonore::gfx;

namespace {

int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

const std::string kBad = "\xEF\xBF\xBD"; // U+FFFD

void testWellFormed() {
  std::printf("\n-- pathio::wellFormedUtf8 --\n");
  const auto fix = [](const std::string& s) { return pathio::wellFormedUtf8(s); };
  const std::string good = "plain, caf\xC3\xA9, \xE9\x9F\xB3\xE6\xA5\xBD, \xF0\x9F\x8E\xB9";
  check(fix(good) == good && fix("").empty(), "well-formed text is unchanged");
  check(fix("caf\xE9") == "caf" + kBad, "a Latin-1 letter at the end is replaced");
  check(fix("caf\xE9 bar") == "caf" + kBad + " bar", "and one in the middle, with nothing after it lost");
  check(fix("\xE9\x9F") == kBad && fix("\xF0\x9F\x8E") == kBad, "a sequence cut short is one replacement");
  check(fix("a\x80\xBF" "b") == "a" + kBad + kBad + "b", "stray continuation bytes");
  check(fix("\xC0\xAE") == kBad && fix("\xE0\x80\xAF") == kBad, "overlong forms");
  check(fix("\xED\xA0\x80") == kBad && fix("\xF4\x90\x80\x80") == kBad, "surrogates, and past U+10FFFF");
  check(fix("\xFF" + good) == kBad + good, "what follows a replacement is kept");
}

#if defined(__APPLE__)

void testAlert() {
  std::printf("\n-- NSAlert --\n");
  using sonore::gfx::detail::msgbox::makeAlert;
  using sonore::gfx::detail::msgbox::objc;
  objc<id>((id) objc_getClass("NSApplication"), "sharedApplication");
  id pool = objc<id>(objc<id>((id) objc_getClass("NSAutoreleasePool"), "alloc"), "init");
  const auto utf8 = [](id string) {
    const char* s = string ? objc<const char*>(string, "UTF8String") : nullptr;
    return std::string(s ? s : "");
  };
  const auto key = [&](id alert, unsigned long index) {
    return utf8(objc<id>(objc<id>(objc<id>(alert, "buttons"), "objectAtIndex:", index), "keyEquivalent"));
  };
  id bad = makeAlert(MessageBoxOptions::makeOptionsOk(MessageBoxIconType::WarningIcon, "caf\xE9", "in \xFF"));
  check(bad && utf8(objc<id>(bad, "messageText")) == "caf" + kBad &&
            utf8(objc<id>(bad, "informativeText")) == "in " + kBad,
        "a title and a message that are not UTF-8 are shown, not an exception");
  id yesNo = makeAlert(MessageBoxOptions::makeOptionsYesNo(MessageBoxIconType::QuestionIcon, "t", "m"));
  check(yesNo && key(yesNo, 0) == "\r" && key(yesNo, 1) == "\x1b", "Yes/No: Return is Yes and Escape is No");
  id three = makeAlert(MessageBoxOptions::makeOptionsYesNoCancel(MessageBoxIconType::QuestionIcon, "t", "m"));
  check(three && key(three, 0) == "\r" && key(three, 1).empty() && key(three, 2) == "\x1b",
        "Yes/No/Cancel: Return is Yes and Escape is Cancel");
  objc<void>(pool, "drain");
}

#else

std::string g_folder;

/** A program of this name that writes its arguments down, one a line, and
 *  prints and answers as told. */
void fake(const char* name, int status, const std::string& prints = std::string()) {
  const std::string path = g_folder + "/" + name;
  std::ofstream(path) << "#!/bin/sh\nfor a in \"$@\"; do printf '%s\\n' \"$a\"; done > " << g_folder
                      << "/args\nprintf '%s' '" << prints << "'\nexit " << status << "\n";
  chmod(path.c_str(), 0755);
}

std::string arguments() {
  std::stringstream all;
  all << "\n" << std::ifstream(g_folder + "/args").rdbuf();
  return all.str();
}

bool has(const std::string& line) { return arguments().find("\n" + line + "\n") != std::string::npos; }

void testDesktopPrograms() {
  char folder[] = "/tmp/sonore-box-test-XXXXXX";
  if (!mkdtemp(folder)) {
    check(false, "a folder for the test");
    return;
  }
  g_folder = folder;
  setenv("PATH", folder, 1); // the scripts use the shell's own commands only
  const auto yesNo = MessageBoxOptions::makeOptionsYesNo(MessageBoxIconType::QuestionIcon, "caf\xE9", "C:\\new \xFF");
  const auto three = MessageBoxOptions::makeOptionsYesNoCancel(MessageBoxIconType::QuestionIcon, "t", "m", "Save", "Discard");
  const auto one = MessageBoxOptions::makeOptionsOk(MessageBoxIconType::InfoIcon, "t", "a\\nb", "Got it");

  std::printf("\n-- zenity --\n");
  fake("zenity", 1);
  check(NativeMessageBox::show(yesNo) == 1, "status 1 is the last button");
  check(has("--title=caf" + kBad) && has("--text=C:\\new " + kBad), "it is given UTF-8, whatever the text was");
  fake("zenity", 0);
  check(NativeMessageBox::show(yesNo) == 0, "status 0 is the first");
  fake("zenity", 1, "Discard");
  check(NativeMessageBox::show(three) == 1, "the button it prints is the middle one");
  fake("zenity", 255);
  check(NativeMessageBox::show(yesNo) == -1, "a zenity that failed answered nothing");
  std::remove((g_folder + "/zenity").c_str());

  std::printf("\n-- kdialog --\n");
  fake("kdialog", 2);
  check(NativeMessageBox::show(three) == 2, "status 2 is Cancel");
  fake("kdialog", 1);
  check(NativeMessageBox::show(yesNo) == 1 && has("C:\\\\new " + kBad), "a backslash is written as kdialog reads one");
  fake("kdialog", 0);
  check(NativeMessageBox::show(one) == 0 && has("a\\\\nb") && has("Got it"), "one button keeps its name");
  fake("kdialog", 255);
  check(NativeMessageBox::show(one) == -1, "a kdialog that failed answered nothing");
  std::remove((g_folder + "/kdialog").c_str());
  std::remove((g_folder + "/args").c_str());
  rmdir(folder);
}

#endif

} // namespace

int main() {
  std::printf("Message boxes, as the desktop gets them\n");
  testWellFormed();
#if defined(__APPLE__)
  testAlert();
#else
  testDesktopPrograms();
#endif
  std::printf("%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
