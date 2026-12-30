// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: what a standalone puts round a plugin's own native editor.
//
// In a host the devices are the host's business and a plugin's window shows the
// plugin alone. A standalone IS the host, so its window has a bar over the
// editor: what is playing, and a panel that chooses the output, the input and
// the keyboard. It knows nothing of audio -- it is handed lists and hands back
// choices -- so it renders and is tested with no device and no window.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "plugin_editor.h"
#include "widgets.h"

namespace sonore {
namespace gfx {

/** What StandaloneShell offers and which of it is in use. An index is into the
 *  list beside it, and -1 is none of them. */
struct StandaloneDevices {
  std::vector<std::string> outputs; ///< every output, ASIO drivers among them
  int output = -1;                  ///< the one playing; -1 with none open
  std::vector<std::string> inputs;  ///< every capture device
  int input = -1;                   ///< the one feeding an effect
  std::vector<std::string> midi;    ///< every keyboard
  int midiInput = -1;               ///< the one being played
  bool testSignal = false;          ///< the built-in signal feeds an effect
  std::string status;               ///< one line for the bar: the device and its rate
};

/**
 * [main-thread] A plugin's own editor with a standalone's bar over it.
 *
 * It is an AudioProcessorEditor itself, so NativeEditor opens it as it opens
 * any plugin's: same clock, tooltips, menus and resize border. The editor
 * inside keeps the size it would have in a host; the window is kBarHeight
 * taller. Nothing is chosen here: a pick calls one of the callbacks, and
 * setDevices() with what is then true moves the panel -- a device that would
 * not open must not go on showing as the one in use.
 */
class StandaloneShell : public AudioProcessorEditor {
public:
  /** The height the bar adds to the editor's own, logical pixels. */
  static constexpr float kBarHeight = 30.0f;

  /** Round `editor`, which may be null for the bar alone. `takesAudio` is
   *  whether the plugin has an input worth choosing: an effect, not a synth. */
  StandaloneShell(std::unique_ptr<AudioProcessorEditor> editor, bool takesAudio)
      : editor_(std::move(editor)), panel_(takesAudio) {
    if (editor_) {
      editor_->onOpenComboMenu = [this](ComboBox& box) { openComboMenu(box); };
      editor_->onNativeWindow = [this] { return nativeWindow(); };
      addChild(editor_.get());
    }
    settings_.setToggleable(true);
    settings_.setAccessibleName("Audio settings");
    settings_.onToggle = [this](bool on) { panel_.setVisible(on); };
    addChild(&settings_);
    addChild(&status_);
    panel_.setVisible(false);
    addChild(&panel_); // last, so it is over the editor

    for (Row* row : {&panel_.output, &panel_.input, &panel_.midi})
      row->box.onOpenMenu = [this](ComboBox& box) { openComboMenu(box); };
    // With nothing open the output's list begins with an entry saying so, and
    // the other two always begin with "None".
    panel_.output.box.onChange = [this](int i) {
      const int device = i - (outputOpen_ ? 0 : 1);
      if (device >= 0 && onOutput) onOutput(device);
    };
    panel_.input.box.onChange = [this](int i) {
      if (onInput) onInput(i - 1);
    };
    panel_.midi.box.onChange = [this](int i) {
      if (onMidiInput) onMidiInput(i - 1);
    };
    panel_.test.onToggle = [this](bool on) {
      if (onTestSignal) onTestSignal(on);
    };
  }

  std::function<void(int output)> onOutput;    ///< an output was picked
  std::function<void(int input)> onInput;      ///< an input, or -1 for none
  std::function<void(int input)> onMidiInput;  ///< a keyboard, or -1 for none
  std::function<void(bool on)> onTestSignal;   ///< the built-in signal, on or off

  /** Show these. Calls none of the callbacks. */
  void setDevices(const StandaloneDevices& d) {
    outputOpen_ = d.output >= 0;
    std::vector<std::string> outputs = d.outputs;
    if (!outputOpen_) outputs.insert(outputs.begin(), "None (no output open)");
    show(panel_.output.box, std::move(outputs), outputOpen_ ? d.output : 0);
    show(panel_.input.box, withNone(d.inputs), d.input + 1);
    show(panel_.midi.box, withNone(d.midi), d.midiInput + 1);
    panel_.test.setToggled(d.testSignal, /*notify=*/false);
    status_.setText(d.status);
  }

