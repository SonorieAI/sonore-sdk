// SPDX-License-Identifier: Apache-2.0
// FileDialog on Linux: what a real GTK dialog's filters let through, asked of
// the dialog while it is open, and what zenity and kdialog are told -- played
// by scripts on the PATH -- where GTK cannot be started.
#include <sonore/file_dialog.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace sonore;

namespace {

int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

std::string g_folder;

/** A program of this name that writes its arguments down, one a line, and
 *  prints and answers as told. */
void fake(const char* name, int status, const std::string& prints = std::string()) {
  const std::string path = g_folder + "/" + name;
  std::ofstream(path) << "#!/bin/sh\nfor a in \"$0\" \"$@\"; do printf '%s\\n' \"$a\"; done > "
                      << g_folder << "/args\nprintf '%s' '" << prints << "'\nexit " << status << "\n";
  chmod(path.c_str(), 0755);
}

std::string arguments() {
  std::stringstream all;
  all << "\n" << std::ifstream(g_folder + "/args").rdbuf();
  return all.str();
}
bool has(const std::string& line) { return arguments().find("\n" + line + "\n") != std::string::npos; }

/** With no display for GTK to open, it is the program that asks. */
void testPrograms() {
  char folder[] = "/tmp/sonore-file-dialog-XXXXXX";
  if (!mkdtemp(folder)) {
    check(false, "a folder for the test");
    return;
  }
  g_folder = folder;
  setenv("PATH", folder, 1); // the scripts use the shell's own commands only
  const std::vector<FileFilter> filters = {{"Audio | all", "*.wav;aif"}, {"All files", "*.*"}};

  std::printf("\n-- neither program --\n");
  check(FileDialog::openFile("t", filters).empty(), "nothing to ask with is no file");

  std::printf("\n-- kdialog --\n");
  setenv("HOME", "/home/someone", 1);
  fake("kdialog", 0, "/songs/a kick.wav\n");
  check(FileDialog::openFile("Load", filters, "/songs") == "/songs/a kick.wav",
        "the path it prints is the answer, without the line's end");
  check(has("--getopenfilename\n/songs/\nAudio | all (*.wav *.aif)\nAll files (*)"),
        "it is told the folder, then the filters, one a line");
  FileDialog::saveFile("Save", filters, "kit.wav");
  check(has("--getsavefilename\n/home/someone/kit.wav\nAudio | all (*.wav *.aif)\nAll files (*)"),
        "a suggested name with no folder is in the user's own");
  FileDialog::chooseFolder("Folder", "/songs/");
  check(has("--getexistingdirectory\n/songs/"), "a folder is asked for as one");

  std::printf("\n-- zenity --\n");
  fake("zenity", 0, "/songs/kit\n");
  check(FileDialog::saveFile("Save \xFF", filters, "kit", "/songs") == "/songs/kit.wav",
        "a name typed without its extension is given it");
  check(has("--save") && has("--confirm-overwrite") && has("--filename=/songs/kit"),
        "saving asks before replacing, and starts from the name suggested");
  check(has("--title=Save \xEF\xBF\xBD"), "a title that is not UTF-8 is mended: zenity refuses it");
  check(has("--file-filter=Audio / all | *.[wW][aA][vV] *.[aA][iI][fF]") && has("--file-filter=All files | *"),
        "filters ignore case, and all files are all of them");
  FileDialog::chooseFolder("Folder", "/songs");
  check(has("--directory") && has("--filename=/songs/"), "a folder is asked for as one");
  fake("zenity", 1);
  check(FileDialog::openFile("t").empty(), "cancelled is no file");
  fake("zenity", 255, "/not/an/answer\n");
  check(FileDialog::openFile("t").empty(), "a zenity that failed answered nothing");

  for (const char* name : {"zenity", "kdialog", "args"}) std::remove((g_folder + "/" + name).c_str());
  rmdir(folder);
}

// ── The real thing ─────────────────────────────────────────────────────────

struct FilterInfo { // GtkFileFilterInfo
  int contains;
  const char *filename, *uri, *displayName, *mimeType;
};
struct List { // GList and GSList begin alike
  void* data;
  List* next;
};

void* g_gtk = nullptr;
template <typename Fn>
Fn sym(const char* name) { return (Fn) dlsym(g_gtk, name); }

std::string g_seen; // per filter: its name, then what it lets through
int g_looks = 0;

/** From GTK's own loop, inside the dialog's: look at it, then cancel it. */
int look(void*) {
  if (++g_looks > 100) std::_Exit(3); // no dialog in ten seconds
  const auto isA = sym<int (*)(void*, unsigned long)>("g_type_check_instance_is_a");
  const unsigned long chooser = sym<unsigned long (*)()>("gtk_file_chooser_get_type")();
  for (List* w = sym<List* (*)()>("gtk_window_list_toplevels")(); w; w = w->next) {
    if (!isA(w->data, chooser)) continue;
    for (List* f = sym<List* (*)(void*)>("gtk_file_chooser_list_filters")(w->data); f; f = f->next) {
      g_seen += std::string("[") + sym<const char* (*)(void*)>("gtk_file_filter_get_name")(f->data) + "]";
      for (const char* name : {"kick.wav", "KICK.WAV", "Kick.Aif", "README", "notes.txt"}) {
        FilterInfo info{1 | 4, name, nullptr, name, "x/y"};
        if (sym<int (*)(void*, FilterInfo*)>("gtk_file_filter_filter")(f->data, &info))
          g_seen += std::string(" ") + name;
      }
    }
    sym<void (*)(void*, int)>("gtk_dialog_response")(w->data, -6);
    return 0;
  }
  return 1;
}

void testGtk() {
  std::printf("\n-- GTK --\n");
  g_gtk = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
  if (!g_gtk || !std::getenv("DISPLAY")) {
    std::printf("  skipped: no GTK 3, or no display\n");
    return;
  }
  sym<unsigned (*)(unsigned, int (*)(void*), void*)>("g_timeout_add")(100, look, nullptr);
  const std::string path =
      FileDialog::openFile("Load", {{"Audio", "*.wav;aif"}, {"All files", "*.*"}, {"", "*.txt"}});
  if (g_looks == 0) {
    std::printf("  skipped: GTK would not start\n");
    return;
  }
  check(path.empty(), "a cancelled dialog is no file");
  check(g_seen.find("[Audio] kick.wav KICK.WAV Kick.Aif[") == 0, "a file is shown whatever the case of its name");
  check(g_seen.find("[All files] kick.wav KICK.WAV Kick.Aif README notes.txt[") != std::string::npos,
        "all files are all of them, one with no extension too");
  check(g_seen.find("[*.txt] notes.txt") != std::string::npos, "a filter with no name shows what it matches");
}

void testPattern() {
  std::printf("\n-- anyCasePattern --\n");
  using sonore::detail::anyCasePattern;
  check(anyCasePattern("*.w64") == "*.[wW]64" && anyCasePattern("*.WaV") == "*.[wW][aA][vV]", "letters in either case");
  check(anyCasePattern("*.*") == "*" && anyCasePattern("*") == "*", "*.* is every file");
  check(anyCasePattern("a[bc].x") == "[aA][bc].[xX]", "a set is left as it is written");
}

} // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("== file dialogs ==\n");
  testPattern();
  // First without a display, which GTK cannot start on, then with it.
  const auto take = [](const char* name) {
    const char* value = std::getenv(name);
    const std::string kept = value ? value : "";
    unsetenv(name);
    return kept;
  };
  const std::string kept = take("DISPLAY"), path = take("PATH"), home = take("HOME");
  // Unset is not enough: GTK then tries "wayland-0" in the runtime folder, and
  // finds the desktop of whoever is running this.
  setenv("GDK_BACKEND", "x11", 1);
  testPrograms();
  setenv("PATH", path.c_str(), 1);
  setenv("HOME", home.c_str(), 1);
  if (!kept.empty()) setenv("DISPLAY", kept.c_str(), 1);
  testGtk();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
