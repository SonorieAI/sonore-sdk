// SPDX-License-Identifier: Apache-2.0
// The bar a standalone puts over a plugin's own editor, clicked and typed at
// through the router a window drives, with no window and no audio device.
#include <sonore/gfx/bitmap.h>
#include <sonore/gfx/graphics.h>
#include <sonore/gfx/standalone_shell.h>

#include <cstdio>
#include <string>
#include <vector>

using namespace sonore;
using namespace sonore::gfx;

namespace {
int g_checks = 0, g_failures = 0;
void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}
/** A plugin's editor: one colour, one drop-down, and it counts. */
struct Face : public AudioProcessorEditor {
  Face() {
    box.setItems({"Low", "High"});
    box.onOpenMenu = [this](ComboBox& b) { openComboMenu(b); };
    addChild(&box);
  }
  void editorTick(double) override { ++ticks; }
  void mouseDown(const MouseEvent&) override { ++presses; }
  void resized() override { box.setBounds({200.0f, 200.0f, 100.0f, 24.0f}); }
  void paint(Graphics& g) override {
    g.setColour(Colour::fromRGB(0x204080));
    g.fillRect(localBounds());
  }
  ComboBox box;
  int ticks = 0, presses = 0;
};
void click(MouseRouter& router, const Component& c) {
  const Point at = c.localToRoot(c.localBounds().centre());
  router.mouseMove(at);
  router.mouseDown(at, 1);
  router.mouseUp(at);
}
} // namespace

int main() {
  std::printf("A standalone's bar over a plugin's own editor\n");
  auto owned = std::make_unique<Face>();
  Face& face = *owned;
  StandaloneShell shell(std::move(owned), /*takesAudio=*/true);
  shell.setBounds({0.0f, 0.0f, 500.0f, 300.0f + StandaloneShell::kBarHeight});
  check(face.bounds().w == 500.0f && face.bounds().h == 300.0f && face.bounds().y == StandaloneShell::kBarHeight,
        "the editor keeps the size a host would give it, under the bar");
  shell.editorTick(0.033);
  check(face.ticks == 1, "...and the window's clock");
  check(!face.nativeWindow(), "with no window it names none");
  shell.onNativeWindow = [&shell]() -> void* { return &shell; };
  check(face.nativeWindow() == &shell, "...and with one it is told which");

  Bitmap image(500, 330);
  {
    Graphics g(image);
    shell.paintTree(g);
  }
  const auto below = image.pixelAt(250, 300), bar = image.pixelAt(495, 2);
  check(below.b == 0x80 && bar.b != 0x80, "both are drawn, the bar over nothing of the editor's");

  std::vector<std::string> picked;
  shell.onOutput = [&](int i) { picked.push_back("out " + std::to_string(i)); };
  shell.onInput = [&](int i) { picked.push_back("in " + std::to_string(i)); };
  shell.onMidiInput = [&](int i) { picked.push_back("midi " + std::to_string(i)); };
  shell.onTestSignal = [&](bool on) { picked.push_back(on ? "test on" : "test off"); };
  int menus = 0;
  shell.onOpenComboMenu = [&](ComboBox&) { ++menus; };

  StandaloneDevices d;
  d.outputs = {"Speakers", "Headphones"};
  d.output = 1;
  d.inputs = {"Microphone"};
  d.midi = {"Keystation", "Launchpad"};
  d.midiInput = 0;
  d.status = "Headphones, 48000 Hz";
  shell.setDevices(d);
  check(shell.outputBox().selectedText() == "Headphones" && shell.inputBox().selectedText() == "None" &&
            shell.midiBox().selectedText() == "Keystation" && picked.empty(),
        "it shows what is in use, and showing it chooses nothing");

  MouseRouter router(shell);
  check(!shell.settingsOpen(), "the panel starts closed");
  click(router, shell.settingsButton());
  check(shell.settingsOpen(), "...and the button opens it");
  const int pressesBefore = face.presses;
  router.mouseDown({8.0f, StandaloneShell::kBarHeight + 3.0f}, 1);
  router.mouseUp({8.0f, StandaloneShell::kBarHeight + 3.0f});
  check(face.presses == pressesBefore, "a click on the panel does not reach the editor behind it");
  click(router, shell.outputBox());
  check(menus == 1, "a list drops down as the window's own menu");

  shell.outputBox().setSelectedIndex(0);
  shell.inputBox().setSelectedIndex(1);
  shell.inputBox().setSelectedIndex(0);
  shell.midiBox().setSelectedIndex(2);
  shell.midiBox().setSelectedIndex(0);
  click(router, shell.testButton());
  check(picked == std::vector<std::string>({"out 0", "in 0", "in -1", "midi 1", "midi -1", "test on"}),
        "each pick says which device, and None says -1");

  // The device picked would not open: nothing is playing.
  picked.clear();
  d.output = -1;
  shell.setDevices(d);
  check(shell.outputBox().selectedIndex() == 0 && shell.outputBox().selectedText() == "None (no output open)",
        "with no output open it says so rather than naming the first");
  shell.outputBox().setSelectedIndex(1);
  shell.setDevices(d);
  shell.outputBox().setSelectedIndex(1);
  check(picked == std::vector<std::string>({"out 0", "out 0"}), "...and the same one can be tried again");

  KeyPress escape;
  escape.keyCode = KeyPress::Escape;
  shell.keyPressed(escape);
  check(!shell.settingsOpen() && !shell.settingsButton().isToggled(), "Escape closes the panel");
  click(router, face.box);
  check(menus == 2, "the editor's own lists drop down through the same window");

  StandaloneShell synth(std::make_unique<Face>(), /*takesAudio=*/false);
  synth.setBounds({0.0f, 0.0f, 500.0f, 330.0f});
  check(!synth.inputBox().isVisible() && !synth.testButton().isVisible() && synth.midiBox().isVisible(),
        "an instrument is offered no input and no test signal");

  StandaloneShell small(nullptr, true);
  small.setBounds({0.0f, 0.0f, 40.0f, 10.0f});
  small.setDevices(d);
  small.editorTick(0.0);
  check(small.editor() == nullptr, "with no editor, in a window too small for the bar, nothing breaks");

  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