  /** The plugin's editor, or null. */
  AudioProcessorEditor* editor() { return editor_.get(); }
  /** The bar's button, which opens and closes the panel. */
  Button& settingsButton() { return settings_; }
  /** The panel's controls. The input and the test signal are hidden for an
   *  instrument, which has no use for either. */
  ComboBox& outputBox() { return panel_.output.box; }
  ComboBox& inputBox() { return panel_.input.box; }
  ComboBox& midiBox() { return panel_.midi.box; }
  Button& testButton() { return panel_.test; }
  /** Whether the panel is open. */
  bool settingsOpen() const { return panel_.isVisible(); }

  void editorTick(double now) override {
    if (editor_) editor_->editorTick(now);
  }

  void resized() override {
    const Rect b = localBounds();
    settings_.setBounds({4.0f, 4.0f, 120.0f, kBarHeight - 8.0f});
    status_.setBounds({132.0f, 4.0f, b.w > 140.0f ? b.w - 140.0f : 0.0f, kBarHeight - 8.0f});
    if (editor_) editor_->setBounds({0.0f, kBarHeight, b.w, b.h > kBarHeight ? b.h - kBarHeight : 0.0f});
    const float w = b.w < 328.0f ? b.w - 8.0f : 320.0f;
    panel_.setBounds({4.0f, kBarHeight, w > 0.0f ? w : 0.0f, panel_.wantedHeight()});
  }

  void paint(Graphics& g) override {
    g.setColour(lookAndFeel().panel());
    g.fillRect({0.0f, 0.0f, localBounds().w, kBarHeight});
  }

  bool keyPressed(const KeyPress& key) override {
    if (!panel_.isVisible() || key.keyCode != KeyPress::Escape) return AudioProcessorEditor::keyPressed(key);
    settings_.setToggled(false);
    return true;
  }

private:
  struct Row {
    Label label;
    ComboBox box;
  };
  /** Over the editor, which the mouse must not reach through it. */
  struct Panel : public Widget {
    explicit Panel(bool takesAudio) : takesAudio_(takesAudio) {
      output.label.setText("Output");
      input.label.setText("Input");
      midi.label.setText("MIDI input");
      for (Row* row : {&output, &input, &midi}) {
        row->box.setAccessibleName(row->label.text());
        addChild(&row->label);
        addChild(&row->box);
      }
      test.setToggleable(true);
      test.setLabel("Built-in test signal");
      addChild(&test);
      input.label.setVisible(takesAudio);
      input.box.setVisible(takesAudio);
      test.setVisible(takesAudio);
    }
    float wantedHeight() const { return kPad * 2.0f + kRow * (takesAudio_ ? 4.0f : 2.0f); }
    void resized() override {
      const float w = localBounds().w - kPad * 2.0f;
      float y = kPad;
      const auto place = [&](Row& row) {
        row.label.setBounds({kPad, y, kLabel, kRow - 4.0f});
        row.box.setBounds({kPad + kLabel, y, w > kLabel ? w - kLabel : 0.0f, kRow - 4.0f});
        y += kRow;
      };
      place(output);
      if (takesAudio_) place(input);
      place(midi);
      if (takesAudio_) test.setBounds({kPad, y, w > 0.0f ? w : 0.0f, kRow - 4.0f});
    }
    void paint(Graphics& g) override {
      LookAndFeel& lf = lookAndFeel();
      g.setColour(lf.background());
      g.fillRect(localBounds());
      g.setColour(lf.outline());
      g.drawRoundedRect(localBounds(), 0.0f, 1.0f);
    }
    static constexpr float kPad = 8.0f, kRow = 30.0f, kLabel = 84.0f;
    Row output, input, midi;
    Button test;

  private:
    bool takesAudio_;
  };

  static std::vector<std::string> withNone(const std::vector<std::string>& names) {
    std::vector<std::string> items = {"None"};
    items.insert(items.end(), names.begin(), names.end());
    return items;
  }
  static void show(ComboBox& box, std::vector<std::string> items, int selected) {
    box.setItems(std::move(items));
    box.setSelectedIndex(selected, /*notify=*/false);
  }

  std::unique_ptr<AudioProcessorEditor> editor_;
  bool outputOpen_ = false;
  Button settings_{"Audio settings"};
  Label status_;
  Panel panel_;
};

} // namespace gfx
} // namespace sonore
