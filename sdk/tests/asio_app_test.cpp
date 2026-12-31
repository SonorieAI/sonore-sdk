// SPDX-License-Identifier: Apache-2.0
// The standalone on an ASIO interface, end to end, with a stand-in driver.
//
// Opening an installed driver runs its code in this process and needs its
// hardware, so no test did, and what a real interface does was only read
// about: a guitar interface has ONE input, a driver may tell its host the rate
// it already runs at, and people switch interfaces off.
#define SONORE_STANDALONE_NO_MAIN 1
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {} // what comes in goes out
};

#define SONORE_NUM_PARAMS 1
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {{"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.asio-app";
  d.name = "Asio App";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/standalone.h>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

namespace sonore {
namespace asio {

struct FakeAsio : IAsio {
  long inputs = 2, outputs = 2;
  double rate = 48000.0;
  double saysAtStart = 0.0; ///< sampleRateDidChange, from inside start().
  bool starts = true;
  int made = 0, disposed = 0, opened = 0, released = 0;
  float memory[4][2][64] = {};
  AsioBufferInfo* infos = nullptr;
  long count = 0;
  AsioCallbacks* callbacks = nullptr;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override {
    ++released;
    callbacks = nullptr;
    return 0;
  }
  AsioBool init(void*) override { return 1; }
  void getDriverName(char* name) override { std::strcpy(name, "fake"); }
  long getDriverVersion() override { return 1; }
  void getErrorMessage(char* text) override { text[0] = 0; }
  AsioError start() override {
    if (!starts) return -1000;
    if (saysAtStart > 0.0) callbacks->sampleRateDidChange(saysAtStart);
    return kAsioOk;
  }
  AsioError stop() override { return kAsioOk; }
  AsioError getChannels(long* in, long* out) override {
    *in = inputs;
    *out = outputs;
    return kAsioOk;
  }
  AsioError getLatencies(long* in, long* out) override {
    *in = *out = 64;
    return kAsioOk;
  }
  AsioError getBufferSize(long* lo, long* hi, long* preferred, long* granularity) override {
    *lo = *hi = *preferred = 64;
    *granularity = 0;
    return kAsioOk;
  }
  AsioError canSampleRate(AsioSampleRate) override { return kAsioOk; }
  AsioError getSampleRate(AsioSampleRate* r) override {
    *r = rate;
    return kAsioOk;
  }
  AsioError setSampleRate(AsioSampleRate) override { return kAsioOk; }
  AsioError getClockSources(AsioClockSource*, long* n) override {
    *n = 0;
    return kAsioOk;
  }
  AsioError setClockSource(long) override { return kAsioOk; }
  AsioError getSamplePosition(AsioSamples*, AsioTimeStamp*) override { return kAsioOk; }
  AsioError getChannelInfo(AsioChannelInfo* info) override {
    // As a driver does: it has no channel past its last.
    if (info->channel >= (info->isInput ? inputs : outputs)) return -1000;
    info->type = kAsioFloat32Lsb;
    return kAsioOk;
  }
  AsioError createBuffers(AsioBufferInfo* wanted, long n, long, AsioCallbacks* table) override {
    if (n > 4) return -1000;
    for (long i = 0; i < n; ++i) {
      if (wanted[i].channelNum >= (wanted[i].isInput ? inputs : outputs)) return -1000;
      wanted[i].buffers[0] = memory[i][0];
      wanted[i].buffers[1] = memory[i][1];
    }
    infos = wanted;
    count = n;
    callbacks = table;
    ++made;
    return kAsioOk;
  }
  AsioError disposeBuffers() override {
    ++disposed;
    return kAsioOk;
  }
  AsioError controlPanel() override { return kAsioOk; }
  AsioError future(long, void*) override { return kAsioOk; }
  AsioError outputReady() override { return kAsioOk; }

  /** One block: input channel n holds 0.1 * (n + 1), and each output what came
   *  of it at the block's end. */
  bool plays(float left, float right) {
    if (!callbacks) return false;
    float got[2] = {-9.0f, -9.0f};
    for (int block = 0; block < 20; ++block) { // past any fade at the start
      for (long i = 0; i < count; ++i)
        for (int f = 0; f < 64; ++f)
          static_cast<float*>(infos[i].buffers[block & 1])[f] =
              infos[i].isInput ? 0.1f * (float) (infos[i].channelNum + 1) : -9.0f;
      callbacks->bufferSwitch(block & 1, 1);
      for (long i = 0; i < count; ++i)
        if (!infos[i].isInput) got[infos[i].channelNum] = static_cast<float*>(infos[i].buffers[block & 1])[63];
    }
    std::printf("       in %ld channel(s), out %.3f %.3f\n", count - 2, got[0], got[1]);
    return std::fabs(got[0] - left) < 1e-4f && std::fabs(got[1] - right) < 1e-4f;
  }
};

static FakeAsio* g_plugged = nullptr;

struct AsioOutputTest {
  static IAsio* find(const std::string& name) {
    if (!g_plugged || name != "Interface") return nullptr;
    ++g_plugged->opened;
    return g_plugged;
  }
  static void install() { AsioOutput::standIn_ = &find; }
};

} // namespace asio
} // namespace sonore

int main() {
  using namespace sonore;
  using namespace sonore::standalone;
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("-- the standalone on an ASIO interface --\n");
  // The driver it remembers is written to the user's settings: not this user's.
  namespace fs = std::filesystem;
  const fs::path home = fs::temp_directory_path() / ("sonore_asio_app_" + std::to_string(GetCurrentProcessId()));
  fs::create_directories(home);
  SetEnvironmentVariableW(L"APPDATA", home.c_str());
  _wputenv_s(L"APPDATA", home.c_str());

  asio::AsioOutputTest::install();
  std::unique_ptr<App> app(new App);
  PlatformAudio system;
  asio::AsioOutput out;
  {
    DeviceHub hub{*app, system, out};
    asio::FakeAsio two;
    asio::g_plugged = &two;
    check(hub.select("asio", -1, "Interface") && out.hasInput() && two.plays(0.1f, 0.2f),
          "two inputs come out where they went in");

    asio::FakeAsio guitar;
    guitar.inputs = 1;
    asio::g_plugged = &guitar;
    check(hub.select("asio", -1, "Interface") && out.hasInput() && guitar.plays(0.1f, 0.1f),
          "a guitar interface's one input is heard, on both sides");

    asio::FakeAsio none;
    none.inputs = 0;
    asio::g_plugged = &none;
    check(hub.select("asio", -1, "Interface") && !out.hasInput() && none.plays(0.0f, 0.0f),
          "one with no input plays silence, and says it has none");

    // The rate it runs at, said as it starts, is no change of rate.
    asio::FakeAsio talks;
    talks.saysAtStart = 48000.0;
    asio::g_plugged = &talks;
    check(hub.select("asio", -1, "Interface"), "a driver that says its rate as it starts opens");
    for (int tick = 0; tick < 20; ++tick) hub.serviceDriverReset();
    check(talks.opened == 1, "...once, and is not rebuilt for it over and over");
    talks.rate = 44100.0;
    talks.saysAtStart = 0.0;
    talks.callbacks->sampleRateDidChange(44100.0);
    check(hub.serviceDriverReset() && talks.opened == 2 && hub.sampleRate() == 44100.0 && talks.plays(0.1f, 0.2f),
          "another rate is a change, and it is rebuilt at that");

    // What the plugin is holding on a synth: its end comes from a block.
    struct Synth : midiout::Sink {
      void send(const MidiMessage& m, double) override {
        ends += m.isController() && m.getControllerNumber() == 123;
      }
      bool close() override { return true; }
      const std::string& error() const override { return none; }
      std::string none;
      int ends = 0;
    } synth;
    app->midiSink = &synth;
    talks.callbacks->asioMessage(asio::kAsioResetRequest, 0, nullptr, nullptr);
    check(hub.serviceDriverReset() && synth.ends == 0, "...which cuts nothing the plugin holds on a synth");

    // Switched off, its driver asks to be reopened and does not open.
    talks.callbacks->asioMessage(asio::kAsioResetRequest, 0, nullptr, nullptr);
    asio::g_plugged = nullptr;
    hub.serviceDriverReset();
    check(!hub.open && synth.ends == 16, "and one that does not come back lets go of it");
    int found = 0;
    for (int poll = 0; poll < 35; ++poll) found += hub.serviceNoOutput();
    check(!hub.open && found == 0, "an interface switched off is silent");
    asio::g_plugged = &talks;
    int polls = 0;
    while (polls < 20 && !hub.serviceNoOutput()) ++polls;
    check(hub.open && polls <= 10 && talks.plays(0.1f, 0.2f), "...and plays again when it is switched back on");

    talks.callbacks->asioMessage(asio::kAsioResetRequest, 0, nullptr, nullptr);
    asio::g_plugged = nullptr;
    hub.serviceDriverReset();
    synth.ends = 0;
    hub.select("asio", -1, "Another");
    check(synth.ends == 16, "as one that was picked and is not there does");
    asio::g_plugged = &talks;
    for (int poll = 0; poll < 35; ++poll) found += hub.serviceNoOutput();
    check(!hub.open && found == 0, "...unless something else was chosen meanwhile");
    hub.stopAll();
    app->midiSink = nullptr;
  }
  {
    // A driver that will not start gives everything back at once.
    asio::FakeAsio stuck;
    stuck.starts = false;
    asio::g_plugged = &stuck;
    asio::AsioOutput first, second;
    const auto quiet = [](const float*, float*, uint32_t, uint32_t) {};
    check(!first.start("Interface", quiet) && first.error() == "the driver would not start" && stuck.disposed == 1 &&
              stuck.released == 1,
          "a driver that will not start has its buffers and itself given back");
    stuck.starts = true;
    check(second.start("Interface", quiet), "...and another output may open one");
    second.stop();
  }
  app.reset();
  std::error_code ignored;
  fs::remove_all(home, ignored);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
