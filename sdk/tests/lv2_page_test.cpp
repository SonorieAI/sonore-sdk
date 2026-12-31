// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a page in an LV2 host, between the page and the host.
//
// lv2_ui_test opens a real page in a real window. This is what lies between the
// two, with the wrapper compiled in and no window at all: what a page said that
// the host had not been told yet when it closed the interface or the page
// loaded again, a file dialog cancelled, and the size of the window at a scale.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#define SONORE_NUM_PARAMS 2
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"mix", "Mix", "%", 0.0f, 100.0f, 50.0f, 0},
    {"tone", "Tone", "", 0.0f, 1.0f, 0.5f, 0},
};
static const float kWarm[SONORE_NUM_PARAMS] = {20.0f, 0.75f};
static const sonore::Preset kPresets[] = {{"Warm", kWarm, SONORE_NUM_PARAMS}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.lv2-page";
  d.name = "LV2 Page";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.presets = kPresets;
  d.numPresets = 1;
  d.editorLimits.minWidth = 320;
  d.editorLimits.minHeight = 200;
  d.editorLimits.maxWidth = 1200;
  d.editorLimits.maxHeight = 800;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/lv2_wrapper.h>

using namespace sonore;

static int g_checks = 0, g_failures = 0;

#if defined(SONORE_LV2_UI)
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

/** What the host was told, in order: "0=70 ", "0 held ", "0 let go ", and of a
 *  file to load its two strings, "[purpose|path] ". */
static std::string g_told;
constexpr LV2_URID kLoadFile = 7;

/** What a host that says every write back at once says it to. */
static lv2ui::Lv2UiHandle g_echoTo = nullptr;

static void written(lv2ui::Lv2UiController, uint32_t port, uint32_t size, uint32_t format, const void* data) {
  char text[64] = "";
  if (format == 0 && size == sizeof(float)) {
    std::snprintf(text, sizeof(text), "%u=%g ", (unsigned) port, (double) *(const float*) data);
  } else if (((const LV2_Atom*) data)->type == kLoadFile) {
    const auto* purpose = (const char*) data + sizeof(LV2_Atom);
    std::snprintf(text, sizeof(text), "[%s|%s] ", purpose, purpose + std::strlen(purpose) + 1);
  }
  g_told += text;
  if (g_echoTo && format == 0) lv2ui::portEvent(g_echoTo, port, size, format, data);
}
static void touched(void*, uint32_t port, bool held) {
  g_told += std::to_string(port) + (held ? " held " : " let go ");
}
static void say(lv2ui::page::UiInstance* ui, const char* json) {
  lv2ui::page::onBridgeMessage(ui, parseBridgeMessage(json));
}

// The size a web view was last given is its own business, and here there is no
// window to measure in its place. An explicit instantiation may name it.
using WebView = lv2ui::page::PlatformWebView;
static uint32_t widthOf(const WebView& view);
static uint32_t heightOf(const WebView& view);
template <uint32_t WebView::* Width, uint32_t WebView::* Height>
struct SizeOf {
  friend uint32_t widthOf(const WebView& view) { return view.*Width; }
  friend uint32_t heightOf(const WebView& view) { return view.*Height; }
};
template struct SizeOf<&WebView::width_, &WebView::height_>;

static std::string noFile(const std::string&) { return ""; }
static std::string aFile(const std::string&) { return "/a/kick.wav"; }
#endif

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("-- a page in an LV2 host --\n");
#if !defined(SONORE_LV2_UI)
  std::printf("  ---- no LV2 interface in this build: not exercised ----\n");
#else
  lv2ui::Lv2UiTouch touch{nullptr, touched};
  const auto make = [&] {
    auto* ui = new lv2ui::page::UiInstance;
    ui->write = written;
    ui->touch = &touch;
    ui->uridLoadFile = kLoadFile;
    g_told.clear();
    return ui;
  };

  // Everything a page says of a control waits for the next idle(), and after
  // cleanup() there is none.
  {
    auto* ui = make();
    ui->webview.onMessage = [ui](const BridgeMessage& m) { lv2ui::page::onBridgeMessage(ui, m); };
    say(ui, "{\"type\":\"begin\",\"index\":0}");
    say(ui, "{\"type\":\"set\",\"index\":0,\"value\":95}");
    say(ui, "{\"type\":\"end\",\"index\":0}");
    lv2ui::page::cleanup(ui);
    std::printf("       %s\n", g_told.c_str());
    check(g_told == "0 held 0=95 0 let go ", "closed before it was idled, the host has the last edit and a control let go of");
  }

  // The same through the handle a host has, one that says each write back
  // before the write returns: the handle has to be there until the last of them.
  {
    auto* ui = make();
    say(ui, "{\"type\":\"set\",\"index\":0,\"value\":95}");
    say(ui, "{\"type\":\"set\",\"index\":1,\"value\":0.25}");
#if defined(SONORE_LV2_UI_X11)
    g_echoTo = new lv2ui::OpenUi{true, ui};
#else
    g_echoTo = ui;
#endif
    lv2ui::cleanup(g_echoTo);
    g_echoTo = nullptr;
    check(g_told == "0=95 1=0.25 ", "...and may say each of them back while it closes");
  }

  // The host said 50 and the user made it 70. It need not say our 70 back.
  {
    auto* ui = make();
    const float fifty = 50.0f;
    lv2ui::page::portEvent(ui, 0, sizeof(float), 0, &fifty);
    say(ui, "{\"type\":\"ready\"}");
    say(ui, "{\"type\":\"set\",\"index\":0,\"value\":70}");
    say(ui, "{\"type\":\"set\",\"index\":1,\"value\":0.25}");
    say(ui, "{\"type\":\"ready\"}");
    check(g_told == "0=70 1=0.25 ", "a page that loads again has its last edits sent first");
    check(ui->haveLatest[0] && ui->latest[0] == 70.0f && ui->haveLatest[1] && ui->latest[1] == 0.25f,
          "...and is given what the user made of a control, whether the host ever spoke of it or not");
    lv2ui::page::cleanup(ui);
  }

  // A knob let go of and a preset chosen before the next idle(): the edit was
  // written after the preset, and went over it.
  {
    auto* ui = make();
    say(ui, "{\"type\":\"set\",\"index\":0,\"value\":95}");
    say(ui, "{\"type\":\"preset\",\"index\":0}");
    lv2ui::page::cleanup(ui);
    std::printf("       %s\n", g_told.c_str());
    check(g_told == "0=95 0=20 1=0.75 ", "a preset chosen right after an edit is what the host is left with");
  }

  // The user changes their mind, which loadFile() is told too.
  {
    auto* ui = make();
    FileDialog::standIn() = noFile;
    say(ui, "{\"type\":\"file\",\"purpose\":\"ir\",\"mode\":\"open\"}");
    check(g_told == "[ir|] ", "a file dialog that is cancelled reaches the plugin, with no path");
    g_told.clear();
    FileDialog::standIn() = aFile;
    say(ui, "{\"type\":\"file\",\"purpose\":\"ir\",\"mode\":\"open\"}");
    check(g_told == "[ir|/a/kick.wav] ", "...as a file that is chosen does with its own");
    FileDialog::standIn() = nullptr;
    lv2ui::page::cleanup(ui);
  }

  // The host counts device pixels, and the limits are 320x200 to 1200x800 of
  // the page's own.
  {
    auto* ui = make();
    const auto becomes = [ui](double scale, int width, int height) {
      ui->scale = scale;
      lv2ui::page::resized(ui, width, height);
      return std::to_string(widthOf(ui->webview)) + "x" + std::to_string(heightOf(ui->webview));
    };
    check(becomes(1.0, 1000, 650) == "1000x650" && becomes(1.0, 2000, 1300) == "1200x800",
          "an interface made larger follows, to the plugin's limit");
    check(becomes(2.0, 2000, 1300) == "2000x1300" && becomes(2.0, 400, 260) == "640x400" &&
              becomes(2.0, 9000, 9000) == "2400x1600",
          "...and at ui:scaleFactor 2 the limits are twice as many device pixels");
    lv2ui::page::cleanup(ui);
  }
#endif
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
