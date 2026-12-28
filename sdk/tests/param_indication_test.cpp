// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: what a CLAP host says of a parameter, on its control.
//
// A host marks a knob it mapped to hardware, or whose automation is playing.
// Driven as a host drives it, and read off the native editor's pixels and the
// script a web page is sent.
#include "../examples/trim/plugin.cpp"

#include <cstdio>
#include <cstring>
#include <string>

using namespace sonore;

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static const void* noExtension(const clap_host_t*, const char*) { return nullptr; }
static void nothing(const clap_host_t*) {}
static const clap_host_t kHost = {CLAP_VERSION_INIT, nullptr, "indication-test", "Sonorie", "", "1.0",
                                  noExtension, nothing, nothing, nothing};

static int pixelsOf(gfx::Component& editor, uint32_t argb) {
  gfx::Bitmap bitmap((int) editor.localBounds().w, (int) editor.localBounds().h);
  gfx::Graphics g(bitmap);
  editor.paintTree(g);
  int n = 0;
  for (int y = 0; y < bitmap.height(); ++y)
    for (int x = 0; x < bitmap.width(); ++x)
      n += bitmap.pixelAt(x, y).toStraight() == gfx::Colour::fromARGB(argb);
  return n;
}
static bool has(const std::string& script, const char* text) { return script.find(text) != std::string::npos; }

int main() {
  const auto* factory = static_cast<const clap_plugin_factory_t*>(clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
  const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, kDesc.id);
  if (!plugin || !plugin->init(plugin)) return 1;
  const auto* ext = static_cast<const clap_plugin_param_indication_t*>(
      plugin->get_extension(plugin, CLAP_EXT_PARAM_INDICATION));
  check(ext && ext == plugin->get_extension(plugin, CLAP_EXT_PARAM_INDICATION_COMPAT),
        "the extension is there, under both its names");
  if (!ext) return 1;

  auto* inst = clapwrap::self(plugin);
  gfx::GenericEditor editor(kDesc.params, (int) kDesc.numParams, clapwrap::makeEditorHost(inst), gfx::Font());
  editor.setSize(360.0f, editor.preferredHeight());
  editor.resized();
  clapwrap::uiTickScript(*inst);
  check(!has(clapwrap::uiTickScript(*inst), "__indicate"), "a host that says nothing marks nothing");

  const clap_color_t pink = {255, 255, 0, 200};
  check(pixelsOf(editor, 0xFFFF00C8u) == 0, "no pink in the editor before");
  char label[] = "K'1";
  ext->set_mapping(plugin, 0, true, &pink, label, "Knob <1> \xE9");
  std::memset(label, 'x', 3); // the host's, and gone after the call
  editor.sync();
  check(pixelsOf(editor, 0xFFFF00C8u) > 8, "a mapped knob wears the host's colour");
  std::string script = clapwrap::uiTickScript(*inst);
  check(has(script, "__indicate(0,{mapped:true,mappingColor:'#ff00c8ff',label:'K\\'1',") &&
            has(script, "description:'Knob \\x3c1> \xEF\xBF\xBD',automation:'none',automationColor:null,color:'#ff00c8ff'}"),
        "and the page is told, its text escaped and mended");
  check(!has(clapwrap::uiTickScript(*inst), "__indicate"), "once");

  ext->set_automation(plugin, 0, CLAP_PARAM_INDICATION_AUTOMATION_RECORDING, nullptr);
  editor.sync();
  check(pixelsOf(editor, 0xFFE5484Du) > 8 && pixelsOf(editor, 0xFFFF00C8u) == 0,
        "recording shows before the mapping, in a colour of ours where the host gave none");
  check(has(clapwrap::uiTickScript(*inst), "automation:'recording',automationColor:null,color:'#e5484dff'"),
        "and says so to the page");
  ext->set_automation(plugin, 0, CLAP_PARAM_INDICATION_AUTOMATION_PRESENT, nullptr);
  editor.sync();
  check(pixelsOf(editor, 0xFFFF00C8u) > 8, "automation at rest leaves the mapping's");

  clapwrap::pageReady(inst);
  check(has(clapwrap::uiTickScript(*inst), "__indicate(0,{mapped:true"), "a page that reloads is told again");

  ext->set_automation(plugin, 0, 99, &pink); // a state no CLAP has yet
  ext->set_mapping(plugin, 0, false, &pink, "K1", "gone");
  editor.sync();
  check(pixelsOf(editor, 0xFFFF00C8u) == 0 && has(clapwrap::uiTickScript(*inst), "__indicate(0,null);"),
        "cleared, nothing is left on either");
  ext->set_mapping(plugin, 0xFFFFFFFFu, true, &pink, nullptr, nullptr);
  ext->set_automation(plugin, 1000000u, CLAP_PARAM_INDICATION_AUTOMATION_PLAYING, nullptr);
  check(!has(clapwrap::uiTickScript(*inst), "__indicate"), "a parameter there is none of is ignored");

  plugin->destroy(plugin);
  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
