// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: where a host finds the plugins installed on the machine.
//
// host.h could describe a folder it was given, and only LADSPA and Audio Units
// said which folder that is; and it looked no further than the folder itself,
// so a maker's own folder inside VST3 -- how many install -- was passed over.
// Names only are read: every file here is empty, and none of the machine's
// own plugins is opened.
#include <sonore/host.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#if !defined(_WIN32)
#include <unistd.h>
#endif

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}
static void set(const char* name, const std::string& value) {
#if defined(_WIN32)
  _putenv_s(name, value.c_str());
#else
  if (value.empty()) unsetenv(name);
  else setenv(name, value.c_str(), 1);
#endif
}

static std::vector<std::string> g_made;
static std::string root;
static std::string folder(const std::string& name) {
  std::string at = root;
  for (size_t from = 0; from <= name.size();) {
    size_t end = name.find('/', from);
    if (end == std::string::npos) end = name.size();
    at = joinPath(at, name.substr(from, end - from));
    if (!isDirectory(at) && pathio::makeDirectory(at.c_str())) g_made.push_back(at);
    from = end + 1;
  }
  return at;
}
static std::string file(const std::string& in, const std::string& name) {
  const std::string path = joinPath(folder(in), name);
  if (FILE* f = pathio::open(path.c_str(), "wb")) std::fclose(f);
  g_made.push_back(path);
  return path;
}
static size_t count(const std::vector<std::string>& list, const std::string& what) {
  return (size_t) std::count(list.begin(), list.end(), what);
}

int main() {
#if defined(_WIN32)
  const std::string temp = pathio::environment("TEMP");
  const std::string name = "sonore-folders-" + std::to_string(GetCurrentProcessId());
#else
  const std::string temp = "/tmp", name = "sonore-folders-" + std::to_string((long) getpid());
#endif
  root = joinPath(temp, name);
  pathio::makeDirectory(root.c_str());
  g_made.push_back(root);
  for (const char* v : {"HOME", "LOCALAPPDATA", "COMMONPROGRAMFILES", "APPDATA"}) set(v, folder(v));
  for (const char* v : {"CLAP_PATH", "LV2_PATH", "LADSPA_PATH"}) set(v, std::string());

#if defined(_WIN32)
  const std::string clap = "LOCALAPPDATA/Programs/Common/CLAP", vst3 = "COMMONPROGRAMFILES/VST3", lv2 = "APPDATA/LV2";
  const char* const separator = ";";
#elif defined(__APPLE__)
  const std::string clap = "HOME/Library/Audio/Plug-Ins/CLAP", vst3 = "HOME/Library/Audio/Plug-Ins/VST3",
                    lv2 = "HOME/Library/Audio/Plug-Ins/LV2";
  const char* const separator = ":";
#else
  const std::string clap = "HOME/.clap", vst3 = "HOME/.vst3", lv2 = "HOME/.lv2";
  const char* const separator = ":";
#endif

  const std::string plain = file(clap, "Plain.clap");
  const std::string makers = file(vst3 + "/Maker/Bundle/Deep", "Maker.VST3");
  const std::string bundle = folder(vst3 + "/Bundle.vst3");
  const std::string inner = file(vst3 + "/Bundle.vst3/Contents", "Bundle.vst3");
  const std::string rdf = folder(lv2 + "/amp.lv2");
  file(vst3 + "/Maker", "Manual.pdf");
  const std::string hidden = file(vst3 + "/.trash", "Old.vst3");

  std::printf("the folders\n");
  const std::vector<std::string> all = host::standardPluginFolders();
  check(count(all, folder(clap)) == 1 && count(all, folder(vst3)) == 1 && count(all, folder(lv2)) == 1,
        "CLAP's, VST3's and LV2's are named, each once");
  const std::vector<std::string> only = host::standardPluginFolders("VST3");
  check(count(only, folder(vst3)) == 1 && count(only, folder(clap)) == 0, "and one format's alone");
  check(host::standardPluginFolders("VST2").empty(), "none for a format there is no hosting of");

  std::printf("the files\n");
  std::vector<std::string> found = host::installedPluginFiles();
  check(count(found, plain) == 1 && count(found, bundle) == 1 && count(found, rdf) == 1, "what is installed is found");
  check(count(found, makers) == 1, "in a maker's own folder too, however its extension is written");
  check(count(found, inner) == 0, "the binary inside a bundle is the bundle's");
  check(count(found, hidden) == 0, "and a hidden folder is left alone");
  check(count(host::pluginFilesIn(folder(vst3)), makers) == 0, "pluginFilesIn still looks in the one folder");
  check(host::pluginFilesBelow(joinPath(root, "nowhere")).empty(), "a folder that is not there has none");

  std::printf("links\n");
#if !defined(_WIN32)
  const std::string loop = joinPath(folder(vst3 + "/Maker"), "again");
  if (symlink(folder(vst3).c_str(), loop.c_str()) == 0) {
    g_made.push_back(loop);
    found = host::installedPluginFiles("VST3");
    check(count(found, makers) == 1 && found.size() == host::pluginFilesBelow(folder(vst3)).size() +
              [&] { size_t n = 0; for (const auto& f : found) n += f.compare(0, root.size(), root) != 0; return n; }(),
          "a link back up the tree is not walked again");
  }
#endif
  set("CLAP_PATH", folder(vst3) + separator + folder("extra") + separator + folder(clap));
  const std::string extra = file("extra", "Extra.clap");
  found = host::installedPluginFiles("CLAP");
  check(count(found, extra) == 1 && count(found, plain) == 1, "CLAP_PATH adds folders, and a folder in both is read once");
  set("LV2_PATH", folder("extra"));
  const std::vector<std::string> named = host::standardPluginFolders("LV2");
  check(named.size() == 1 && named[0] == folder("extra"), "LV2_PATH is the whole of LV2's list");

  for (size_t i = g_made.size(); i-- > 0;) {
#if defined(_WIN32)
    if (isDirectory(g_made[i])) RemoveDirectoryW(pathio::widen(g_made[i].c_str()).c_str());
    else pathio::remove(g_made[i].c_str());
#else
    std::remove(g_made[i].c_str());
#endif
  }
  check(!isDirectory(root), "the test's folders are gone");
  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
