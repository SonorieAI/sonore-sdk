// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: on Linux, the desktop's fonts wherever they are.
//
// The interface face came from a list of paths, and a distribution that keeps
// its fonts anywhere else -- Fedora, NixOS, a host in a sandbox -- showed an
// editor with no text in it. This test makes such a desktop: a fontconfig
// file naming one folder no list knows, with copies of this machine's fonts.
#include <sonore/gfx/code_editor.h>
#include <sonore/gfx/font_match.h>
#include <sonore/gfx/system_font.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace sonore;
using namespace sonore::gfx;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
}

static bool copyTo(const std::string& from, const std::string& to) {
  const std::vector<uint8_t> bytes = readFileBytes(from.c_str());
  FILE* f = bytes.empty() ? nullptr : std::fopen(to.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
  return std::fclose(f) == 0 && ok;
}

/** The first font below `folder` this can read that has `codepoint`. */
static std::string fontWith(const std::string& folder, uint32_t codepoint, int depth = 0) {
  for (const FileEntry& e : listDirectory(folder, {}, true, true)) {
    if (e.isDirectory) {
      const std::string found = depth < 6 ? fontWith(e.path, codepoint, depth + 1) : std::string();
      if (!found.empty()) return found;
    } else if (hasExtension(e.name, {".ttf", ".otf"})) {
      const auto face = loadTypefaceFile(e.path.c_str());
      if (face && detail::hasInkFor(*face, codepoint)) return e.path;
    }
  }
  return std::string();
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const std::string latin = fontWith("/usr/share/fonts", 'a'), thai = fontWith("/usr/share/fonts", 0x0E01);
  if (latin.empty()) {
    std::printf("SKIPPED, not passed: this machine has no font to make a desktop from\n");
    return 0;
  }
  char folder[] = "/tmp/sonore-fonts-XXXXXX";
  if (!mkdtemp(folder)) return 1;
  const std::string root = folder, config = root + "/fonts.conf", odd = root + "/odd";
  mkdir(odd.c_str(), 0700);
  check(copyTo(latin, odd + "/a.ttf"), "a desktop with a copy of " + latin);
  if (!thai.empty()) copyTo(thai, odd + "/b.otf");
  // What a font folder also holds, and nothing here reads.
  if (FILE* f = std::fopen((odd + "/c.ttf").c_str(), "wb")) {
    std::fputs("not a font", f);
    std::fclose(f);
  }
  if (FILE* f = std::fopen(config.c_str(), "wb")) {
    std::fprintf(f, "<?xml version=\"1.0\"?><!DOCTYPE fontconfig SYSTEM \"fonts.dtd\"><fontconfig>"
                    "<dir>%s</dir><cachedir>%s/cache</cachedir></fontconfig>", odd.c_str(), root.c_str());
    std::fclose(f);
  }
  setenv("FONTCONFIG_FILE", config.c_str(), 1);

  if (!detail::Fontconfig::get().ok) {
    std::printf("SKIPPED, not passed: this machine has no fontconfig\n");
  } else {
    const auto face = detail::desktopTypeface("sans-serif");
    check(face && face->glyphForChar('a') != 0, "its interface face is found");
    check(detail::desktopTypeface("monospace") != nullptr, "and one for code, though it has none of fixed width");
    std::vector<std::string> given;
    detail::eachDesktopFont("sans-serif", 'a', [&](const std::string& path) {
      given.push_back(path);
      return false; // none will do
    });
    bool once = !given.empty() && given.size() <= 3;
    for (size_t i = 0; i < given.size(); ++i)
      for (size_t j = 0; j < i; ++j) once = once && given[i] != given[j];
    check(once, "when the best cannot be read, each of the others is offered once");
    int offered = 0;
    detail::eachDesktopFont("sans-serif", 0x10FFFD, [&](const std::string&) {
      ++offered;
      return false;
    });
    check(offered == 0, "a character no font has reads none");
    if (!thai.empty()) {
      std::string file;
      detail::eachDesktopFont("sans-serif", 0x0E01, [&](const std::string& path) {
        file = path;
        return true;
      });
      const auto has = file.empty() ? nullptr : loadTypefaceFile(file.c_str());
      check(has && has->glyphForChar(0x0E01) != 0, "a Thai letter comes from the face that has it");
      check(fallbackTypeface(0x0E01) != nullptr, "and so does one in a label");
    }
    const std::vector<std::string> folders = detail::desktopFontFolders();
    bool listed = false;
    for (const std::string& f : folders) listed = listed || f == odd;
    check(listed, "its folder is known");
  }
  std::remove((odd + "/a.ttf").c_str());
  std::remove((odd + "/b.otf").c_str());
  std::remove((odd + "/c.ttf").c_str());
  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
