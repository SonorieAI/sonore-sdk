// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a file there is no memory for is refused, not thrown.
//
// A 32-bit host with a session open has no gigabyte left in one piece, and a
// long recording dropped on a sampler asks for one. The std::bad_alloc came
// out of readAudioFile() into a plugin that had no reason to expect it, and
// ended the host.
//
// So: every reader opens a real file over and over, and each time a different
// one of its allocations fails. It must answer -- false, or an error -- with
// nothing left in the result, and with the file closed.
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

#include <sonore/audiofile.h>
#include <sonore/gfx/image_format.h>
#include <sonore/impulse.h>
#include <sonore/midi_file.h>
#include <sonore/user_presets.h>
#include <sonore/zip.h>

#include "temp_path.h"

namespace {

// The allocation to refuse, counting down; negative refuses none. Small ones
// always succeed: MSVC's debug containers allocate a few bytes inside
// constructors that are noexcept, where nothing could catch a failure, and
// it is never sixteen bytes that a host has run out of.
long g_failAt = -1;
constexpr std::size_t kSmall = 256;

void* allocate(std::size_t size) {
  if (size > kSmall && g_failAt >= 0 && g_failAt-- == 0) throw std::bad_alloc();
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}

} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
// The one std::stable_sort asks with, which takes null for an answer.
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  try {
    return allocate(size);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
}
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

int g_checks = 0, g_failures = 0;

void check(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

/** `read(path, &empty)` says whether it read the file, and sets `empty` when
 *  what it handed back holds nothing. */
template <typename Read>
void starve(const std::string& name, Read&& read) {
  namespace fs = std::filesystem;
  const fs::path from = fs::path(SONORE_TEST_DATA_DIR) / name; // `name` itself, when it is a whole path
  const fs::path copy = fs::path(sonoretest::tempDir()) / ("copy-" + fs::path(name).filename().string());
  std::error_code ec;
  fs::copy_file(from, copy, fs::copy_options::overwrite_existing, ec);
  const std::string path = copy.string();

  bool empty = false;
  g_failAt = -1;
  const bool whole = read(path.c_str(), &empty);
  check(!ec && whole && !empty, name + " reads when there is memory");

  long refused = 0, threw = 0, leftovers = 0;
  bool finished = false;
  for (long at = 0; at < 20000 && !finished; ++at) {
    empty = false;
    bool ok = false;
    g_failAt = at;
    try {
      ok = read(path.c_str(), &empty);
    } catch (const std::exception&) {
      ++threw;
    }
    finished = g_failAt >= 0; // nothing was refused: every allocation has had its turn
    g_failAt = -1;
    if (finished) {
      if (!ok) ++leftovers;
    } else if (!ok) {
      ++refused;
      if (!empty) ++leftovers;
    }
  }
  check(finished && refused > 0, name + " is refused when an allocation fails (" + std::to_string(refused) + " places)");
  check(threw == 0, name + ": no exception comes out (" + std::to_string(threw) + " did)");
  check(leftovers == 0, name + ": a refused file leaves nothing behind");
  // Windows will not delete a file somebody still has open.
  check(fs::remove(copy, ec) && !ec, name + " is closed again");
}

bool audio(const char* path, bool* empty) {
  sonore::WavData w;
  const bool ok = sonore::readAudioFile(path, &w);
  *empty = w.samples.empty();
  return ok;
}

bool midi(const char* path, bool* empty) {
  sonore::MidiFileData m;
  const bool ok = sonore::readMidiFile(path, &m);
  *empty = m.tracks.empty();
  return ok;
}

bool impulse(const char* path, bool* empty) {
  sonore::ImpulseResponse ir;
  const bool ok = ir.loadFromFile(path, 96000.0);
  *empty = ir.length() == 0;
  return ok;
}

bool zipped(const char* path, bool* empty) {
  static std::vector<uint8_t> bytes; // read once: opening the archive is not the subject
  if (bytes.empty()) sonore::pathio::readWhole(path, &bytes, 1, 1L << 20);
  static sonore::ZipFile zip;
  if (zip.numEntries() == 0 && !zip.openFromMemory(bytes.data(), bytes.size())) return false;
  bool ok = true;
  *empty = true;
  for (int i = 0; i < zip.numEntries() && ok; ++i) {
    std::vector<uint8_t> out;
    ok = zip.extract(i, &out);
    *empty = out.empty();
  }
  return ok;
}

bool preset(const char* path, bool* empty) {
  sonore::PresetFileContents contents;
  const bool ok = sonore::readPresetFile(path, &contents);
  *empty = contents.state.empty();
  return ok;
}

bool image(const char* path, bool* empty) {
  const sonore::gfx::DecodedImage i = sonore::gfx::ImageFileFormat::loadFile(path);
  *empty = i.bitmap.width() == 0;
  return i.error.empty();
}

} // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("files there is no memory for\n");
  for (const char* name : {"ref16.wav", "ref24.wav", "ref16be.aiff", "ref16.caf", "ref16.w64", "ref16_c8.flac", "ref32.flac", "ref.mp3", "ref.ogg"})
    starve(name, audio);
  sonore::MidiFileData song;
  song.tracks.resize(3);
  for (auto& track : song.tracks)
    for (uint32_t i = 0; i < 200; ++i)
      track.events.push_back({i * 60, sonore::MidiMessage::noteOn(0, 1 + (int) (i % 100), 80)});
  const std::string written = (std::filesystem::path(sonoretest::tempDir()) / "written.mid").string();
  check(sonore::writeMidiFile(written.c_str(), song), "a MIDI file to read is written");
  starve(written, midi);
  for (const char* name : {"images/baseline_420.png", "images/baseline_420.jpg", "images/grey_progressive.jpg", "images/interlaced.gif"})
    starve(name, image);
  starve("refmono.wav", impulse);
  starve("pack.zip", zipped);
  sonore::PresetMetadata about;
  about.name = "Big";
  std::vector<uint8_t> state(40000, 7);
  std::memcpy(state.data(), "SNRS", 4);
  const std::string saved = (std::filesystem::path(sonoretest::tempDir()) / "big.preset").string();
  check(sonore::writePresetFile(saved, about, state), "a preset to read is written");
  starve(saved, preset);

  std::printf("a file whose rate is damaged\n");
  {
    const std::vector<float> half(24000, 0.25f);
    const std::string wav = (std::filesystem::path(sonoretest::tempDir()) / "rate.wav").string();
    sonore::ImpulseResponse ir;
    check(sonore::writeWav(wav.c_str(), half.data(), half.size(), 1, 8000) && ir.loadFromFile(wav.c_str(), 48000.0) &&
              ir.length() == 144000,
          "a response at 8 kHz is converted to 48");
    check(sonore::writeWav(wav.c_str(), half.data(), half.size(), 1, 1) && !ir.loadFromFile(wav.c_str(), 48000.0),
          "one that says it is at 1 Hz is refused");
    check(ir.length() == 144000 && ir.sampleRate() == 48000.0, "and the one that was loaded still is");
  }
  std::printf("%d checks, %d failed\n", g_checks, g_failures);
  std::printf(g_failures ? "LOW MEMORY TEST FAILED\n" : "LOW MEMORY TEST PASSED\n");
  return g_failures ? 1 : 0;
}
