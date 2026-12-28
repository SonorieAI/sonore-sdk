// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: an LV2 session whose sample goes with it.
//
// A host that keeps files with a session gives save() and restore() a mapping
// (state:mapPath). This one does what lilv does: a file is copied beside the
// session and named without its folder, and the session is opened elsewhere.
#include "../examples/sampler/plugin.cpp"

#include <sonore/lv2_wrapper.h>
#include <sonore/wav.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static std::vector<std::string> g_uris;
static LV2_URID mapUri(LV2_URID_Map_Handle, const char* uri) {
  for (size_t i = 0; i < g_uris.size(); ++i)
    if (g_uris[i] == uri) return (LV2_URID) i + 1;
  g_uris.emplace_back(uri);
  return (LV2_URID) g_uris.size();
}

struct Value {
  std::vector<uint8_t> bytes;
  uint32_t type = 0, flags = 0;
};
using Session = std::map<std::string, Value>; // by URI, as a file keeps it

static LV2_State_Status storeValue(LV2_State_Handle h, uint32_t key, const void* v, size_t n, uint32_t type,
                                   uint32_t flags) {
  Value& value = (*static_cast<Session*>(h))[g_uris[key - 1]];
  value.bytes.assign((const uint8_t*) v, (const uint8_t*) v + n);
  value.type = type;
  value.flags = flags;
  return LV2_STATE_SUCCESS;
}
static const void* retrieveValue(LV2_State_Handle h, uint32_t key, size_t* n, uint32_t* type, uint32_t* flags) {
  auto* session = static_cast<Session*>(h);
  const auto found = session->find(g_uris[key - 1]);
  if (found == session->end()) return nullptr;
  *n = found->second.bytes.size();
  *type = found->second.type;
  *flags = found->second.flags;
  return found->second.bytes.data();
}

static fs::path g_folder; // where this session is
static int g_out = 0;     // paths given and not yet given back
static char* give(const std::string& s) {
  ++g_out;
  char* p = (char*) std::malloc(s.size() + 1);
  std::memcpy(p, s.c_str(), s.size() + 1);
  return p;
}
static char* toAbstract(LV2_State_Map_Path_Handle, const char* path) {
  const fs::path file = fs::u8path(path);
  std::error_code error;
  fs::copy_file(file, g_folder / file.filename(), fs::copy_options::overwrite_existing, error);
  return give(file.filename().u8string());
}
static char* toAbsolute(LV2_State_Map_Path_Handle, const char* path) {
  return give((g_folder / fs::u8path(path)).u8string());
}
static void giveBack(LV2_State_Free_Path_Handle, char* path) {
  --g_out;
  std::free(path);
}

int main() {
  const fs::path root = fs::temp_directory_path() / ("sonore-lv2-files-" + std::to_string(std::rand()) + "-" +
      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root / "mine");
  fs::create_directories(root / "saved");
  const fs::path sample = root / "mine" / fs::u8path("ca\xC3\xB1" "a.wav");
  std::vector<float> tone(2000);
  for (size_t i = 0; i < tone.size(); ++i) tone[i] = 0.5f * (float) ((i / 50) % 2);
  check(writeWav(sample.u8string().c_str(), tone.data(), tone.size(), 1, 48000), "a sample to load");

  LV2_URID_Map map{nullptr, mapUri};
  const LV2_Feature mapFeature{LV2_URID__map, &map};
  const LV2_Feature* features[] = {&mapFeature, nullptr};
  LV2_State_Map_Path mapPath{nullptr, toAbstract, toAbsolute};
  LV2_State_Free_Path freePath{nullptr, giveBack};
  const LV2_Feature mapPathFeature{LV2_STATE__mapPath, &mapPath}, freePathFeature{LV2_STATE__freePath, &freePath};
  const LV2_Feature* carrying[] = {&mapPathFeature, &freePathFeature, nullptr};

  const LV2_Descriptor* d = lv2_descriptor(0);
  const auto* state = static_cast<const LV2_State_Interface*>(d->extension_data(LV2_STATE__interface));
  const auto open = [&] { return d->instantiate(d, 48000.0, "", features); };
  const auto pathIn = [](LV2_Handle h) { return static_cast<lv2::Plugin*>(h)->shared.dsp.latest->path; };

  LV2_Handle first = open();
  static_cast<lv2::Plugin*>(first)->shared.dsp.loadFile("sample", sample.u8string().c_str());
  check(pathIn(first) == sample.u8string(), "...and the plugin has it");

  Session carried, bare;
  g_folder = root / "saved";
  check(state->save(first, storeValue, &carried, 0, carrying) == LV2_STATE_SUCCESS && carried.size() == 2,
        "a host that maps paths is given the file beside the state");
  const Value file = carried["urn:sonorie:state:file:0"];
  check(std::string((const char*) file.bytes.data()) == "ca\xC3\xB1" "a.wav" &&
            file.type == mapUri(nullptr, LV2_ATOM__Path) && (file.flags & LV2_STATE_IS_PORTABLE),
        "...by the name the host has for it, as a path");
  check(state->save(first, storeValue, &bare, 0, nullptr) == LV2_STATE_SUCCESS && bare.size() == 1,
        "a host that maps none is given the state alone");

  // Another machine: the user's folder is not there, and the session moved.
  fs::rename(root / "saved", root / "moved");
  fs::rename(root / "mine", root / "gone");
  g_folder = root / "moved";
  LV2_Handle second = open();
  check(state->restore(second, retrieveValue, &carried, 0, carrying) == LV2_STATE_SUCCESS &&
            pathIn(second) == (g_folder / sample.filename()).u8string(),
        "opened elsewhere, the sample is found with the session");
  Session again;
  state->save(second, storeValue, &again, 0, carrying);
  check(again.count("urn:sonorie:state:file:0") == 1, "...and goes with it when it is saved there");

  // The first machine again, and a host that maps nothing.
  fs::rename(root / "gone", root / "mine");
  LV2_Handle third = open();
  check(state->restore(third, retrieveValue, &bare, 0, nullptr) == LV2_STATE_SUCCESS &&
            pathIn(third) == sample.u8string(),
        "a session without a mapping opens the path it always did");
  check(state->restore(third, retrieveValue, &bare, 0, carrying) == LV2_STATE_SUCCESS &&
            pathIn(third) == sample.u8string(),
        "...and so does one from before, in a host that has a mapping");

  // A sample that is not there is not the host's to copy, and keeps its name.
  fs::rename(root / "mine", root / "gone");
  Session missing;
  LV2_Handle fourth = open();
  state->restore(fourth, retrieveValue, &bare, 0, carrying);
  check(state->save(fourth, storeValue, &missing, 0, carrying) == LV2_STATE_SUCCESS && missing.size() == 1 &&
            static_cast<lv2::Plugin*>(fourth)->shared.dsp.missingPath == sample.u8string(),
        "a sample that is missing is kept by name only");

  // What is no path is not read as one.
  Session odd = carried;
  odd["urn:sonorie:state:file:0"].type = 12345;
  state->restore(fourth, retrieveValue, &odd, 0, carrying);
  check(static_cast<lv2::Plugin*>(fourth)->shared.dsp.missingPath == sample.u8string(),
        "a property of another type is not taken for the file");
  check(g_out == 0, "every path the host made was given back to it");

  for (LV2_Handle h : {first, second, third, fourth}) d->cleanup(h);
  std::error_code error;
  if (root.has_filename()) fs::remove_all(root, error);
  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
